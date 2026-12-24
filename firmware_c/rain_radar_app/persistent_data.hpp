#pragma once

#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <cstdint>
#include "pico/stdlib.h"
#include "pico/flash.h"
#include "hardware/flash.h"
#include "hardware/sync.h"

// Place persistent sectors at the very end of flash so flashing new UF2 firmware
// images (which start at offset 0) will never overwrite stored configuration or state.
// Works automatically on both Pico W (2MB flash) and Pico 2 W (4MB flash).
#ifndef PICO_FLASH_SIZE_BYTES
#error "PICO_FLASH_SIZE_BYTES must be defined by board header"
#endif

static constexpr uint32_t FLASH_CONFIG_OFFSET = PICO_FLASH_SIZE_BYTES - (2 * FLASH_SECTOR_SIZE);
static constexpr uint32_t FLASH_STATE_OFFSET  = PICO_FLASH_SIZE_BYTES - (1 * FLASH_SECTOR_SIZE);

namespace persistent
{
    constexpr uint32_t CONFIG_MAGIC = 0x52414346;   // 'RACF'
    constexpr uint16_t CONFIG_VERSION = 2;

    constexpr uint32_t STATE_MAGIC = 0x52415354;    // 'RAST'
    constexpr uint16_t STATE_VERSION = 2;

    constexpr size_t MAX_WIFI_NETWORKS = 3;
    constexpr size_t MAX_SSID_LEN = 32;
    constexpr size_t MAX_PASS_LEN = 64;
    constexpr size_t MAX_HOST_LEN = 128;
    constexpr size_t MAX_AP_PASS_LEN = 15;
    constexpr size_t MAX_POIS = 8;

    constexpr const char *DEFAULT_SERVER_HOST = "inkyframe.halfrigaard.com";

    struct WifiCredential
    {
        char ssid[MAX_SSID_LEN + 1];
        char password[MAX_PASS_LEN + 1];
    };

    struct PoiPoint
    {
        int16_t x;
        int16_t y;
    };

    struct DeviceConfig
    {
        uint32_t magic;
        uint16_t version;
        uint8_t wifi_count;
        uint8_t deploy_index;
        char server_host[MAX_HOST_LEN + 1];
        char ap_password[MAX_AP_PASS_LEN + 1];
        WifiCredential wifi[MAX_WIFI_NETWORKS];
        uint8_t poi_count;
        uint8_t _pad[3];
        PoiPoint pois[MAX_POIS];
        uint32_t crc32;
    };

    struct RuntimeState
    {
        uint32_t magic;
        uint16_t version;
        int8_t wifi_preferred_ssid_index;
        uint8_t enter_config_on_boot;
        uint16_t failure_count;
        uint8_t reserved[6];
        uint32_t crc32;
    };

    static_assert(sizeof(DeviceConfig) <= FLASH_SECTOR_SIZE, "DeviceConfig exceeds 1 flash sector");
    static_assert(sizeof(RuntimeState) <= FLASH_SECTOR_SIZE, "RuntimeState exceeds 1 flash sector");

    inline uint32_t compute_crc32(const uint8_t *data, size_t len)
    {
        uint32_t crc = 0xFFFFFFFFu;
        for (size_t i = 0; i < len; ++i)
        {
            crc ^= data[i];
            for (int bit = 0; bit < 8; ++bit)
            {
                if (crc & 1u)
                {
                    crc = (crc >> 1) ^ 0xEDB88320u;
                }
                else
                {
                    crc >>= 1;
                }
            }
        }
        return ~crc;
    }

    inline DeviceConfig default_config()
    {
        DeviceConfig cfg{};
        cfg.magic = CONFIG_MAGIC;
        cfg.version = CONFIG_VERSION;
        cfg.wifi_count = 0;
        cfg.deploy_index = 0;
        strncpy(cfg.server_host, DEFAULT_SERVER_HOST, MAX_HOST_LEN);
        cfg.server_host[MAX_HOST_LEN] = '\0';
        cfg.ap_password[0] = '\0';
        cfg.poi_count = 0;
        return cfg;
    }

    inline RuntimeState default_state()
    {
        RuntimeState st{};
        st.magic = STATE_MAGIC;
        st.version = STATE_VERSION;
        st.wifi_preferred_ssid_index = 0;
        st.enter_config_on_boot = 0;
        st.failure_count = 0;
        return st;
    }

    // Checks structural integrity (magic, version, CRC32, bounds)
    inline bool is_config_intact(const DeviceConfig &cfg)
    {
        if (cfg.magic != CONFIG_MAGIC || cfg.version != CONFIG_VERSION)
        {
            return false;
        }
        uint32_t expected_crc = compute_crc32(
            reinterpret_cast<const uint8_t *>(&cfg),
            offsetof(DeviceConfig, crc32));
        if (cfg.crc32 != expected_crc)
        {
            return false;
        }
        if (cfg.wifi_count > MAX_WIFI_NETWORKS || cfg.poi_count > MAX_POIS)
        {
            return false;
        }
        return true;
    }

    // Checks whether the config is complete enough for normal operation
    inline bool is_config_valid(const DeviceConfig &cfg)
    {
        if (!is_config_intact(cfg))
        {
            return false;
        }
        if (cfg.wifi_count == 0 || cfg.wifi[0].ssid[0] == '\0')
        {
            return false;
        }
        if (cfg.server_host[0] == '\0')
        {
            return false;
        }
        return true;
    }

    inline bool is_state_valid(const RuntimeState &st)
    {
        if (st.magic != STATE_MAGIC || st.version != STATE_VERSION)
        {
            return false;
        }
        uint32_t expected_crc = compute_crc32(
            reinterpret_cast<const uint8_t *>(&st),
            offsetof(RuntimeState, crc32));
        return st.crc32 == expected_crc;
    }

    inline int get_retry_delay_minutes(uint16_t failure_count)
    {
        if (failure_count <= 3)
        {
            return 1;
        }
        int shift = failure_count - 3;
        if (shift > 7)
        {
            return 240;
        }
        int delay = 1 << shift;
        return std::min(240, delay);
    }

    namespace detail
    {
        struct FlashWriteOp
        {
            uint32_t offset;
            const uint8_t *buffer;
            size_t len;
        };

        inline void flash_write_callback(void *param)
        {
            auto *op = static_cast<FlashWriteOp *>(param);
            flash_range_erase(op->offset, FLASH_SECTOR_SIZE);
            flash_range_program(op->offset, op->buffer, op->len);
        }

        template <typename T>
        inline bool write_sector(uint32_t flash_offset, const T &data)
        {
            constexpr size_t prog_len = ((sizeof(T) + FLASH_PAGE_SIZE - 1) / FLASH_PAGE_SIZE) * FLASH_PAGE_SIZE;
            alignas(4) uint8_t buffer[prog_len];
            memset(buffer, 0xFF, sizeof(buffer));
            memcpy(buffer, &data, sizeof(T));

            FlashWriteOp op{flash_offset, buffer, prog_len};
            int rc = flash_safe_execute(flash_write_callback, &op, UINT32_MAX);
            if (rc != PICO_OK)
            {
                uint32_t interrupts = save_and_disable_interrupts();
                flash_write_callback(&op);
                restore_interrupts(interrupts);
            }
            return true;
        }
    } // namespace detail

    inline bool save_config(DeviceConfig cfg)
    {
        cfg.magic = CONFIG_MAGIC;
        cfg.version = CONFIG_VERSION;
        cfg.server_host[MAX_HOST_LEN] = '\0';
        cfg.ap_password[MAX_AP_PASS_LEN] = '\0';
        for (size_t i = 0; i < MAX_WIFI_NETWORKS; ++i)
        {
            cfg.wifi[i].ssid[MAX_SSID_LEN] = '\0';
            cfg.wifi[i].password[MAX_PASS_LEN] = '\0';
        }
        if (cfg.wifi_count > MAX_WIFI_NETWORKS)
        {
            cfg.wifi_count = MAX_WIFI_NETWORKS;
        }
        if (cfg.poi_count > MAX_POIS)
        {
            cfg.poi_count = MAX_POIS;
        }
        cfg.crc32 = compute_crc32(
            reinterpret_cast<const uint8_t *>(&cfg),
            offsetof(DeviceConfig, crc32));

        printf("Saving DeviceConfig to flash offset 0x%06lX (wifi_count=%u, deploy=%u, host=%s, pois=%u)...\n",
               (unsigned long)FLASH_CONFIG_OFFSET, cfg.wifi_count, cfg.deploy_index, cfg.server_host, cfg.poi_count);
        bool ok = detail::write_sector(FLASH_CONFIG_OFFSET, cfg);
        printf("DeviceConfig flash save done.\n");
        return ok;
    }

    // Loads DeviceConfig from flash (preserving ap_password even if Wi-Fi is not yet configured).
    // Returns true only if the config is valid and complete for normal operation.
    inline bool read_config(DeviceConfig &out_cfg)
    {
        const auto *flash_cfg = reinterpret_cast<const DeviceConfig *>(XIP_BASE + FLASH_CONFIG_OFFSET);
        DeviceConfig candidate{};
        memcpy(&candidate, flash_cfg, sizeof(DeviceConfig));
        if (is_config_intact(candidate))
        {
            out_cfg = candidate;
            if (out_cfg.server_host[0] == '\0')
            {
                strncpy(out_cfg.server_host, DEFAULT_SERVER_HOST, MAX_HOST_LEN);
                out_cfg.server_host[MAX_HOST_LEN] = '\0';
            }
            return is_config_valid(out_cfg);
        }
        printf("No intact DeviceConfig in flash at 0x%06lX (magic=0x%08lX, ver=%u), using defaults.\n",
               (unsigned long)FLASH_CONFIG_OFFSET, (unsigned long)candidate.magic, (unsigned)candidate.version);
        out_cfg = default_config();
        return false;
    }

    inline bool save_state(RuntimeState st)
    {
        st.magic = STATE_MAGIC;
        st.version = STATE_VERSION;
        st.crc32 = compute_crc32(
            reinterpret_cast<const uint8_t *>(&st),
            offsetof(RuntimeState, crc32));

        printf("Saving RuntimeState to flash offset 0x%06lX (failures=%u, ssid_idx=%d, enter_cfg=%u)...\n",
               (unsigned long)FLASH_STATE_OFFSET, st.failure_count, st.wifi_preferred_ssid_index, st.enter_config_on_boot);
        bool ok = detail::write_sector(FLASH_STATE_OFFSET, st);
        printf("RuntimeState flash save done.\n");
        return ok;
    }

    inline RuntimeState read_state()
    {
        const auto *flash_st = reinterpret_cast<const RuntimeState *>(XIP_BASE + FLASH_STATE_OFFSET);
        RuntimeState candidate{};
        memcpy(&candidate, flash_st, sizeof(RuntimeState));
        if (is_state_valid(candidate))
        {
            return candidate;
        }
        printf("RuntimeState uninitialized at 0x%06lX (magic=0x%08lX, ver=%u), using defaults.\n",
               (unsigned long)FLASH_STATE_OFFSET, (unsigned long)candidate.magic, (unsigned)candidate.version);
        return default_state();
    }

} // namespace persistent
