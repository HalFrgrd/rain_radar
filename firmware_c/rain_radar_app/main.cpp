#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iomanip>
#include <math.h>
#include <sstream>
#include <stdio.h>
#include <string>
#include <time.h>

#include "battery.hpp"
#include "config_portal.hpp"
#include "data_fetching.hpp"
#include "drivers/inky73/inky73.hpp"
#include "drivers/pcf85063a/pcf85063a.hpp"
#include "drivers/psram_display/psram_display.hpp"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/spi.h"
#include "hardware/uart.h"
#include "hardware/watchdog.h"
#include "inky_frame_7.hpp"
#include "persistent_data.hpp"
#include "pico/stdlib.h"
#include "pico/types.h"
#include "pico/util/datetime.h"
#include "pimoroni_common.hpp"
#include "rain_radar_common.hpp"
#include "wifi_setup.hpp"

using namespace pimoroni;

InkyFrame inky_frame;

namespace
{
    constexpr uint8_t ALL_BUTTONS_MASK = 0x1F; // Buttons A (bit 0) .. E (bit 4)
    constexpr uint32_t CONFIG_HOLD_MS = 3000;

    constexpr InkyFrame::LED BUTTON_LEDS[5] = {
        InkyFrame::LED_A,
        InkyFrame::LED_B,
        InkyFrame::LED_C,
        InkyFrame::LED_D,
        InkyFrame::LED_E,
    };

    void set_all_button_leds(InkyFrame &frame, uint8_t brightness)
    {
        for (auto led : BUTTON_LEDS)
        {
            frame.led(led, brightness);
        }
    }

    // Returns true if any button A-E is held down continuously for 3 seconds.
    // Displays a 5-LED progress bar across LEDs A-E while held.
    bool check_config_button_hold(InkyFrame &frame)
    {
        if ((InkyFrame::read_shift_register() & ALL_BUTTONS_MASK) == 0)
        {
            return false;
        }

        uint32_t start_ms = to_ms_since_boot(get_absolute_time());
        while ((InkyFrame::read_shift_register() & ALL_BUTTONS_MASK) != 0)
        {
            uint32_t elapsed = to_ms_since_boot(get_absolute_time()) - start_ms;

            int lit_count = static_cast<int>(elapsed / (CONFIG_HOLD_MS / 5)) + 1;
            if (lit_count > 5)
                lit_count = 5;
            for (int i = 0; i < 5; ++i)
            {
                frame.led(BUTTON_LEDS[i], (i < lit_count) ? 80 : 0);
            }

            if (elapsed >= CONFIG_HOLD_MS)
            {
                for (int f = 0; f < 3; ++f)
                {
                    set_all_button_leds(frame, 100);
                    sleep_ms(90);
                    set_all_button_leds(frame, 0);
                    sleep_ms(90);
                }

                uint32_t rel_start = to_ms_since_boot(get_absolute_time());
                while ((InkyFrame::read_shift_register() & ALL_BUTTONS_MASK) != 0 &&
                       (to_ms_since_boot(get_absolute_time()) - rel_start) < 2000)
                {
                    sleep_ms(25);
                }
                return true;
            }

            sleep_ms(25);
        }

        set_all_button_leds(frame, 0);
        return false;
    }

    void usb_wait_ms_or_button(uint32_t wait_ms)
    {
        uint32_t start_ms = to_ms_since_boot(get_absolute_time());
        while ((to_ms_since_boot(get_absolute_time()) - start_ms) < wait_ms)
        {
            if ((InkyFrame::read_shift_register() & ALL_BUTTONS_MASK) != 0)
            {
                printf("Button pressed during USB sleep, rebooting...\n");
                break;
            }
            sleep_ms(50);
        }
    }

    void draw_section_header(InkyFrame &graphics, const char *title, int x, int y, int width)
    {
        graphics.set_pen(Colours::BLUE);
        graphics.text(title, Point(x, y), width, 2);
        graphics.set_pen(Colours::BLACK);
        graphics.rectangle(Rect(x, y + 19, width, 1));
    }
} // namespace

datetime_t dt = {
    .year = 0,
    .month = 0,
    .day = 0,
    .dotw = 0,
    .hour = 0,
    .min = 0,
    .sec = 0,
};

int next_wakeup_min = 10;
int next_wakeup_hour = -1;

void draw_failure_screen(
    InkyFrame &graphics,
    const DiagInfo &diag,
    const persistent::DeviceConfig &config,
    int retry_delay_mins,
    uint16_t failure_count)
{
    graphics.set_font("bitmap8");
    graphics.set_pen(Colours::WHITE);
    graphics.clear();

    // 1. Top red header banner
    graphics.set_pen(Colours::RED);
    graphics.rectangle(Rect(0, 0, graphics.width, 56));
    graphics.set_pen(Colours::WHITE);
    std::string title = "Update failed: " + (diag.headline.empty() ? std::string(errToString(diag.err)) : diag.headline);
    uint8_t title_scale = (graphics.measure_text(title, 3) <= graphics.width - 32) ? 3 : 2;
    int title_y = (title_scale == 3) ? 16 : 20;
    graphics.text(title, Point(16, title_y), graphics.width - 32, title_scale);

    // 2. Highlighted cause box
    const int box_x = 16;
    const int box_y = 66;
    const int box_w = graphics.width - 32;
    const int box_h = 74;
    graphics.set_pen(Colours::BLACK);
    graphics.rectangle(Rect(box_x - 2, box_y - 2, box_w + 4, box_h + 4));
    graphics.set_pen(Colours::YELLOW);
    graphics.rectangle(Rect(box_x, box_y, box_w, box_h));

    graphics.set_pen(Colours::BLACK);
    std::string detail = diag.detail.empty() ? std::string("Unexpected error during update.") : diag.detail;
    graphics.text(detail, Point(box_x + 10, box_y + 8), box_w - 20, 2);

    std::ostringstream stage_line;
    stage_line << "Stage: " << failStageToString(diag.stage)
               << "   |   Code: " << errToString(diag.err);
    graphics.set_pen(Colours::RED);
    graphics.text(stage_line.str(), Point(box_x + 10, box_y + 50), box_w - 20, 2);

    // 3. Wi-Fi diagnostics section
    const int sec_x = 16;
    const int sec_w = graphics.width - 32;
    draw_section_header(graphics, "Wi-Fi", sec_x, 150, sec_w);

    graphics.set_pen(Colours::BLACK);
    if (diag.wifi_connected)
    {
        std::ostringstream wifi_ok;
        wifi_ok << "Connected: \"" << diag.connected_ssid << "\"   IP: "
                << (diag.ip_addr.empty() ? "unknown" : diag.ip_addr);
        if (diag.has_rssi)
        {
            wifi_ok << "   Signal: " << diag.rssi << " dBm";
        }
        graphics.text(wifi_ok.str(), Point(sec_x, 176), sec_w, 2);

        if (diag.wifi_attempts.size() > 1)
        {
            std::ostringstream prev;
            prev << "Earlier failed attempts: ";
            bool first = true;
            for (const auto &a : diag.wifi_attempts)
            {
                if (a.status_label == "Connected")
                    continue;
                if (!first)
                    prev << ", ";
                prev << "\"" << a.ssid << "\" (" << a.status_label << ")";
                first = false;
            }
            graphics.text(prev.str(), Point(sec_x, 198), sec_w, 2);
        }
    }
    else if (!diag.wifi_attempts.empty())
    {
        int y = 176;
        for (size_t i = 0; i < diag.wifi_attempts.size() && i < 3; ++i)
        {
            const auto &a = diag.wifi_attempts[i];
            std::ostringstream line;
            line << (i + 1) << ". \"" << a.ssid << "\" -> " << a.status_label
                 << " (code " << a.link_status << ", " << (a.elapsed_ms / 1000) << "s)";
            graphics.set_pen(Colours::RED);
            graphics.text(line.str(), Point(sec_x, y), sec_w, 2);
            y += 22;
        }
    }
    else
    {
        graphics.set_pen(Colours::RED);
        graphics.text("No Wi-Fi attempts made (radio init failed or no SSIDs saved).", Point(sec_x, 176), sec_w, 2);
    }

    // 4. Server / HTTP diagnostics section
    draw_section_header(graphics, "Server / Download", sec_x, 254, sec_w);

    graphics.set_pen(Colours::BLACK);
    std::string target_host = diag.server_host.empty() ? std::string(config.server_host) : diag.server_host;
    std::string target_url = diag.request_url.empty() ? ("/" + std::to_string(config.deploy_index) + "/...") : diag.request_url;
    graphics.text("Target: https://" + target_host + target_url, Point(sec_x, 280), sec_w, 2);

    if (diag.http_attempted)
    {
        std::ostringstream http_line;
        http_line << "HTTP status: ";
        if (diag.http_status != 0)
            http_line << diag.http_status;
        else
            http_line << "none";
        http_line << "   |   Client: " << diag.httpc_result_str
                  << " (" << diag.httpc_result << ")"
                  << "   |   lwIP: " << diag.lwip_err;
        graphics.set_pen(Colours::RED);
        graphics.text(http_line.str(), Point(sec_x, 302), sec_w, 2);

        std::ostringstream rx_line;
        rx_line << "Received: " << diag.bytes_received << " bytes";
        if (diag.header_checked)
        {
            char hexbuf[48];
            snprintf(hexbuf, sizeof(hexbuf), "   |   Magic: 0x%08lX (v%d)",
                     (unsigned long)diag.header_magic, (int)diag.header_version);
            rx_line << hexbuf;
        }
        graphics.set_pen(Colours::BLACK);
        graphics.text(rx_line.str(), Point(sec_x, 324), sec_w, 2);
    }
    else
    {
        graphics.text("Not attempted (Wi-Fi did not connect).", Point(sec_x, 302), sec_w, 2);
    }

    // 5. Device & retry section
    draw_section_header(graphics, "Device & Retry", sec_x, 358, sec_w);

    graphics.set_pen(Colours::BLACK);
#if PICO_RP2350
    const char *board_name = "Pico 2 W";
#elif PICO_RP2040
    const char *board_name = "Pico W";
#else
    const char *board_name = "Unknown";
#endif
    std::ostringstream dev1;
    dev1 << "Retry in " << retry_delay_mins << " min (fail #" << failure_count << ")"
         << "   |   Board: " << board_name
         << "   |   Power: " << (diag.has_battery ? diag.battery_status : "N/A");
    graphics.text(dev1.str(), Point(sec_x, 384), sec_w, 2);

    char rtc_buf[40];
    snprintf(rtc_buf, sizeof(rtc_buf), "%04d-%02d-%02d %02d:%02d UTC",
             dt.year, dt.month, dt.day, dt.hour, dt.min);
    std::ostringstream dev2;
    dev2 << "RTC: " << rtc_buf
         << "   |   Deploy idx: " << static_cast<int>(config.deploy_index)
         << "   |   Saved Wi-Fi: " << static_cast<int>(config.wifi_count);
    graphics.text(dev2.str(), Point(sec_x, 406), sec_w, 2);

    // 6. Footer bar
    graphics.set_pen(Colours::BLACK);
    graphics.rectangle(Rect(0, graphics.height - 40, graphics.width, 40));
    graphics.set_pen(Colours::WHITE);
    graphics.text("Hold any button A-E (3s) to enter Setup Mode.", Point(16, graphics.height - 28), graphics.width - 32, 2);
}

void draw_text_with_background(InkyFrame &graphics, const std::string_view &msg, Point position, uint8_t font_size, Colours text_colour, Colours background_colour)
{
    int text_width = graphics.measure_text(msg, font_size);
    const int text_height = font_size * 9; // approximate height for font size
    const int text_x_padding = 2;
    graphics.set_pen(background_colour);
    graphics.rectangle(Rect(position.x - text_x_padding, position.y - 1, text_width + 2 * text_x_padding, text_height));
    graphics.set_pen(text_colour);
    graphics.text(msg, position, graphics.width, font_size);
}

void draw_battery_status(InkyFrame &graphics, const char *status)
{
    int text_width = graphics.measure_text(status, 1);
    draw_text_with_background(graphics, status, Point(graphics.width - text_width - 5, graphics.height - 10), 1, Colours::WHITE, Colours::BLACK);
}

int get_mins_until_wakeup(int current_hour, int current_min, int wakeup_hour, int wakeup_min)
{
    if (wakeup_hour < 0)
    {
        int mins_to_wakeup;
        if (wakeup_min < current_min)
        {
            mins_to_wakeup = (wakeup_min + 60) - current_min;
        }
        else
        {
            mins_to_wakeup = wakeup_min - current_min;
        }
        return mins_to_wakeup;
    }
    else
    {
        int total_current_mins = current_hour * 60 + current_min;
        int total_wakeup_mins = wakeup_hour * 60 + wakeup_min;

        if (total_wakeup_mins < total_current_mins)
        {
            total_wakeup_mins += 24 * 60;
        }

        return total_wakeup_mins - total_current_mins;
    }
}

void draw_next_wakeup(InkyFrame &graphics, int hour, int minute)
{
    std::ostringstream oss;
    if (hour >= 0)
    {
        oss << "Next update at " << std::setfill('0') << std::setw(2) << hour << ":"
            << std::setfill('0') << std::setw(2) << minute;
    }
    else
    {
        int mins_to_wakeup = get_mins_until_wakeup(dt.hour, dt.min, hour, minute);
        oss << "Next update in " << mins_to_wakeup << " min";
    }

    int text_width = graphics.measure_text(oss.str(), 1);
    draw_text_with_background(graphics, oss.str(), Point(graphics.width - 60 - text_width, graphics.height - 10), 1, Colours::WHITE, Colours::BLACK);
}

struct AppRunResult
{
    Err err;
    bool draw_battery;
    bool state_dirty;
};

AppRunResult run_app(const persistent::DeviceConfig &config, persistent::RuntimeState &state, DiagInfo &diag)
{
    bool state_dirty = false;

    ResultOr<int8_t> new_preferred_ssid_index = wifi_setup::wifi_connect(inky_frame, config, state.wifi_preferred_ssid_index, diag);
    if (!new_preferred_ssid_index.ok())
    {
        // Capture battery info while CYW43 is initialized (if init succeeded)
        if (diag.stage != FailStage::WIFI_INIT)
        {
            Battery battery;
            battery.init();
            diag.battery_status = battery.get_status_string();
            diag.has_battery = true;
        }
        return {new_preferred_ssid_index.err, true, state_dirty};
    }
    int8_t connected_ssid_index = new_preferred_ssid_index.unwrap();
    if (connected_ssid_index != state.wifi_preferred_ssid_index)
    {
        state.wifi_preferred_ssid_index = connected_ssid_index;
        state_dirty = true;
        printf("New preferred SSID index: %d\n", state.wifi_preferred_ssid_index);
    }

    inky_frame.set_pen(Colours::RED);
    inky_frame.clear();

    // fetching the image will write to the PSRAM display directly
    ResultOr<data_fetching::ImageHeader> const res = data_fetching::fetch_image(inky_frame, config, diag);
    if (!res.ok())
    {
        Battery battery;
        battery.init();
        diag.battery_status = battery.get_status_string();
        diag.has_battery = true;
        return {res.err, true, state_dirty};
    }
    data_fetching::ImageHeader image_header = res.unwrap();
    time_t update_ts = image_header.update_ts;
    struct tm *tm_info = gmtime(&update_ts);

    // Convert struct tm to datetime_t
    dt.year = tm_info->tm_year + 1900;
    dt.month = tm_info->tm_mon + 1;
    dt.day = tm_info->tm_mday;
    dt.dotw = tm_info->tm_wday;
    dt.hour = tm_info->tm_hour;
    dt.min = tm_info->tm_min;
    dt.sec = tm_info->tm_sec;
    printf("Image timestamp: %04d-%02d-%02d %02d:%02d:%02d UTC\n",
           dt.year, dt.month, dt.day, dt.hour, dt.min, dt.sec);
    inky_frame.rtc.set_datetime(&dt);
    next_wakeup_hour = image_header.next_wakeup_hours;
    next_wakeup_min = image_header.next_wakeup_minutes;

    if (image_header.draw_extra)
    {
        for (size_t i = 0; i < config.poi_count && i < persistent::MAX_POIS; ++i)
        {
            const auto &poi = config.pois[i];
            inky_frame.set_pen(Colours::WHITE);
            inky_frame.circle(Point(poi.x, poi.y), 3);
            inky_frame.set_pen(Colours::RED);
            inky_frame.circle(Point(poi.x, poi.y), 2);
        }
    }

    // Initialize battery monitoring (MUST BE INITIALIZED AFTER WIFI SETUP ON PICO W)
    Battery battery;
    battery.init();
    const char *status = battery.get_status_string();
    diag.battery_status = status;
    diag.has_battery = true;
    printf("Battery status: %s\n", status);
    printf("%s", battery.is_usb_powered() ? "USB powered\n" : "Battery powered\n");
    if (image_header.draw_battery)
    {
        draw_battery_status(inky_frame, status);
    }

    return {Err::OK, image_header.draw_battery, state_dirty};
}

const uint HOLD_VSYS_EN = 2;

void sleep_for_minutes(InkyFrame &frame, int minutes)
{
    printf("Sleeping for %d minute(s)...\n", minutes);

    frame.rtc.unset_alarm();
    frame.rtc.clear_alarm_flag();
    frame.rtc.unset_timer();
    frame.rtc.clear_timer_flag();

    if (minutes > 0)
    {
        uint8_t ticks = static_cast<uint8_t>(std::min(240, minutes));
        frame.rtc.set_timer(ticks, PCF85063A::TIMER_TICK_1_OVER_60HZ);
        frame.rtc.enable_timer_interrupt(true, false);
    }

    gpio_put(HOLD_VSYS_EN, false);

    uint32_t wait_ms = static_cast<uint32_t>(std::max(10'000, minutes * 60 * 1000));
    usb_wait_ms_or_button(wait_ms);
    watchdog_reboot(0, 0, 0);
    while (true) {}
}

void sleep_until(InkyFrame &frame, int second, int minute, int hour, int day)
{
    frame.rtc.unset_alarm();
    frame.rtc.clear_alarm_flag();
    frame.rtc.unset_timer();
    frame.rtc.clear_timer_flag();

    if (second != -1 || minute != -1 || hour != -1 || day != -1)
    {
        frame.rtc.set_alarm(second, minute, hour, day);
        frame.rtc.enable_alarm_interrupt(true);
    }

    int wake_in_minutes = get_mins_until_wakeup(dt.hour, dt.min, hour, minute);

    gpio_put(HOLD_VSYS_EN, false);

    uint32_t wait_ms = static_cast<uint32_t>(std::max(10'000, wake_in_minutes * 60 * 1000));
    usb_wait_ms_or_button(wait_ms);
    watchdog_reboot(0, 0, 0);
    while (true) {}
}

int main()
{
    inky_frame.init();
    inky_frame.set_font("bitmap8");
    inky_frame.rtc.unset_alarm();
    inky_frame.rtc.clear_alarm_flag();
    inky_frame.rtc.unset_timer();
    inky_frame.rtc.clear_timer_flag();

    stdio_init_all();

    bool config_requested = check_config_button_hold(inky_frame);

    dt = inky_frame.rtc.get_datetime();

    InkyFrame::WakeUpEvent event = inky_frame.get_wake_up_event();
    printf("Wakeup event: %d, config_requested: %d\n", event, config_requested ? 1 : 0);

    persistent::DeviceConfig config{};
    bool has_valid_config = persistent::read_config(config);
    persistent::RuntimeState state = persistent::read_state();

    bool forced_config_boot = (state.enter_config_on_boot != 0);
    if (forced_config_boot)
    {
        state.enter_config_on_boot = 0;
        persistent::save_state(state);
    }

    printf("Config valid: %d (wifi_count=%u, deploy=%u, host=%s, pois=%u)\n",
           has_valid_config ? 1 : 0, config.wifi_count, config.deploy_index, config.server_host, config.poi_count);
    printf("Runtime state: preferred_ssid=%d, failure_count=%u, forced_cfg=%d\n",
           state.wifi_preferred_ssid_index, state.failure_count, forced_config_boot ? 1 : 0);

    if (!has_valid_config || config_requested || forced_config_boot)
    {
        const char *reason = forced_config_boot
                                 ? "New AP password generated"
                                 : (!has_valid_config
                                        ? "First-time setup (no config saved)"
                                        : "Setup requested via button hold");
        config_portal::PortalResult portal_res = config_portal::run_config_portal(
            inky_frame, config, has_valid_config, reason);
        if (portal_res == config_portal::PortalResult::SAVED ||
            portal_res == config_portal::PortalResult::REGEN_PASSWORD ||
            portal_res == config_portal::PortalResult::CANCELLED ||
            has_valid_config)
        {
            printf("Rebooting...\n");
            sleep_ms(200);
            watchdog_reboot(0, 0, 0);
            while (true) {}
        }
        else
        {
            printf("Unconfigured and portal timed out. Sleeping for 60 min (press A-E to wake)...\n");
            sleep_for_minutes(inky_frame, 60);
        }
    }

    DiagInfo diag{};
    AppRunResult app_res = run_app(config, state, diag);

    // Tear down Wi-Fi (if initialized) before any flash write or display update
    wifi_setup::network_deinit(inky_frame);

    if (app_res.err != Err::OK)
    {
        state.failure_count++;
        persistent::save_state(state);

        int retry_delay_mins = persistent::get_retry_delay_minutes(state.failure_count);

        printf("Error [%s]: %s - %s (retry in %dm, #%u)\n",
               failStageToString(diag.stage).data(),
               diag.headline.c_str(),
               diag.detail.c_str(),
               retry_delay_mins,
               state.failure_count);

        draw_failure_screen(inky_frame, diag, config, retry_delay_mins, state.failure_count);
        inky_frame.update(true);

        printf("Finished with error. Sleeping for %d min...\n", retry_delay_mins);
        sleep_for_minutes(inky_frame, retry_delay_mins);
    }
    else
    {
        if (state.failure_count != 0)
        {
            printf("Resetting failure_count from %u to 0\n", state.failure_count);
            state.failure_count = 0;
            app_res.state_dirty = true;
        }
        if (app_res.state_dirty)
        {
            persistent::save_state(state);
        }

        if (app_res.draw_battery)
        {
            draw_next_wakeup(inky_frame, next_wakeup_hour, next_wakeup_min);
        }

        inky_frame.update(true);

        printf("Finished successfully. Sleeping until %02d:%02d UTC\n", next_wakeup_hour, next_wakeup_min);
        sleep_until(inky_frame, -1, next_wakeup_min, next_wakeup_hour, -1);
    }

    return 0;
}
