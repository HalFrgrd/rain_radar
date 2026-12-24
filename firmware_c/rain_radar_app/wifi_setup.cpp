#include "wifi_setup.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <hardware/clocks.h>
#include <hardware/pwm.h>
#include <pico/stdlib.h>
#include <pico/time.h>
#include "lwip/dhcp.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "pico/cyw43_arch.h"
#include "pimoroni_common.hpp"
#include "rain_radar_common.hpp"

using namespace pimoroni;

namespace
{
    class NetworkLedController
    {
    public:
        NetworkLedController(InkyFrame *frame, int speed_hz)
            : inky_frame(frame), pulse_speed_hz(speed_hz < 0 ? 1 : speed_hz)
        {
            add_repeating_timer_ms(50, network_led_callback_static, nullptr, &network_led_timer);
            // important that user_data is set after the timer is added
            network_led_timer.user_data = this;
        }

        repeating_timer_t network_led_timer;
        InkyFrame *const inky_frame;
        int const pulse_speed_hz;

        static bool network_led_callback_static(repeating_timer_t *rt)
        {
            auto self = reinterpret_cast<NetworkLedController *>(rt->user_data);
            float t_ms = (float)to_ms_since_boot(get_absolute_time());
            float angle = 2.0f * static_cast<float>(M_PI) * t_ms * (float)self->pulse_speed_hz / 1000.0f;
            float brightness = (sinf(angle) * 40.0f) + 60.0f; // -> range [20,100]
            self->inky_frame->led(InkyFrame::LED_CONNECTION, (uint8_t)brightness);
            return true;
        }

        ~NetworkLedController()
        {
            cancel_repeating_timer(&network_led_timer);
        };
    };

    struct VisibleAp
    {
        std::string ssid;
        uint8_t bssid[6];
        int16_t rssi;
        uint8_t channel;
    };

    struct PreScanState
    {
        std::vector<VisibleAp> aps;
        volatile bool accepting = false;
    };

    int pre_scan_cb(void *env, const cyw43_ev_scan_result_t *result)
    {
        if (!env || !result || result->ssid_len == 0)
        {
            return 0;
        }
        auto *state = static_cast<PreScanState *>(env);
        if (!state->accepting)
        {
            return 0;
        }

        std::string ssid(reinterpret_cast<const char *>(result->ssid), result->ssid_len);
        size_t nul = ssid.find('\0');
        if (nul != std::string::npos)
        {
            ssid.resize(nul);
        }
        if (ssid.empty())
        {
            return 0;
        }

        for (auto &ap : state->aps)
        {
            if (ap.ssid == ssid)
            {
                if (result->rssi > ap.rssi)
                {
                    memcpy(ap.bssid, result->bssid, 6);
                    ap.rssi = result->rssi;
                    ap.channel = result->channel;
                }
                return 0;
            }
        }

        if (state->aps.size() < 32)
        {
            VisibleAp ap{};
            ap.ssid = ssid;
            memcpy(ap.bssid, result->bssid, 6);
            ap.rssi = result->rssi;
            ap.channel = result->channel;
            state->aps.push_back(ap);
        }
        return 0;
    }

    std::vector<VisibleAp> run_pre_scan(PreScanState &scan_state)
    {
        scan_state.aps.clear();
        cyw43_arch_lwip_begin();
        scan_state.accepting = true;
        cyw43_arch_lwip_end();

        cyw43_wifi_scan_options_t opts{};
        int rc = cyw43_wifi_scan(&cyw43_state, &opts, &scan_state, pre_scan_cb);
        if (rc == 0)
        {
            printf("Running quick Wi-Fi scan before connecting...\n");
            uint32_t start = millis();
            while (cyw43_wifi_scan_active(&cyw43_state) && (millis() - start) < 3000)
            {
                sleep_ms(50);
            }
        }
        else
        {
            printf("Pre-scan failed to start (rc=%d), continuing directly.\n", rc);
        }

        cyw43_arch_lwip_begin();
        scan_state.accepting = false;
        std::vector<VisibleAp> results = scan_state.aps;
        cyw43_arch_lwip_end();

        printf("Pre-scan saw %zu AP(s)\n", results.size());
        return results;
    }

    const VisibleAp *find_visible_ap(const std::vector<VisibleAp> &aps, const char *ssid)
    {
        for (const auto &ap : aps)
        {
            if (ap.ssid == ssid)
            {
                return &ap;
            }
        }
        return nullptr;
    }

    const char *link_status_label(int status)
    {
        switch (status)
        {
        case CYW43_LINK_UP:
            return "Connected";
        case CYW43_LINK_NOIP:
            return "No DHCP IP";
        case CYW43_LINK_JOIN:
            return "Joined (no IP)";
        case CYW43_LINK_DOWN:
            return "Timed out";
        case CYW43_LINK_FAIL:
            return "Assoc failed";
        case CYW43_LINK_NONET:
            return "SSID not found";
        case CYW43_LINK_BADAUTH:
            return "Wrong password";
        default:
            return "Unknown error";
        }
    }

    Err link_status_to_err(int status)
    {
        switch (status)
        {
        case CYW43_LINK_UP:
            return Err::OK;
        case CYW43_LINK_BADAUTH:
            return Err::WIFI_BAD_AUTH;
        case CYW43_LINK_NONET:
            return Err::WIFI_NO_NET;
        case CYW43_LINK_NOIP:
        case CYW43_LINK_JOIN:
            return Err::WIFI_NO_IP;
        case CYW43_LINK_FAIL:
            return Err::WIFI_LINK_FAIL;
        default:
            return Err::TIMEOUT;
        }
    }

    void leave_sta_cleanly()
    {
        cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
        uint32_t start = millis();
        while ((millis() - start) < 400)
        {
            if (cyw43_wifi_link_status(&cyw43_state, CYW43_ITF_STA) <= CYW43_LINK_DOWN)
            {
                break;
            }
            sleep_ms(25);
        }
        sleep_ms(150);
    }

    Err try_connect_to_ssid(
        const char *ssid,
        const char *password,
        const VisibleAp *visible_ap,
        WifiAttemptDiag &attempt)
    {
        attempt.ssid = ssid;
        attempt.link_status = CYW43_LINK_DOWN;
        attempt.status_label = "Starting";
        attempt.elapsed_ms = 0;

        bool has_password = (password && password[0] != '\0');
        const char *pw = has_password ? password : nullptr;
        uint32_t auth = has_password ? CYW43_AUTH_WPA2_AES_PSK : CYW43_AUTH_OPEN;
        bool tried_wpa3_fallback = false;

        // Retry more aggressively if we already saw this AP in the pre-scan
        const int max_join_attempts = visible_ap ? 3 : 2;
        uint32_t total_start = millis();
        int last_status = CYW43_LINK_DOWN;

        for (int try_idx = 0; try_idx < max_join_attempts; ++try_idx)
        {
            // Use scanned BSSID on first attempt for fast lock, then wildcard on retries
            const uint8_t *bssid = (try_idx == 0 && visible_ap != nullptr) ? visible_ap->bssid : nullptr;

            printf("Connecting to \"%s\" (attempt %d/%d, auth=0x%08lX%s)...\n",
                   ssid, try_idx + 1, max_join_attempts, (unsigned long)auth,
                   bssid ? ", using scanned BSSID" : "");

            int rc = cyw43_arch_wifi_connect_bssid_async(ssid, bssid, pw, auth);
            if (rc != 0)
            {
                printf("failed to start connection (rc=%d)\n", rc);
                last_status = rc;
                leave_sta_cleanly();
                sleep_ms(400);
                continue;
            }

            uint32_t attempt_start = millis();
            const uint32_t attempt_timeout_ms = 12000;
            int nonet_ticks = 0;
            int fail_ticks = 0;
            bool retry_now = false;

            sleep_ms(500);

            while ((millis() - attempt_start) < attempt_timeout_ms)
            {
                int link_status = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
                last_status = link_status;

                if (link_status == CYW43_LINK_UP)
                {
                    attempt.link_status = link_status;
                    attempt.status_label = "Connected";
                    attempt.elapsed_ms = millis() - total_start;
                    printf("Connected to \"%s\" with IP!\n", ssid);
                    return Err::OK;
                }

                if (link_status == CYW43_LINK_BADAUTH)
                {
                    printf("Wifi status (%s): Wrong password / BADAUTH\n", ssid);
                    if (has_password && !tried_wpa3_fallback)
                    {
                        printf("Trying WPA3-SAE fallback for \"%s\"...\n", ssid);
                        tried_wpa3_fallback = true;
                        auth = CYW43_AUTH_WPA3_SAE_AES_PSK;
                        // Ensure we get an extra retry slot for WPA3
                        if (try_idx + 1 >= max_join_attempts)
                        {
                            try_idx--;
                        }
                        retry_now = true;
                        break;
                    }
                    attempt.link_status = link_status;
                    attempt.status_label = link_status_label(link_status);
                    attempt.elapsed_ms = millis() - total_start;
                    leave_sta_cleanly();
                    return Err::WIFI_BAD_AUTH;
                }

                if (link_status == CYW43_LINK_NONET)
                {
                    if (++nonet_ticks >= 3)
                    {
                        printf("Wifi status (%s): SSID not found (NONET), re-issuing join...\n", ssid);
                        retry_now = true;
                        break;
                    }
                }
                else
                {
                    nonet_ticks = 0;
                }

                if (link_status == CYW43_LINK_FAIL)
                {
                    if (++fail_ticks >= 3)
                    {
                        printf("Wifi status (%s): Assoc failed (FAIL), re-issuing join...\n", ssid);
                        retry_now = true;
                        break;
                    }
                }
                else
                {
                    fail_ticks = 0;
                }

                sleep_ms(250);
            }

            if (try_idx + 1 < max_join_attempts || retry_now)
            {
                leave_sta_cleanly();
                sleep_ms(400);
            }
        }

        attempt.link_status = last_status;
        attempt.status_label = link_status_label(last_status);
        attempt.elapsed_ms = millis() - total_start;
        leave_sta_cleanly();
        return link_status_to_err(last_status);
    }

} // namespace

namespace wifi_setup
{
    static bool cyw43_initialized = false;

    ResultOr<int8_t> wifi_connect(
        InkyFrame &inky_frame,
        const persistent::DeviceConfig &config,
        int8_t preferred_ssid_index,
        DiagInfo &diag)
    {
        if (config.wifi_count == 0)
        {
            printf("No Wi-Fi networks configured!\n");
            diag.stage = FailStage::WIFI_INIT;
            diag.err = Err::INVALID_ARGUMENT;
            diag.headline = "No Wi-Fi configured";
            diag.detail = "No Wi-Fi SSIDs saved in device config.";
            return Err::INVALID_ARGUMENT;
        }

        NetworkLedController led_controller(&inky_frame, 1); // 1 Hz pulse
        if (cyw43_arch_init_with_country(CYW43_COUNTRY_UK))
        {
            printf("failed to initialise\n");
            inky_frame.led(InkyFrame::LED_CONNECTION, 0);
            diag.stage = FailStage::WIFI_INIT;
            diag.err = Err::NOT_INITIALISED;
            diag.headline = "Wi-Fi radio init failed";
            diag.detail = "CYW43 Wi-Fi chip failed to initialize.";
            return Err::NOT_INITIALISED;
        }
        cyw43_initialized = true;
        cyw43_arch_enable_sta_mode();

        // Disable Wi-Fi power saving for reliable DHCP, beacons, and TLS on hotspots
        cyw43_wifi_pm(&cyw43_state, CYW43_NONE_PM);
        printf("CYW43 STA initialised (powersave disabled)\n");

        // Pre-scan so we prioritize visible SSIDs (and know their BSSID/RSSI)
        PreScanState scan_state;
        std::vector<VisibleAp> visible_aps = run_pre_scan(scan_state);

        int num_networks = static_cast<int>(std::min<size_t>(config.wifi_count, persistent::MAX_WIFI_NETWORKS));
        int8_t pref = (preferred_ssid_index >= 0 && preferred_ssid_index < num_networks) ? preferred_ssid_index : 0;

        // Build candidate order:
        // 1. Preferred SSID if visible
        // 2. Other visible SSIDs sorted by strongest RSSI
        // 3. Remaining non-visible SSIDs (in case hidden or missed beacon)
        std::vector<int8_t> candidate_indices;
        for (int i = 0; i < num_networks; ++i)
        {
            int8_t idx = static_cast<int8_t>((pref + i) % num_networks);
            if (config.wifi[idx].ssid[0] != '\0')
            {
                candidate_indices.push_back(idx);
            }
        }
        std::stable_sort(candidate_indices.begin(), candidate_indices.end(),
                         [&](int8_t a, int8_t b)
                         {
                             const VisibleAp *va = find_visible_ap(visible_aps, config.wifi[a].ssid);
                             const VisibleAp *vb = find_visible_ap(visible_aps, config.wifi[b].ssid);
                             if ((va != nullptr) != (vb != nullptr))
                                 return va != nullptr;
                             if (va && vb)
                             {
                                 if (a == pref) return true;
                                 if (b == pref) return false;
                                 return va->rssi > vb->rssi;
                             }
                             return false;
                         });

        Err last_err = Err::TIMEOUT;
        for (int8_t ssid_attempt_index : candidate_indices)
        {
            const auto &cred = config.wifi[ssid_attempt_index];
            const VisibleAp *vis = find_visible_ap(visible_aps, cred.ssid);

            WifiAttemptDiag attempt;
            Err err = try_connect_to_ssid(cred.ssid, cred.password, vis, attempt);
            diag.wifi_attempts.push_back(attempt);

            if (err == Err::OK)
            {
                inky_frame.led(InkyFrame::LED_CONNECTION, 100); // solid on
                diag.wifi_connected = true;
                diag.connected_ssid = cred.ssid;

                cyw43_arch_lwip_begin();
                const ip4_addr_t *ip = netif_ip4_addr(&cyw43_state.netif[CYW43_ITF_STA]);
                if (ip)
                {
                    diag.ip_addr = ip4addr_ntoa(ip);
                }
                cyw43_arch_lwip_end();

                int32_t rssi = 0;
                if (cyw43_wifi_get_rssi(&cyw43_state, &rssi) == 0)
                {
                    diag.rssi = rssi;
                    diag.has_rssi = true;
                }
                printf("Connected to %s (IP: %s, RSSI: %ld dBm)\n",
                       diag.connected_ssid.c_str(), diag.ip_addr.c_str(), (long)diag.rssi);
                return ResultOr<int8_t>(ssid_attempt_index);
            }
            else
            {
                last_err = err;
                printf("Connection attempt to %s failed: %s (%s)\n",
                       cred.ssid, errToString(err).data(), attempt.status_label.c_str());
            }
        }

        inky_frame.led(InkyFrame::LED_CONNECTION, 0);
        diag.stage = FailStage::WIFI_CONNECT;
        diag.err = last_err;

        // Summarize most informative cause from attempts
        bool saw_badauth = false;
        bool saw_noip = false;
        bool saw_nonet = false;
        bool saw_fail = false;
        for (const auto &a : diag.wifi_attempts)
        {
            if (a.link_status == CYW43_LINK_BADAUTH) saw_badauth = true;
            else if (a.link_status == CYW43_LINK_NOIP || a.link_status == CYW43_LINK_JOIN) saw_noip = true;
            else if (a.link_status == CYW43_LINK_NONET) saw_nonet = true;
            else if (a.link_status == CYW43_LINK_FAIL) saw_fail = true;
        }

        if (saw_badauth)
        {
            diag.err = Err::WIFI_BAD_AUTH;
            diag.headline = "Wi-Fi wrong password";
            diag.detail = "Router rejected Wi-Fi credentials (BADAUTH). Check password in Setup Mode.";
        }
        else if (saw_noip)
        {
            diag.err = Err::WIFI_NO_IP;
            diag.headline = "Wi-Fi DHCP failed";
            diag.detail = "Joined Wi-Fi network, but router did not assign an IP address.";
        }
        else if (saw_fail)
        {
            diag.err = Err::WIFI_LINK_FAIL;
            diag.headline = "Wi-Fi association failed";
            diag.detail = "Could not associate with router (weak signal or unsupported security).";
        }
        else if (saw_nonet)
        {
            diag.err = Err::WIFI_NO_NET;
            diag.headline = "Wi-Fi SSID not found";
            diag.detail = "Configured Wi-Fi network(s) not detected (out of range or 5 GHz only).";
        }
        else
        {
            diag.err = Err::TIMEOUT;
            diag.headline = "Wi-Fi timed out";
            diag.detail = "Timed out trying to connect to configured Wi-Fi network(s).";
        }

        return diag.err;
    }

    bool is_connected()
    {
        if (!cyw43_initialized)
        {
            return false;
        }
        int link_status = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
        return link_status == CYW43_LINK_UP;
    }

    void network_deinit(InkyFrame &inky_frame)
    {
        if (cyw43_initialized)
        {
            // Gracefully release DHCP lease and send 802.11 Deauth before powering down CYW43.
            // Without this, mobile hotspots (Android hostapd) keep a stale station entry and
            // often reject or stall the next reconnect attempt.
            int link_status = cyw43_wifi_link_status(&cyw43_state, CYW43_ITF_STA);
            if (link_status > CYW43_LINK_DOWN)
            {
                printf("Gracefully disconnecting from Wi-Fi (DHCP release + deauth)...\n");
                cyw43_arch_lwip_begin();
                dhcp_release_and_stop(&cyw43_state.netif[CYW43_ITF_STA]);
                cyw43_arch_lwip_end();
                sleep_ms(100); // allow DHCPRELEASE UDP packet to transmit

                leave_sta_cleanly();
            }

            cyw43_arch_disable_sta_mode();
            cyw43_arch_deinit();
            cyw43_initialized = false;
        }
        inky_frame.led(InkyFrame::LED_CONNECTION, 0); // solid off
    }

} // namespace wifi_setup
