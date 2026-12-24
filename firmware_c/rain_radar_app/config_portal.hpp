#pragma once

#include "inky_frame_7.hpp"
#include "persistent_data.hpp"

namespace config_portal
{
    enum class PortalResult : uint8_t
    {
        SAVED,          // New config saved to flash -> reboot into normal mode
        REGEN_PASSWORD, // New AP password saved + enter_config_on_boot set -> reboot into setup mode
        CANCELLED,      // User cancelled -> reboot into normal mode
        TIMED_OUT,      // Inactivity timeout -> normal mode if configured, else sleep
    };

    // Launches AP mode with a captive portal web server so the user can configure
    // Wi-Fi credentials, server hostname, deployment index, and points of interest.
    // Draws setup instructions + Wi-Fi QR code on the Inky Frame display.
    PortalResult run_config_portal(
        pimoroni::InkyFrame &inky_frame,
        const persistent::DeviceConfig &current_config,
        bool has_valid_config,
        const char *reason);
}
