#pragma once

#include "rain_radar_common.hpp"
#include "persistent_data.hpp"
#include <string>
#include "inky_frame_7.hpp"
#include "pico/types.h"

namespace data_fetching
{
    const uint32_t MAGIC_NUMBER = 0x52525A42; // "BZRR"
    const uint32_t HEADER_SIZE = 32;
    struct ImageHeader
    {
        int64_t update_ts;
        uint32_t magic_number;
        int8_t next_wakeup_hours;
        int8_t next_wakeup_minutes;
        bool draw_extra;
        bool draw_battery;
    };

    ResultOr<ImageHeader> fetch_image(
        pimoroni::InkyFrame &inky_frame,
        const persistent::DeviceConfig &config,
        DiagInfo &diag);

}
