#include "config_portal.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "dhcpserver.h"
#include "dnsserver.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "pico/cyw43_arch.h"
#include "pico/rand.h"
#include "pico/stdlib.h"
#include "qrcodegen.h"
#include "rain_radar_common.hpp"

using namespace pimoroni;

namespace
{
    constexpr const char *AP_SSID = "RainRadar-Setup";
    constexpr const char *AP_IP_STR = "192.168.4.1";
    constexpr uint32_t PORTAL_INACTIVITY_TIMEOUT_MS = 10 * 60 * 1000; // 10 minutes
    constexpr size_t MAX_HTTP_REQ_BYTES = 4096;
    constexpr size_t MAX_SCANNED_NETWORKS = 12;

    struct ScannedNetwork
    {
        std::string ssid;
        int16_t rssi;
        uint8_t auth_mode;
    };

    struct ScanState
    {
        std::vector<ScannedNetwork> networks;
        volatile bool accepting = false;
    };

    struct PortalContext
    {
        persistent::DeviceConfig existing_config;
        bool has_valid_config = false;
        ScanState scan_state;
        std::vector<ScannedNetwork> scanned_networks;

        persistent::DeviceConfig pending_config{};
        volatile bool config_saved = false;
        volatile bool regen_password = false;
        volatile bool portal_cancelled = false;
        volatile uint32_t last_activity_ms = 0;

        struct tcp_pcb *server_pcb = nullptr;
    };

    struct HttpConnState
    {
        PortalContext *ctx = nullptr;
        std::string rx_buf;
        std::string tx_buf;
        size_t tx_offset = 0;
        bool response_started = false;
        uint8_t poll_ticks = 0;
    };

    std::string generate_ap_password()
    {
        // Pronounceable all-lowercase consonant-vowel pairs repeated 4 times (8 chars)
        static constexpr char CONSONANTS[] = "bcdfghjklmnprstvwz";
        static constexpr char VOWELS[] = "aeiou";
        constexpr size_t NUM_CONSONANTS = sizeof(CONSONANTS) - 1;
        constexpr size_t NUM_VOWELS = sizeof(VOWELS) - 1;

        std::string pass;
        pass.reserve(8);
        for (int i = 0; i < 4; ++i)
        {
            uint32_t r = get_rand_32();
            pass.push_back(CONSONANTS[(r & 0xFFFFu) % NUM_CONSONANTS]);
            pass.push_back(VOWELS[((r >> 16) & 0xFFFFu) % NUM_VOWELS]);
        }
        return pass;
    }

    int wifi_scan_result_cb(void *env, const cyw43_ev_scan_result_t *result)
    {
        if (!env || !result || result->ssid_len == 0)
        {
            return 0;
        }
        auto *scan = static_cast<ScanState *>(env);
        if (!scan->accepting)
        {
            return 0;
        }
        std::string ssid(reinterpret_cast<const char *>(result->ssid), result->ssid_len);

        // Trim any stray null bytes
        size_t null_pos = ssid.find('\0');
        if (null_pos != std::string::npos)
        {
            ssid.resize(null_pos);
        }
        if (ssid.empty())
        {
            return 0;
        }

        for (auto &net : scan->networks)
        {
            if (net.ssid == ssid)
            {
                if (result->rssi > net.rssi)
                {
                    net.rssi = result->rssi;
                    net.auth_mode = result->auth_mode;
                }
                return 0;
            }
        }
        if (scan->networks.size() < 32)
        {
            scan->networks.push_back(ScannedNetwork{ssid, result->rssi, result->auth_mode});
        }
        return 0;
    }

    std::vector<ScannedNetwork> scan_nearby_wifi(ScanState &scan)
    {
        scan.networks.clear();
        cyw43_arch_lwip_begin();
        scan.accepting = true;
        cyw43_arch_lwip_end();

        cyw43_arch_enable_sta_mode();

        cyw43_wifi_scan_options_t scan_options{};
        int err = cyw43_wifi_scan(&cyw43_state, &scan_options, &scan, wifi_scan_result_cb);
        if (err == 0)
        {
            printf("Scanning nearby Wi-Fi networks...\n");
            uint32_t start = to_ms_since_boot(get_absolute_time());
            while (cyw43_wifi_scan_active(&cyw43_state) &&
                   (to_ms_since_boot(get_absolute_time()) - start) < 5000)
            {
                sleep_ms(50);
            }
        }
        else
        {
            printf("Wi-Fi scan failed to start: %d\n", err);
        }

        cyw43_arch_lwip_begin();
        scan.accepting = false;
        std::vector<ScannedNetwork> networks = scan.networks;
        cyw43_arch_lwip_end();

        cyw43_arch_disable_sta_mode();

        std::sort(networks.begin(), networks.end(),
                  [](const ScannedNetwork &a, const ScannedNetwork &b)
                  { return a.rssi > b.rssi; });
        if (networks.size() > MAX_SCANNED_NETWORKS)
        {
            networks.resize(MAX_SCANNED_NETWORKS);
        }
        printf("Wi-Fi scan found %zu unique network(s)\n", networks.size());
        return networks;
    }

    std::string html_escape(const std::string &in)
    {
        std::string out;
        out.reserve(in.size() + 16);
        for (char c : in)
        {
            switch (c)
            {
            case '&':
                out += "&amp;";
                break;
            case '<':
                out += "&lt;";
                break;
            case '>':
                out += "&gt;";
                break;
            case '"':
                out += "&quot;";
                break;
            case '\'':
                out += "&#39;";
                break;
            default:
                out.push_back(c);
                break;
            }
        }
        return out;
    }

    std::string js_escape(const std::string &in)
    {
        std::string out;
        out.reserve(in.size() + 8);
        for (char c : in)
        {
            if (c == '\\' || c == '\'' || c == '"')
            {
                out.push_back('\\');
            }
            if (c == '\n')
            {
                out += "\\n";
            }
            else if (c == '\r')
            {
                out += "\\r";
            }
            else
            {
                out.push_back(c);
            }
        }
        return out;
    }

    int hex_val(char c)
    {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F')
            return 10 + (c - 'A');
        return -1;
    }

    std::string url_decode(const std::string &in)
    {
        std::string out;
        out.reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i)
        {
            if (in[i] == '+')
            {
                out.push_back(' ');
            }
            else if (in[i] == '%' && i + 2 < in.size())
            {
                int hi = hex_val(in[i + 1]);
                int lo = hex_val(in[i + 2]);
                if (hi >= 0 && lo >= 0)
                {
                    out.push_back(static_cast<char>((hi << 4) | lo));
                    i += 2;
                }
                else
                {
                    out.push_back(in[i]);
                }
            }
            else
            {
                out.push_back(in[i]);
            }
        }
        return out;
    }

    std::string trim(const std::string &s)
    {
        size_t start = 0;
        while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start])))
        {
            ++start;
        }
        size_t end = s.size();
        while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1])))
        {
            --end;
        }
        return s.substr(start, end - start);
    }

    std::string to_lower(std::string s)
    {
        for (char &c : s)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return s;
    }

    std::vector<std::pair<std::string, std::string>> parse_form_body(const std::string &body)
    {
        std::vector<std::pair<std::string, std::string>> fields;
        size_t pos = 0;
        while (pos < body.size())
        {
            size_t amp = body.find('&', pos);
            std::string pair = (amp == std::string::npos) ? body.substr(pos) : body.substr(pos, amp - pos);
            size_t eq = pair.find('=');
            if (eq != std::string::npos)
            {
                fields.emplace_back(url_decode(pair.substr(0, eq)), url_decode(pair.substr(eq + 1)));
            }
            else if (!pair.empty())
            {
                fields.emplace_back(url_decode(pair), "");
            }
            if (amp == std::string::npos)
                break;
            pos = amp + 1;
        }
        return fields;
    }

    std::string get_field(const std::vector<std::pair<std::string, std::string>> &fields, const char *key)
    {
        for (const auto &kv : fields)
        {
            if (kv.first == key)
            {
                return kv.second;
            }
        }
        return "";
    }

    bool has_field(const std::vector<std::pair<std::string, std::string>> &fields, const char *key)
    {
        for (const auto &kv : fields)
        {
            if (kv.first == key)
            {
                return true;
            }
        }
        return false;
    }

    std::string find_existing_password(const persistent::DeviceConfig &existing, const std::string &ssid)
    {
        for (size_t i = 0; i < existing.wifi_count && i < persistent::MAX_WIFI_NETWORKS; ++i)
        {
            if (ssid == existing.wifi[i].ssid)
            {
                return std::string(existing.wifi[i].password);
            }
        }
        return "";
    }

    std::string format_pois_text(const persistent::DeviceConfig &cfg)
    {
        std::ostringstream oss;
        for (size_t i = 0; i < cfg.poi_count && i < persistent::MAX_POIS; ++i)
        {
            if (i > 0)
                oss << "\n";
            oss << cfg.pois[i].x << "," << cfg.pois[i].y;
        }
        return oss.str();
    }

    std::string build_http_response(const char *status, const char *content_type, const std::string &body, const char *extra_headers = "")
    {
        std::ostringstream oss;
        oss << "HTTP/1.1 " << status << "\r\n"
            << "Content-Type: " << content_type << "\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Cache-Control: no-store\r\n"
            << "Connection: close\r\n"
            << extra_headers
            << "\r\n"
            << body;
        return oss.str();
    }

    std::string build_config_page(const PortalContext &ctx, const persistent::DeviceConfig &form_cfg, const std::string &error_msg = "")
    {
        std::ostringstream html;
        html << "<!DOCTYPE html><html><head><meta charset='utf-8'>"
             << "<meta name='viewport' content='width=device-width,initial-scale=1'>"
             << "<title>Rain Radar Setup</title><style>"
             << "body{font-family:-apple-system,BlinkMacSystemFont,sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:16px}"
             << ".card{max-width:520px;margin:0 auto;background:#1e293b;border-radius:12px;padding:20px;box-shadow:0 4px 20px rgba(0,0,0,.35)}"
             << "h1{margin:0 0 4px;font-size:22px;color:#38bdf8}"
             << "h2{margin:20px 0 8px;font-size:15px;color:#94a3b8;text-transform:uppercase;letter-spacing:.05em;border-top:1px solid #334155;padding-top:14px}"
             << "p.sub{margin:0 0 14px;font-size:13px;color:#94a3b8}"
             << "label{display:block;font-size:13px;margin:10px 0 4px;color:#cbd5e1}"
             << "input,textarea{width:100%;box-sizing:border-box;padding:10px;border-radius:8px;border:1px solid #475569;background:#0f172a;color:#f8fafc;font-size:15px}"
             << "textarea{font-family:monospace;resize:vertical}"
             << ".chips{display:flex;flex-wrap:wrap;gap:6px;margin:6px 0 10px}"
             << ".chip{background:#334155;color:#f1f5f9;border:1px solid #475569;border-radius:16px;padding:6px 11px;font-size:13px;cursor:pointer}"
             << ".chip:active{background:#38bdf8;color:#0f172a}"
             << ".row{display:flex;gap:8px;align-items:center}"
             << ".row input{flex:1;min-width:0}"
             << ".eye{padding:10px 12px;border-radius:8px;border:1px solid #475569;background:#334155;color:#e2e8f0;font-size:13px;cursor:pointer;white-space:nowrap}"
             << ".chk{display:flex;align-items:center;gap:6px;font-size:12px;color:#94a3b8;margin-top:4px}"
             << ".chk input{width:auto;margin:0}"
             << ".btn{width:100%;padding:12px;border:0;border-radius:8px;font-size:16px;font-weight:600;cursor:pointer;margin-top:16px}"
             << ".btn-save{background:#0ea5e9;color:#fff}"
             << ".btn-warn{background:#b45309;color:#fff;margin-top:8px}"
             << ".btn-cancel{background:#475569;color:#f1f5f9;margin-top:8px}"
             << ".err{background:#7f1d1d;color:#fecaca;padding:10px 12px;border-radius:8px;margin-bottom:12px;font-size:14px}"
             << ".hint{font-size:12px;color:#94a3b8;margin-top:3px}"
             << "details{margin-top:10px}summary{cursor:pointer;font-size:13px;color:#38bdf8}"
             << "</style></head><body><div class='card'>"
             << "<h1>Rain Radar Setup</h1>"
             << "<p class='sub'>Configure Wi-Fi and display settings. Saved in non-volatile flash.</p>";

        if (!error_msg.empty())
        {
            html << "<div class='err'>" << html_escape(error_msg) << "</div>";
        }

        html << "<form method='POST' action='/save'>";

        html << "<h2>Wi-Fi Networks</h2>";
        if (!ctx.scanned_networks.empty())
        {
            html << "<div class='hint'>Tap a nearby network to fill Primary SSID:</div><div class='chips'>";
            for (const auto &net : ctx.scanned_networks)
            {
                html << "<button type='button' class='chip' onclick=\"document.getElementById('ssid0').value='"
                     << html_escape(js_escape(net.ssid)) << "'\">"
                     << html_escape(net.ssid) << " (" << net.rssi << " dBm)</button>";
            }
            html << "</div>";
        }

        for (size_t i = 0; i < persistent::MAX_WIFI_NETWORKS; ++i)
        {
            std::string existing_ssid = (i < form_cfg.wifi_count) ? std::string(form_cfg.wifi[i].ssid) : "";
            bool has_saved_pass = !existing_ssid.empty() && !find_existing_password(ctx.existing_config, existing_ssid).empty();

            if (i == 1)
            {
                bool open_backups = (form_cfg.wifi_count > 1);
                html << "<details" << (open_backups ? " open" : "") << "><summary>Backup Wi-Fi Networks (optional)</summary>";
            }

            html << "<label for='ssid" << i << "'>"
                 << (i == 0 ? "Primary Wi-Fi SSID *" : ("Backup Wi-Fi " + std::to_string(i + 1) + " SSID"))
                 << "</label>"
                 << "<input id='ssid" << i << "' name='ssid" << i
                 << "' maxlength='32' autocapitalize='none' autocomplete='off' autocorrect='off' spellcheck='false' value='"
                 << html_escape(existing_ssid) << "'" << (i == 0 ? " required" : "") << ">";

            html << "<label for='pass" << i << "'>"
                 << (i == 0 ? "Primary Wi-Fi Password" : ("Backup Wi-Fi " + std::to_string(i + 1) + " Password"))
                 << "</label>"
                 << "<div class='row'>"
                 << "<input id='pass" << i << "' name='pass" << i
                 << "' type='password' maxlength='64' autocapitalize='none' autocomplete='off' autocorrect='off' spellcheck='false' placeholder='"
                 << (has_saved_pass ? "Leave blank to keep saved password" : "Wi-Fi password (blank for open)") << "'>"
                 << "<button type='button' class='eye' onclick=\"var p=document.getElementById('pass" << i
                 << "');if(p.type==='password'){p.type='text';this.textContent='Hide';}else{p.type='password';this.textContent='Show';}\">Show</button>"
                 << "</div>";

            if (has_saved_pass)
            {
                html << "<label class='chk'><input type='checkbox' name='clear_pass" << i << "' value='1'>Clear saved password (open network)</label>";
            }

            if (i == persistent::MAX_WIFI_NETWORKS - 1)
            {
                html << "</details>";
            }
        }

        html << "<h2>Server Settings</h2>";
        html << "<label for='host'>Server Hostname *</label>"
             << "<input id='host' name='host' maxlength='128' required value='"
             << html_escape(form_cfg.server_host) << "'>";

        html << "<label for='deploy'>Deployment Index (0-99) *</label>"
             << "<input id='deploy' name='deploy' type='number' min='0' max='99' required value='"
             << static_cast<int>(form_cfg.deploy_index) << "'>"
             << "<div class='hint'>Requests /&lt;index&gt;/quantized*.bin from server</div>";

        html << "<h2>Points of Interest</h2>";
        html << "<label for='pois'>Marker Coordinates (one x,y per line, max 8)</label>"
             << "<textarea id='pois' name='pois' rows='4' placeholder='100,150&#10;200,250'>"
             << html_escape(format_pois_text(form_cfg)) << "</textarea>"
             << "<div class='hint'>Pixel coordinates on 800x480 display. Leave blank for none.</div>";

        html << "<button type='submit' class='btn btn-save'>Save &amp; Reboot</button></form>";

        html << "<h2>Setup AP Password</h2>"
             << "<p class='hint'>Current AP password: <strong>" << html_escape(ctx.existing_config.ap_password)
             << "</strong> (persisted across reboots).</p>"
             << "<form method='POST' action='/regen_pass'>"
             << "<button type='submit' class='btn btn-warn'>Generate New AP Password &amp; Reboot</button></form>";

        if (ctx.has_valid_config)
        {
            html << "<form method='POST' action='/cancel'>"
                 << "<button type='submit' class='btn btn-cancel'>Cancel &amp; Resume Normal Mode</button></form>";
        }

        html << "</div></body></html>";
        return html.str();
    }

    std::string build_message_page(const char *title, const std::string &message)
    {
        std::ostringstream html;
        html << "<!DOCTYPE html><html><head><meta charset='utf-8'>"
             << "<meta name='viewport' content='width=device-width,initial-scale=1'>"
             << "<title>" << title << "</title><style>"
             << "body{font-family:-apple-system,BlinkMacSystemFont,sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:24px}"
             << ".card{max-width:460px;margin:40px auto;background:#1e293b;border-radius:12px;padding:24px;text-align:center}"
             << "h1{color:#38bdf8;margin:0 0 12px;font-size:22px}p{color:#cbd5e1;line-height:1.5}"
             << "</style></head><body><div class='card'><h1>" << title << "</h1><p>"
             << html_escape(message) << "</p></div></body></html>";
        return html.str();
    }

    bool parse_and_validate_save(
        const PortalContext &ctx,
        const std::string &body,
        persistent::DeviceConfig &out_cfg,
        std::string &out_error)
    {
        auto fields = parse_form_body(body);
        out_cfg = persistent::default_config();
        // Preserve the existing persistent AP password
        strncpy(out_cfg.ap_password, ctx.existing_config.ap_password, persistent::MAX_AP_PASS_LEN);
        out_cfg.ap_password[persistent::MAX_AP_PASS_LEN] = '\0';

        // 1. Parse Wi-Fi networks (compact non-empty entries into slots 0..MAX_WIFI_NETWORKS-1)
        uint8_t wifi_idx = 0;
        for (size_t i = 0; i < persistent::MAX_WIFI_NETWORKS; ++i)
        {
            std::string ssid_key = "ssid" + std::to_string(i);
            std::string pass_key = "pass" + std::to_string(i);
            std::string clear_key = "clear_pass" + std::to_string(i);

            std::string ssid = trim(get_field(fields, ssid_key.c_str()));
            std::string pass = get_field(fields, pass_key.c_str());
            bool clear_pass = has_field(fields, clear_key.c_str());

            if (ssid.empty())
            {
                continue;
            }
            if (ssid.size() > persistent::MAX_SSID_LEN)
            {
                out_error = "Wi-Fi SSID cannot exceed 32 characters.";
                return false;
            }
            if (pass.empty() && !clear_pass)
            {
                // Preserve saved password if editing the same SSID
                pass = find_existing_password(ctx.existing_config, ssid);
            }
            if (pass.size() > persistent::MAX_PASS_LEN)
            {
                out_error = "Wi-Fi password cannot exceed 64 characters.";
                return false;
            }

            strncpy(out_cfg.wifi[wifi_idx].ssid, ssid.c_str(), persistent::MAX_SSID_LEN);
            out_cfg.wifi[wifi_idx].ssid[persistent::MAX_SSID_LEN] = '\0';
            strncpy(out_cfg.wifi[wifi_idx].password, pass.c_str(), persistent::MAX_PASS_LEN);
            out_cfg.wifi[wifi_idx].password[persistent::MAX_PASS_LEN] = '\0';
            ++wifi_idx;
        }
        out_cfg.wifi_count = wifi_idx;
        if (out_cfg.wifi_count == 0)
        {
            out_error = "Please enter at least one Wi-Fi SSID.";
            return false;
        }

        // 2. Server hostname
        std::string host = trim(get_field(fields, "host"));
        // Strip accidental http:// or https:// prefix and trailing slash
        if (host.rfind("https://", 0) == 0)
            host = host.substr(8);
        else if (host.rfind("http://", 0) == 0)
            host = host.substr(7);
        while (!host.empty() && host.back() == '/')
            host.pop_back();

        if (host.empty() || host.size() > persistent::MAX_HOST_LEN)
        {
            out_error = "Server hostname must be between 1 and 128 characters.";
            return false;
        }
        strncpy(out_cfg.server_host, host.c_str(), persistent::MAX_HOST_LEN);
        out_cfg.server_host[persistent::MAX_HOST_LEN] = '\0';

        // 3. Deployment index
        std::string deploy_str = trim(get_field(fields, "deploy"));
        if (deploy_str.empty())
        {
            out_error = "Deployment index is required.";
            return false;
        }
        char *endptr = nullptr;
        long deploy_val = std::strtol(deploy_str.c_str(), &endptr, 10);
        if (!endptr || *endptr != '\0' || deploy_val < 0 || deploy_val > 99)
        {
            out_error = "Deployment index must be an integer between 0 and 99.";
            return false;
        }
        out_cfg.deploy_index = static_cast<uint8_t>(deploy_val);

        // 4. Points of Interest
        std::string pois_raw = get_field(fields, "pois");
        std::istringstream iss(pois_raw);
        std::string line;
        uint8_t poi_idx = 0;
        while (std::getline(iss, line))
        {
            line = trim(line);
            if (line.empty())
                continue;
            if (poi_idx >= persistent::MAX_POIS)
            {
                out_error = "Maximum 8 points of interest allowed.";
                return false;
            }
            size_t comma = line.find(',');
            if (comma == std::string::npos)
            {
                out_error = "Invalid POI format '" + line + "'. Use x,y (e.g. 100,150).";
                return false;
            }
            std::string xs = trim(line.substr(0, comma));
            std::string ys = trim(line.substr(comma + 1));
            char *ex = nullptr;
            char *ey = nullptr;
            long x = std::strtol(xs.c_str(), &ex, 10);
            long y = std::strtol(ys.c_str(), &ey, 10);
            if (xs.empty() || ys.empty() || !ex || *ex != '\0' || !ey || *ey != '\0' ||
                x < 0 || x >= 800 || y < 0 || y >= 480)
            {
                out_error = "POI '" + line + "' out of range (x: 0..799, y: 0..479).";
                return false;
            }
            out_cfg.pois[poi_idx].x = static_cast<int16_t>(x);
            out_cfg.pois[poi_idx].y = static_cast<int16_t>(y);
            ++poi_idx;
        }
        out_cfg.poi_count = poi_idx;

        return true;
    }

    // ---- lwIP Raw TCP HTTP Server ----

    void http_close_conn(struct tcp_pcb *pcb, HttpConnState *state)
    {
        if (pcb)
        {
            tcp_arg(pcb, nullptr);
            tcp_recv(pcb, nullptr);
            tcp_sent(pcb, nullptr);
            tcp_err(pcb, nullptr);
            tcp_poll(pcb, nullptr, 0);
            err_t err = tcp_close(pcb);
            if (err != ERR_OK)
            {
                tcp_abort(pcb);
            }
        }
        delete state;
    }

    void http_send_more(struct tcp_pcb *pcb, HttpConnState *state)
    {
        if (!pcb || !state)
            return;

        while (state->tx_offset < state->tx_buf.size())
        {
            u16_t avail = tcp_sndbuf(pcb);
            if (avail == 0)
            {
                break;
            }
            size_t remaining = state->tx_buf.size() - state->tx_offset;
            u16_t chunk = static_cast<u16_t>(std::min<size_t>(remaining, avail));
            err_t err = tcp_write(pcb, state->tx_buf.data() + state->tx_offset, chunk, TCP_WRITE_FLAG_COPY);
            if (err == ERR_OK)
            {
                state->tx_offset += chunk;
            }
            else if (err == ERR_MEM)
            {
                break;
            }
            else
            {
                http_close_conn(pcb, state);
                return;
            }
        }

        tcp_output(pcb);

        if (state->tx_offset >= state->tx_buf.size())
        {
            http_close_conn(pcb, state);
        }
    }

    err_t http_sent_cb(void *arg, struct tcp_pcb *pcb, u16_t len)
    {
        (void)len;
        auto *state = static_cast<HttpConnState *>(arg);
        if (!state)
            return ERR_OK;
        state->poll_ticks = 0;
        http_send_more(pcb, state);
        return ERR_OK;
    }

    void http_err_cb(void *arg, err_t err)
    {
        (void)err;
        auto *state = static_cast<HttpConnState *>(arg);
        // pcb is already freed by lwIP on tcp_err
        delete state;
    }

    err_t http_poll_cb(void *arg, struct tcp_pcb *pcb)
    {
        auto *state = static_cast<HttpConnState *>(arg);
        if (!state)
        {
            tcp_abort(pcb);
            return ERR_ABRT;
        }
        if (state->response_started && state->tx_offset < state->tx_buf.size())
        {
            http_send_more(pcb, state);
            return ERR_OK;
        }
        if (++state->poll_ticks >= 10)
        {
            http_close_conn(pcb, state);
        }
        return ERR_OK;
    }

    std::string extract_header_value(const std::string &headers, const char *header_name_lower)
    {
        std::istringstream iss(headers);
        std::string line;
        // skip request line
        std::getline(iss, line);
        while (std::getline(iss, line))
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            size_t colon = line.find(':');
            if (colon != std::string::npos)
            {
                std::string name = to_lower(trim(line.substr(0, colon)));
                if (name == header_name_lower)
                {
                    return trim(line.substr(colon + 1));
                }
            }
        }
        return "";
    }

    void dispatch_http_request(struct tcp_pcb *pcb, HttpConnState *state, const std::string &headers, const std::string &body)
    {
        PortalContext *ctx = state->ctx;
        ctx->last_activity_ms = to_ms_since_boot(get_absolute_time());

        // Parse request line: METHOD PATH HTTP/1.x
        size_t line_end = headers.find("\r\n");
        std::string req_line = (line_end == std::string::npos) ? headers : headers.substr(0, line_end);
        std::istringstream rl(req_line);
        std::string method, path;
        rl >> method >> path;

        // Strip query string
        size_t q = path.find('?');
        if (q != std::string::npos)
            path = path.substr(0, q);

        std::string host = to_lower(extract_header_value(headers, "host"));
        printf("HTTP %s %s (Host: %s)\n", method.c_str(), path.c_str(), host.c_str());

        if (method == "GET" && path == "/favicon.ico")
        {
            state->tx_buf = "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n";
        }
        else if (method == "POST" && path == "/save")
        {
            persistent::DeviceConfig candidate{};
            std::string err_msg;
            if (parse_and_validate_save(*ctx, body, candidate, err_msg))
            {
                ctx->pending_config = candidate;
                ctx->config_saved = true;
                std::string msg = "Settings saved! Rebooting and connecting to \"" +
                                  std::string(candidate.wifi[0].ssid) +
                                  "\". You can close this window.";
                state->tx_buf = build_http_response("200 OK", "text/html; charset=utf-8",
                                                    build_message_page("Saved!", msg));
            }
            else
            {
                state->tx_buf = build_http_response("200 OK", "text/html; charset=utf-8",
                                                    build_config_page(*ctx, candidate, err_msg));
            }
        }
        else if (method == "POST" && path == "/regen_pass")
        {
            std::string new_pass = generate_ap_password();
            ctx->pending_config = ctx->existing_config;
            strncpy(ctx->pending_config.ap_password, new_pass.c_str(), persistent::MAX_AP_PASS_LEN);
            ctx->pending_config.ap_password[persistent::MAX_AP_PASS_LEN] = '\0';
            ctx->regen_password = true;
            std::string msg = "Generated new AP password \"" + new_pass +
                              "\". Rebooting back into Setup Mode now—check the display and reconnect with the new password.";
            state->tx_buf = build_http_response("200 OK", "text/html; charset=utf-8",
                                                build_message_page("New AP Password", msg));
        }
        else if (method == "POST" && path == "/cancel" && ctx->has_valid_config)
        {
            ctx->portal_cancelled = true;
            state->tx_buf = build_http_response("200 OK", "text/html; charset=utf-8",
                                                build_message_page("Cancelled", "Exiting setup mode and resuming normal operation."));
        }
        else if (method == "GET" && path == "/" && (host.empty() || host == AP_IP_STR || host == std::string(AP_IP_STR) + ":80"))
        {
            state->tx_buf = build_http_response("200 OK", "text/html; charset=utf-8",
                                                build_config_page(*ctx, ctx->existing_config));
        }
        else
        {
            // Redirect captive portal probes and other paths to http://192.168.4.1/
            state->tx_buf = build_http_response("302 Found", "text/plain", "Redirecting to setup...",
                                                "Location: http://192.168.4.1/\r\n");
        }

        state->response_started = true;
        state->tx_offset = 0;
        http_send_more(pcb, state);
    }

    err_t http_recv_cb(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
    {
        auto *state = static_cast<HttpConnState *>(arg);
        if (!state)
        {
            if (p)
                pbuf_free(p);
            tcp_abort(pcb);
            return ERR_ABRT;
        }

        if (err != ERR_OK || p == nullptr)
        {
            if (p)
                pbuf_free(p);
            if (!state->response_started)
            {
                http_close_conn(pcb, state);
            }
            return ERR_OK;
        }

        state->poll_ticks = 0;
        tcp_recved(pcb, p->tot_len);

        if (!state->response_started && state->rx_buf.size() < MAX_HTTP_REQ_BYTES)
        {
            for (struct pbuf *q = p; q != nullptr; q = q->next)
            {
                size_t room = MAX_HTTP_REQ_BYTES - state->rx_buf.size();
                size_t to_copy = std::min<size_t>(q->len, room);
                state->rx_buf.append(static_cast<const char *>(q->payload), to_copy);
            }
        }
        pbuf_free(p);

        if (state->response_started)
        {
            return ERR_OK;
        }

        size_t hdr_end = state->rx_buf.find("\r\n\r\n");
        if (hdr_end == std::string::npos)
        {
            if (state->rx_buf.size() >= MAX_HTTP_REQ_BYTES)
            {
                state->tx_buf = build_http_response("413 Payload Too Large", "text/plain", "Request too large");
                state->response_started = true;
                http_send_more(pcb, state);
            }
            return ERR_OK;
        }

        std::string headers = state->rx_buf.substr(0, hdr_end);
        size_t body_start = hdr_end + 4;
        size_t content_len = 0;
        std::string cl_str = extract_header_value(headers, "content-length");
        if (!cl_str.empty())
        {
            long cl = std::strtol(cl_str.c_str(), nullptr, 10);
            if (cl > 0)
            {
                content_len = static_cast<size_t>(cl);
            }
        }

        if (body_start + content_len > MAX_HTTP_REQ_BYTES)
        {
            state->tx_buf = build_http_response("413 Payload Too Large", "text/plain", "Request body too large");
            state->response_started = true;
            http_send_more(pcb, state);
            return ERR_OK;
        }

        if (state->rx_buf.size() < body_start + content_len)
        {
            // Wait for remaining POST body packets
            return ERR_OK;
        }

        std::string body = state->rx_buf.substr(body_start, content_len);
        dispatch_http_request(pcb, state, headers, body);
        return ERR_OK;
    }

    err_t http_accept_cb(void *arg, struct tcp_pcb *client_pcb, err_t err)
    {
        auto *ctx = static_cast<PortalContext *>(arg);
        if (err != ERR_OK || client_pcb == nullptr || !ctx)
        {
            return ERR_VAL;
        }

        auto *state = new (std::nothrow) HttpConnState();
        if (!state)
        {
            tcp_abort(client_pcb);
            return ERR_ABRT;
        }
        state->ctx = ctx;

        tcp_arg(client_pcb, state);
        tcp_recv(client_pcb, http_recv_cb);
        tcp_sent(client_pcb, http_sent_cb);
        tcp_err(client_pcb, http_err_cb);
        tcp_poll(client_pcb, http_poll_cb, 2); // poll every ~1 second
        return ERR_OK;
    }

    // ---- E-Ink Setup Screen Rendering ----

    void draw_wifi_qr(InkyFrame &graphics, const std::string &ssid, const std::string &password, int box_x, int box_y, int box_size)
    {
        // Standard Wi-Fi QR payload: WIFI:T:WPA;S:<ssid>;P:<pass>;;
        std::string qr_text = "WIFI:T:WPA;S:" + ssid + ";P:" + password + ";;";

        constexpr int MAX_QR_VER = 10;
        uint8_t qr_buf[qrcodegen_BUFFER_LEN_FOR_VERSION(MAX_QR_VER)];
        uint8_t temp_buf[qrcodegen_BUFFER_LEN_FOR_VERSION(MAX_QR_VER)];

        bool ok = qrcodegen_encodeText(
            qr_text.c_str(),
            temp_buf,
            qr_buf,
            qrcodegen_Ecc_MEDIUM,
            qrcodegen_VERSION_MIN,
            MAX_QR_VER,
            qrcodegen_Mask_AUTO,
            true);

        if (!ok)
        {
            printf("Failed to generate Wi-Fi QR code\n");
            return;
        }

        int modules = qrcodegen_getSize(qr_buf);
        const int quiet_zone = 2; // modules of white margin on each side
        int total_modules = modules + 2 * quiet_zone;
        int scale = box_size / total_modules;
        if (scale < 2)
            scale = 2;

        int drawn_size = total_modules * scale;
        int origin_x = box_x + (box_size - drawn_size) / 2;
        int origin_y = box_y + (box_size - drawn_size) / 2;

        // Border and crisp white quiet zone
        graphics.set_pen(Colours::BLACK);
        graphics.rectangle(Rect(origin_x - 3, origin_y - 3, drawn_size + 6, drawn_size + 6));
        graphics.set_pen(Colours::WHITE);
        graphics.rectangle(Rect(origin_x, origin_y, drawn_size, drawn_size));

        graphics.set_pen(Colours::BLACK);
        for (int y = 0; y < modules; ++y)
        {
            for (int x = 0; x < modules; ++x)
            {
                if (qrcodegen_getModule(qr_buf, x, y))
                {
                    graphics.rectangle(Rect(
                        origin_x + (x + quiet_zone) * scale,
                        origin_y + (y + quiet_zone) * scale,
                        scale,
                        scale));
                }
            }
        }
    }

    void draw_setup_section_header(InkyFrame &graphics, const char *title, int x, int y, int width)
    {
        graphics.set_pen(Colours::BLUE);
        graphics.text(title, Point(x, y), width, 2);
        graphics.set_pen(Colours::BLACK);
        graphics.rectangle(Rect(x, y + 19, width, 1));
    }

    void draw_setup_screen(
        InkyFrame &graphics,
        const std::string &ap_ssid,
        const std::string &ap_password,
        const char *reason)
    {
        graphics.set_font("bitmap8");
        graphics.set_pen(Colours::WHITE);
        graphics.clear();

        // Top header banner
        graphics.set_pen(Colours::BLUE);
        graphics.rectangle(Rect(0, 0, graphics.width, 56));
        graphics.set_pen(Colours::WHITE);
        graphics.text("Rain Radar - Setup Mode", Point(20, 16), graphics.width - 40, 3);

        // ---- Left column: smaller Wi-Fi QR code + credentials + URL ----
        const int left_x = 20;
        const int left_w = 252;

        const int qr_box_size = 180;
        const int qr_box_x = left_x + (left_w - qr_box_size) / 2;
        const int qr_box_y = 66;
        draw_wifi_qr(graphics, ap_ssid, ap_password, qr_box_x, qr_box_y, qr_box_size);

        graphics.set_pen(Colours::BLACK);
        const char *qr_caption = "Scan to join Wi-Fi";
        int cap_w = graphics.measure_text(qr_caption, 2);
        graphics.text(qr_caption, Point(left_x + (left_w - cap_w) / 2, qr_box_y + qr_box_size + 6), left_w, 2);

        // Normal-sized SSID & password box underneath QR code
        const int cred_x = left_x;
        const int cred_y = 278;
        const int cred_w = left_w;
        const int cred_h = 114;
        graphics.set_pen(Colours::BLACK);
        graphics.rectangle(Rect(cred_x - 2, cred_y - 2, cred_w + 4, cred_h + 4));
        graphics.set_pen(Colours::YELLOW);
        graphics.rectangle(Rect(cred_x, cred_y, cred_w, cred_h));

        graphics.set_pen(Colours::BLACK);
        graphics.text("SSID:", Point(cred_x + 10, cred_y + 8), cred_w - 20, 2);
        graphics.set_pen(Colours::BLUE);
        graphics.text(ap_ssid, Point(cred_x + 10, cred_y + 28), cred_w - 20, 2);

        graphics.set_pen(Colours::BLACK);
        graphics.text("Pass:", Point(cred_x + 10, cred_y + 56), 60, 2);
        graphics.set_pen(Colours::RED);
        graphics.text(ap_password, Point(cred_x + 68, cred_y + 56), cred_w - 78, 2);

        graphics.set_pen(Colours::BLACK);
        graphics.text("(all lowercase)", Point(cred_x + 10, cred_y + 82), cred_w - 20, 2);

        // Portal URL under credentials
        graphics.set_pen(Colours::BLACK);
        graphics.text("Open in browser:", Point(left_x, 406), left_w, 2);
        graphics.set_pen(Colours::BLUE);
        graphics.text(std::string("http://") + AP_IP_STR, Point(left_x, 428), left_w, 2);

        // Vertical column divider
        graphics.set_pen(Colours::BLACK);
        graphics.rectangle(Rect(284, 66, 1, graphics.height - 82));

        // ---- Right column: Setup steps, Timeout/Config info, Programming guide ----
        const int right_x = 298;
        const int right_w = graphics.width - right_x - 18;

        // Section 1: Setup
        draw_setup_section_header(graphics, "Setup", right_x, 66, right_w);
        graphics.set_pen(Colours::BLACK);
        std::string setup_text;
        if (reason && reason[0] != '\0')
        {
            setup_text += std::string(reason) + "\n";
        }
        setup_text += "1. Join Wi-Fi & open http://192.168.4.1\n";
        setup_text += "2. Enter Wi-Fi, server & POIs, then Save.";
        graphics.text(setup_text, Point(right_x, 92), right_w, 2);

        // Section 2: Timeout & Config Mode
        draw_setup_section_header(graphics, "Timeout & Config Mode", right_x, 166, right_w);
        graphics.set_pen(Colours::BLACK);
        graphics.text(
            "Will auto restart after 10 mins of inactivity.\n"
            "Hold any button A-E for 3s to enter config mode.",
            Point(right_x, 192), right_w, 2);

        // Section 3: Programming New Images
        draw_setup_section_header(graphics, "Programming New Images", right_x, 272, right_w);
        graphics.set_pen(Colours::BLACK);
        graphics.text(
            "1. Connect USB cable to your computer.\n"
            "2. Hold BOOTSEL (on the Pico) and tap Reset (on the frame), then release BOOTSEL.\n"
            "3. Copy the .uf2 file onto the USB drive (RPI-RP2 or RP2350). Saved settings are kept.",
            Point(right_x, 298), right_w, 2);
    }

    constexpr InkyFrame::LED PORTAL_BUTTON_LEDS[5] = {
        InkyFrame::LED_A,
        InkyFrame::LED_B,
        InkyFrame::LED_C,
        InkyFrame::LED_D,
        InkyFrame::LED_E,
    };

    void clear_portal_leds(InkyFrame &frame)
    {
        for (auto led : PORTAL_BUTTON_LEDS)
        {
            frame.led(led, 0);
        }
        frame.led(InkyFrame::LED_CONNECTION, 0);
        frame.led(InkyFrame::LED_ACTIVITY, 0);
    }

    // Smooth travelling pulse gliding from LED A -> B -> C -> D -> E -> A
    void update_portal_led_wave(InkyFrame &frame, uint32_t now_ms)
    {
        // One full cycle across 5 LEDs every 1.5s (300 ms per LED)
        float pos = fmodf(static_cast<float>(now_ms) / 300.0f, 5.0f);
        constexpr float HALF_WIDTH = 1.3f;
        for (int i = 0; i < 5; ++i)
        {
            float dist = fabsf(pos - static_cast<float>(i));
            if (dist > 2.5f)
            {
                dist = 5.0f - dist; // circular wrap from E back to A
            }
            uint8_t brightness = 0;
            if (dist < HALF_WIDTH)
            {
                float wave = 0.5f * (1.0f + cosf(static_cast<float>(M_PI) * dist / HALF_WIDTH));
                brightness = static_cast<uint8_t>(wave * 90.0f);
            }
            frame.led(PORTAL_BUTTON_LEDS[i], brightness);
        }
    }

} // namespace

namespace config_portal
{
    PortalResult run_config_portal(
        InkyFrame &inky_frame,
        const persistent::DeviceConfig &current_config,
        bool has_valid_config,
        const char *reason)
    {
        PortalContext ctx;
        ctx.existing_config = current_config;
        ctx.has_valid_config = has_valid_config;

        // Reuse stored AP password; generate & persist one if none exists yet
        if (ctx.existing_config.ap_password[0] == '\0')
        {
            std::string generated = generate_ap_password();
            strncpy(ctx.existing_config.ap_password, generated.c_str(), persistent::MAX_AP_PASS_LEN);
            ctx.existing_config.ap_password[persistent::MAX_AP_PASS_LEN] = '\0';
            persistent::save_config(ctx.existing_config);
        }
        std::string ap_password(ctx.existing_config.ap_password);

        printf("========================================\n");
        printf("Entering Config Portal Mode (%s)\n", reason ? reason : "");
        printf("  AP SSID : %s\n", AP_SSID);
        printf("  AP PASS : %s\n", ap_password.c_str());
        printf("  URL     : http://%s\n", AP_IP_STR);
        printf("========================================\n");

        clear_portal_leds(inky_frame);

        if (cyw43_arch_init_with_country(CYW43_COUNTRY_UK))
        {
            printf("Failed to initialize CYW43 for config portal!\n");
            clear_portal_leds(inky_frame);
            return PortalResult::TIMED_OUT;
        }

        ctx.scanned_networks = scan_nearby_wifi(ctx.scan_state);
        ctx.last_activity_ms = to_ms_since_boot(get_absolute_time());

        // Start Access Point
        cyw43_arch_enable_ap_mode(AP_SSID, ap_password.c_str(), CYW43_AUTH_WPA2_AES_PSK);

        ip4_addr_t gw, mask;
        IP4_ADDR(&gw, 192, 168, 4, 1);
        IP4_ADDR(&mask, 255, 255, 255, 0);

        dhcp_server_t dhcp_server{};
        dns_server_t dns_server{};

        cyw43_arch_lwip_begin();
        netif_set_addr(&cyw43_state.netif[CYW43_ITF_AP], &gw, &mask, &gw);
        netif_set_default(&cyw43_state.netif[CYW43_ITF_AP]);

        ip_addr_t gw_ip, mask_ip;
        ip_addr_copy_from_ip4(gw_ip, gw);
        ip_addr_copy_from_ip4(mask_ip, mask);

        dhcp_server_init(&dhcp_server, &gw_ip, &mask_ip);
        dns_server_init(&dns_server, &gw_ip);

        struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_ANY);
        if (pcb)
        {
            err_t err = tcp_bind(pcb, IP_ANY_TYPE, 80);
            if (err == ERR_OK)
            {
                ctx.server_pcb = tcp_listen_with_backlog(pcb, 8);
                if (ctx.server_pcb)
                {
                    tcp_arg(ctx.server_pcb, &ctx);
                    tcp_accept(ctx.server_pcb, http_accept_cb);
                }
                else
                {
                    tcp_close(pcb);
                }
            }
            else
            {
                printf("Failed to bind HTTP server to port 80: %d\n", err);
                tcp_close(pcb);
            }
        }
        cyw43_arch_lwip_end();

        if (!ctx.server_pcb)
        {
            printf("Failed to start HTTP server for config portal!\n");
            cyw43_arch_lwip_begin();
            dns_server_deinit(&dns_server);
            dhcp_server_deinit(&dhcp_server);
            cyw43_arch_lwip_end();
            cyw43_arch_deinit();
            clear_portal_leds(inky_frame);
            return PortalResult::TIMED_OUT;
        }

        // Draw instructions + Wi-Fi QR code on e-ink screen
        draw_setup_screen(inky_frame, AP_SSID, ap_password, reason);
        inky_frame.update(true);

        // Reset activity timer after the e-ink refresh finishes
        ctx.last_activity_ms = to_ms_since_boot(get_absolute_time());
        printf("Config portal ready and waiting for user...\n");

        PortalResult portal_result = PortalResult::TIMED_OUT;
        while (true)
        {
            uint32_t now_ms = to_ms_since_boot(get_absolute_time());
            update_portal_led_wave(inky_frame, now_ms);

            if (ctx.config_saved)
            {
                printf("New configuration received! Waiting briefly for HTTP response flush...\n");
                portal_result = PortalResult::SAVED;
                sleep_ms(1500);
                break;
            }

            if (ctx.regen_password)
            {
                printf("AP password regeneration requested! Waiting briefly for HTTP response flush...\n");
                portal_result = PortalResult::REGEN_PASSWORD;
                sleep_ms(1500);
                break;
            }

            if (ctx.portal_cancelled)
            {
                printf("Config portal cancelled by user.\n");
                portal_result = PortalResult::CANCELLED;
                sleep_ms(1000);
                break;
            }

            if ((now_ms - ctx.last_activity_ms) >= PORTAL_INACTIVITY_TIMEOUT_MS)
            {
                printf("Config portal timed out after inactivity.\n");
                portal_result = PortalResult::TIMED_OUT;
                break;
            }

            sleep_ms(25);
        }

        // Shut down network stack cleanly before writing to flash
        cyw43_arch_lwip_begin();
        if (ctx.server_pcb)
        {
            tcp_accept(ctx.server_pcb, nullptr);
            tcp_close(ctx.server_pcb);
            ctx.server_pcb = nullptr;
        }
        dns_server_deinit(&dns_server);
        dhcp_server_deinit(&dhcp_server);
        cyw43_arch_lwip_end();

        cyw43_arch_disable_ap_mode();
        sleep_ms(100);
        cyw43_arch_deinit();
        clear_portal_leds(inky_frame);

        if (portal_result == PortalResult::SAVED)
        {
            persistent::save_config(ctx.pending_config);
            persistent::RuntimeState fresh_state = persistent::default_state();
            persistent::save_state(fresh_state);
        }
        else if (portal_result == PortalResult::REGEN_PASSWORD)
        {
            persistent::save_config(ctx.pending_config);
            persistent::RuntimeState st = persistent::read_state();
            st.enter_config_on_boot = 1;
            persistent::save_state(st);
        }

        return portal_result;
    }

} // namespace config_portal
