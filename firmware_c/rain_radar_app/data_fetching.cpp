#include "data_fetching.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <time.h>

#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "pico/platform.h"
#include "pico/types.h"
#include "pico/config.h"
#include "pico/async_context.h"

#include "lwip/pbuf.h"
#include "lwip/altcp_tcp.h"
#include "lwip/altcp_tls.h"
#include "lwip/dns.h"

#include "http_client_util.hpp"
#include "rain_radar_common.hpp"
#include "wifi_setup.hpp"
#include "psram_display.hpp"
#include "inky_frame_7.hpp"

namespace data_fetching
{
    const char *httpc_result_to_string(httpc_result_t res)
    {
        switch (res)
        {
        case HTTPC_RESULT_OK:
            return "OK";
        case HTTPC_RESULT_ERR_UNKNOWN:
            return "ERR_UNKNOWN";
        case HTTPC_RESULT_ERR_CONNECT:
            return "ERR_CONNECT";
        case HTTPC_RESULT_ERR_HOSTNAME:
            return "ERR_HOSTNAME";
        case HTTPC_RESULT_ERR_CLOSED:
            return "ERR_CLOSED";
        case HTTPC_RESULT_ERR_TIMEOUT:
            return "ERR_TIMEOUT";
        case HTTPC_RESULT_ERR_SVR_RESP:
            return "ERR_SVR_RESP";
        case HTTPC_RESULT_ERR_MEM:
            return "ERR_MEM";
        case HTTPC_RESULT_LOCAL_ABORT:
            return "LOCAL_ABORT";
        case HTTPC_RESULT_ERR_CONTENT_LEN:
            return "ERR_CONTENT_LEN";
        default:
            return "OTHER";
        }
    }

    struct ImageWriterHelper
    {
        pimoroni::PSRamDisplay &psram_display;
        size_t const max_address_write;
        size_t offset = 0;
        uint8_t header_buffer[32];
        Err result;
        httpc_result_t httpc_result = HTTPC_RESULT_OK;
        uint32_t srv_res = 0;
        err_t lwip_err = ERR_OK;
        bool callback_invoked = false;

        ImageWriterHelper(pimoroni::InkyFrame &inky_frame)
            : psram_display(inky_frame.ramDisplay)
            , max_address_write(inky_frame.width * inky_frame.height)
            , offset(0)
            , header_buffer()
            , result(Err::OK)
        {
        }
    };

    err_t image_data_callback_fn(void *_arg, __unused struct altcp_pcb *conn, struct pbuf *p, err_t err)
    {
        if (err != ERR_OK || p == NULL)
        {
            printf("Error in image_data_callback_fn: %d\n", err);
            return err;
        }

        ImageWriterHelper *image_writer = (ImageWriterHelper *)_arg;
        const u16_t total_len = p->tot_len;

        // Walk the full pbuf chain so multi-segment buffers are never dropped
        for (struct pbuf *q = p; q != NULL; q = q->next)
        {
            const size_t seg_len = q->len;
            size_t seg_offset = 0;
            const uint8_t *const seg_data = static_cast<const uint8_t *>(q->payload);

            if (image_writer->offset < HEADER_SIZE)
            {
                size_t header_bytes_to_copy = HEADER_SIZE - image_writer->offset;
                size_t header_bytes_available = seg_len < header_bytes_to_copy ? seg_len : header_bytes_to_copy;
                memcpy(image_writer->header_buffer + image_writer->offset, seg_data, header_bytes_available);
                image_writer->offset += header_bytes_available;
                seg_offset += header_bytes_available;
                printf("Copied %zu header bytes, total copied: %zu\n", header_bytes_available, image_writer->offset);
            }

            if (seg_offset < seg_len)
            {
                const size_t bytes_left = seg_len - seg_offset;

                assert(image_writer->offset >= HEADER_SIZE);
                size_t framebuffer_offset = image_writer->offset - HEADER_SIZE;

                size_t next_framebuffer_offset = framebuffer_offset + bytes_left;
                if (next_framebuffer_offset > image_writer->max_address_write)
                {
                    printf("Image data exceeds display size\n");
                    image_writer->result = Err::NO_MEMORY;
                }
                else
                {
                    image_writer->psram_display.write_span(framebuffer_offset, bytes_left, seg_data + seg_offset);
                    image_writer->offset += bytes_left;
                }
            }
        }

        altcp_recved(conn, total_len);
        pbuf_free(p);

        return ERR_OK;
    }

    void result_fn(void *arg, httpc_result_t httpc_result, u32_t rx_content_len, u32_t srv_res, err_t err)
    {
        (void)rx_content_len;
        ImageWriterHelper *image_writer = (ImageWriterHelper *)arg;
        image_writer->callback_invoked = true;
        image_writer->httpc_result = httpc_result;
        image_writer->srv_res = srv_res;
        image_writer->lwip_err = err;
        if (srv_res != 0 && image_writer->result == Err::OK)
        {
            image_writer->result = httpStatusToErr(static_cast<int>(srv_res));
        }
    }

    static bool is_transient_fetch_failure(httpc_result_t httpc_res, uint32_t srv_res)
    {
        if (httpc_res == HTTPC_RESULT_ERR_HOSTNAME ||
            httpc_res == HTTPC_RESULT_ERR_CONNECT ||
            httpc_res == HTTPC_RESULT_ERR_TIMEOUT ||
            httpc_res == HTTPC_RESULT_ERR_CLOSED ||
            httpc_res == HTTPC_RESULT_ERR_CONTENT_LEN ||
            httpc_res == HTTPC_RESULT_ERR_UNKNOWN)
        {
            return true;
        }
        if (srv_res >= 500 && srv_res < 600)
        {
            return true;
        }
        return false;
    }

    ResultOr<ImageHeader> fetch_image(
        pimoroni::InkyFrame &inky_frame,
        const persistent::DeviceConfig &config,
        DiagInfo &diag)
    {
        // Select image name based on board type
#if PICO_RP2350
        std::string const image_name = "quantized_pico2_w.bin";
#elif PICO_RP2040
        std::string const image_name = "quantized.bin";
#else
#error
#endif

        std::string const url_str = "/" + std::to_string(config.deploy_index) + "/" + image_name;
        diag.server_host = config.server_host;
        diag.request_url = url_str;

        constexpr int MAX_FETCH_ATTEMPTS = 2;
        for (int attempt = 1; attempt <= MAX_FETCH_ATTEMPTS; ++attempt)
        {
            printf("Fetching image (attempt %d/%d) for deploy index %u from %s%s\n",
                   attempt, MAX_FETCH_ATTEMPTS, config.deploy_index, config.server_host, url_str.c_str());

            if (!wifi_setup::is_connected())
            {
                printf("Not connected to WiFi!\n");
                diag.stage = FailStage::WIFI_CONNECT;
                diag.err = Err::NO_CONNECTION;
                diag.headline = "No Wi-Fi connection";
                diag.detail = "Wi-Fi link dropped before image download started.";
                return Err::NO_CONNECTION;
            }

            http_client_util::http_req_t req = {0};
            req.hostname = config.server_host;
            req.url = url_str.c_str();
            printf("Requesting URL: %s from %s\n", req.url, req.hostname);

            ImageWriterHelper image_writer(inky_frame);
            req.callback_arg = &image_writer;
            req.headers_fn = http_client_util::http_client_header_print_fn;
            req.recv_fn = image_data_callback_fn;

            /* No CA certificate checking */
            struct altcp_tls_config *tls_config = altcp_tls_create_config_client(NULL, 0);
            if (!tls_config)
            {
                diag.stage = FailStage::SERVER_CONNECT;
                diag.err = Err::NO_MEMORY;
                diag.headline = "TLS init failed";
                diag.detail = "Failed to allocate TLS client configuration (out of memory).";
                return Err::NO_MEMORY;
            }
            req.tls_config = tls_config;
            req.result_fn = result_fn;

            diag.http_attempted = true;
            int result = http_client_util::http_client_request_sync(cyw43_arch_async_context(), &req, 45000);
            altcp_tls_free_config(tls_config);

            httpc_result_t httpc_res = image_writer.callback_invoked
                                           ? image_writer.httpc_result
                                           : static_cast<httpc_result_t>(result);
            diag.httpc_result = static_cast<int>(httpc_res);
            diag.httpc_result_str = httpc_result_to_string(httpc_res);
            diag.http_status = image_writer.srv_res;
            diag.lwip_err = static_cast<int>(image_writer.lwip_err);
            diag.bytes_received = image_writer.offset;

            if ((httpc_res != HTTPC_RESULT_OK || image_writer.result != Err::OK) &&
                attempt < MAX_FETCH_ATTEMPTS &&
                is_transient_fetch_failure(httpc_res, image_writer.srv_res) &&
                wifi_setup::is_connected())
            {
                printf("Transient fetch error (httpc=%s, status=%lu, rx=%zu); retrying in 1500 ms...\n",
                       httpc_result_to_string(httpc_res), (unsigned long)image_writer.srv_res, image_writer.offset);
                sleep_ms(1500);
                continue;
            }

            // Classify failures with maximum diagnostic clarity
            if (httpc_res != HTTPC_RESULT_OK)
            {
                switch (httpc_res)
                {
                case HTTPC_RESULT_ERR_HOSTNAME:
                    diag.stage = FailStage::DNS_LOOKUP;
                    diag.err = Err::DNS_FAILED;
                    diag.headline = "DNS lookup failed";
                    diag.detail = "Could not resolve hostname '" + std::string(config.server_host) + "'. Check internet/DNS or hostname.";
                    return diag.err;

                case HTTPC_RESULT_ERR_CONNECT:
                    diag.stage = FailStage::SERVER_CONNECT;
                    diag.err = Err::SERVER_CONNECT_FAILED;
                    diag.headline = "Server unreachable";
                    diag.detail = "TCP/TLS connect to '" + std::string(config.server_host) + ":443' failed (server down, firewall, or TLS error).";
                    return diag.err;

                case HTTPC_RESULT_ERR_TIMEOUT:
                    diag.stage = FailStage::DOWNLOAD;
                    diag.err = Err::TIMEOUT;
                    diag.headline = "Server timed out";
                    diag.detail = "Server did not finish responding in time (" + std::to_string(image_writer.offset) + " bytes received).";
                    return diag.err;

                case HTTPC_RESULT_ERR_CLOSED:
                    diag.stage = FailStage::DOWNLOAD;
                    diag.err = Err::DOWNLOAD_TRUNCATED;
                    diag.headline = "Connection closed early";
                    diag.detail = "Server closed HTTPS connection unexpectedly (" + std::to_string(image_writer.offset) + " bytes received).";
                    return diag.err;

                case HTTPC_RESULT_ERR_CONTENT_LEN:
                    diag.stage = FailStage::DOWNLOAD;
                    diag.err = Err::DOWNLOAD_TRUNCATED;
                    diag.headline = "Incomplete download";
                    diag.detail = "Received " + std::to_string(image_writer.offset) + " bytes, but Content-Length did not match.";
                    return diag.err;

                case HTTPC_RESULT_ERR_MEM:
                    diag.stage = FailStage::DOWNLOAD;
                    diag.err = Err::NO_MEMORY;
                    diag.headline = "Network out of memory";
                    diag.detail = "lwIP ran out of buffers during HTTPS download.";
                    return diag.err;

                case HTTPC_RESULT_ERR_SVR_RESP:
                    diag.stage = FailStage::HTTP_STATUS;
                    diag.err = image_writer.srv_res ? httpStatusToErr(static_cast<int>(image_writer.srv_res)) : Err::INVALID_RESPONSE;
                    diag.headline = image_writer.srv_res
                                        ? ("HTTP error " + std::to_string(image_writer.srv_res))
                                        : "Invalid HTTP response";
                    diag.detail = "Server returned HTTP " + std::to_string(image_writer.srv_res) +
                                  " for " + url_str + " (check deploy index & server).";
                    return diag.err;

                default:
                    diag.stage = FailStage::DOWNLOAD;
                    diag.err = Err::ERROR;
                    diag.headline = std::string("HTTP client: ") + httpc_result_to_string(httpc_res);
                    diag.detail = "HTTPS request failed with client code " + std::to_string(static_cast<int>(httpc_res)) +
                                  ", lwIP err " + std::to_string(diag.lwip_err) + ".";
                    return diag.err;
                }
            }

            if (image_writer.result != Err::OK)
            {
                diag.err = image_writer.result;
                if (image_writer.result == Err::NO_MEMORY)
                {
                    diag.stage = FailStage::DOWNLOAD;
                    diag.headline = "Image too large";
                    diag.detail = "Downloaded payload exceeded 800x480 framebuffer size.";
                }
                else
                {
                    diag.stage = FailStage::HTTP_STATUS;
                    diag.headline = "HTTP error " + std::to_string(image_writer.srv_res);
                    diag.detail = "Server returned HTTP " + std::to_string(image_writer.srv_res) +
                                  " (" + std::string(errToString(image_writer.result)) + ") for " + url_str + ".";
                }
                return image_writer.result;
            }

            if (image_writer.offset < HEADER_SIZE)
            {
                diag.stage = FailStage::HEADER_PARSE;
                diag.err = Err::NO_DATA;
                diag.headline = "Empty or short response";
                diag.detail = "Expected >= 32-byte header, received only " + std::to_string(image_writer.offset) + " bytes.";
                return Err::NO_DATA;
            }

            const uint8_t *header_data = image_writer.header_buffer;
            uint32_t magic_number = *((uint32_t *)header_data);
            int8_t version = *((int8_t *)(header_data + 4));
            int64_t update_ts = *((int64_t *)(header_data + 6));
            int8_t next_wakeup_hours = *((int8_t *)(header_data + 14));
            int8_t next_wakeup_minutes = *((int8_t *)(header_data + 15));
            bool draw_extra = *((int8_t *)(header_data + 16));
            bool draw_battery = *((int8_t *)(header_data + 17));

            diag.header_checked = true;
            diag.header_magic = magic_number;
            diag.header_version = version;

            printf("Image header: magic=0x%08lX version=%d update_ts=%lld next_wakeup=%02d:%02d\n",
                   (unsigned long)magic_number, version, (long long)update_ts, next_wakeup_hours, next_wakeup_minutes);

            if (magic_number != data_fetching::MAGIC_NUMBER)
            {
                printf("Bad image header\n");
                char buf[96];
                snprintf(buf, sizeof(buf), "Bad image magic 0x%08lX (expected 0x%08lX 'BZRR'). Wrong URL or server error page?",
                         (unsigned long)magic_number, (unsigned long)data_fetching::MAGIC_NUMBER);
                diag.stage = FailStage::HEADER_PARSE;
                diag.err = Err::COULDNT_PARSE_HEADER;
                diag.headline = "Bad image header";
                diag.detail = buf;
                return Err::COULDNT_PARSE_HEADER;
            }
            printf("Image fetched successfully\n");

            ImageHeader image_header{
                .update_ts = update_ts,
                .magic_number = magic_number,
                .next_wakeup_hours = next_wakeup_hours,
                .next_wakeup_minutes = next_wakeup_minutes,
                .draw_extra = draw_extra,
                .draw_battery = draw_battery};

            return ResultOr<ImageHeader>(image_header);
        }

        return Err::ERROR;
    }

} // namespace data_fetching
