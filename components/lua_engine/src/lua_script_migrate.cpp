// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// lua_script_migrate.cpp — the one-time copy of Lua scripts from the 6 MB-slot
// layout (scripts SPIFFS at 0xC20000, 2 MB) into the 7 MB one (0xF50000).
//
// A hub moves to the new table by the browser flasher, which writes the app
// into ota_0 and leaves the rest of the flash as it was: the old scripts are
// still there, now inside ota_1 (0x720000-0xE20000), until the first network
// update rewrites that slot. IDF will not register a partition overlapping
// ota_1, and esp_spiffs mounts by label only, so the old file system is read
// through the SPIFFS core on a read-only copy of ota_1's descriptor moved to
// the old region. Runs right after the new partition was found erased and
// formatted, i.e. on the first boot of the new table; nothing marks it done.

#include "sdkconfig.h"

#if CONFIG_LUA_ENGINE_ENABLED

#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "spi_flash_mmap.h"     // SPI_FLASH_SEC_SIZE
#include "spiffs.h"            // the SPIFFS core (IDF spiffs/spiffs/src, private)
#include "spiffs_nucleus.h"    // sizeof(spiffs_fd), spiffs_cache
#include "spiffs_api.h"        // esp_spiffs_t and the HAL callbacks esp_spiffs uses

#include "lua_engine_scripts.h"
#include "lua_script_migrate.h"

static const char* TAG = "lua_script";

static constexpr uint32_t kOldAddr = 0xC20000;   // scripts in partitions.csv before 2026-12
static constexpr uint32_t kOldSize = 0x200000;
static constexpr uint32_t kFds     = 2;

namespace {

bool lua_name(const char* n, size_t len) {
    if (len < 5 || len - 4 > LUA_SCRIPT_NAME_MAX || std::strcmp(n + len - 4, ".lua") != 0) return false;
    for (size_t i = 0; i < len - 4; i++) {
        const char c = n[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return true;
}

// The old file system, mounted read-only; nullptr when the region holds none.
struct OldFs {
    esp_partition_t part{};
    esp_spiffs_t efs{};
    std::unique_ptr<uint8_t[]> work, fds, cache;
    spiffs fs{};
    bool mounted = false;

    ~OldFs() {
        if (mounted) SPIFFS_unmount(&fs);
        if (efs.lock) vSemaphoreDelete(efs.lock);
    }

    bool mount(const esp_partition_t& ota1) {
        part = ota1;
        part.address = kOldAddr;
        part.size = kOldSize;
        part.type = ESP_PARTITION_TYPE_DATA;
        part.subtype = ESP_PARTITION_SUBTYPE_DATA_SPIFFS;
        part.readonly = true;              // esp_partition_write/erase refuse it
        efs.partition = &part;
        efs.lock = xSemaphoreCreateMutex();
        efs.cfg.hal_read_f = spiffs_api_read;
        efs.cfg.hal_write_f = spiffs_api_write;
        efs.cfg.hal_erase_f = spiffs_api_erase;
        efs.cfg.log_block_size = SPI_FLASH_SEC_SIZE;   // as esp_spiffs: the flash sector
        efs.cfg.log_page_size = CONFIG_SPIFFS_PAGE_SIZE;
        efs.cfg.phys_addr = 0;
        efs.cfg.phys_erase_block = SPI_FLASH_SEC_SIZE;
        efs.cfg.phys_size = kOldSize;
        efs.fds_sz = kFds * sizeof(spiffs_fd);
#if SPIFFS_CACHE
        efs.cache_sz = sizeof(spiffs_cache) + kFds * (sizeof(spiffs_cache_page) + CONFIG_SPIFFS_PAGE_SIZE);
#endif
        work.reset(new (std::nothrow) uint8_t[2 * CONFIG_SPIFFS_PAGE_SIZE]());
        fds.reset(new (std::nothrow) uint8_t[efs.fds_sz]());
        if (efs.cache_sz) cache.reset(new (std::nothrow) uint8_t[efs.cache_sz]());
        if (!efs.lock || !work || !fds || (efs.cache_sz && !cache)) return false;
        efs.fs = &fs;
        fs.user_data = &efs;
        mounted = SPIFFS_mount(&fs, &efs.cfg, work.get(), fds.get(), efs.fds_sz, cache.get(), efs.cache_sz,
                               nullptr) == SPIFFS_OK;
        return mounted;
    }
};

}  // namespace

int lua_script_migrate_old(const char* dst_dir) {
    const esp_partition_t* now = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                          ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "scripts");
    const esp_partition_t* ota1 = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                                           ESP_PARTITION_SUBTYPE_APP_OTA_1, nullptr);
    const esp_partition_t* running = esp_ota_get_running_partition();
    // The old table itself, a table where the old region is not inside ota_1, or an app running from ota_1
    // (then the region may hold its code): nothing to copy from.
    if (!now || now->address == kOldAddr || !ota1 || ota1->address > kOldAddr ||
        ota1->address + ota1->size < kOldAddr + kOldSize || running == ota1)
        return -1;

    std::unique_ptr<OldFs> old(new (std::nothrow) OldFs);
    if (!old) return -1;
    if (!old->mount(*ota1)) {
        ESP_LOGI(TAG, "no scripts of the earlier flash layout to copy");
        return -1;
    }
    std::unique_ptr<char[]> buf(new (std::nothrow) char[LUA_SCRIPT_SRC_MAX]);
    if (!buf) return -1;

    spiffs_DIR d;
    if (!SPIFFS_opendir(&old->fs, "/", &d)) return -1;
    int copied = 0;
    struct spiffs_dirent e;
    while (copied < LUA_SCRIPT_MAX && SPIFFS_readdir(&d, &e)) {
        const char* name = reinterpret_cast<const char*>(e.name);
        if (*name == '/') name++;                       // esp_spiffs keeps the path after the mount point
        const size_t len = std::strlen(name);
        if (e.type != SPIFFS_TYPE_FILE || !lua_name(name, len) || e.size > LUA_SCRIPT_SRC_MAX) continue;
        const spiffs_file f = SPIFFS_open_by_dirent(&old->fs, &e, SPIFFS_RDONLY, 0);
        if (f < 0) continue;
        const s32_t n = SPIFFS_read(&old->fs, f, buf.get(), e.size);
        SPIFFS_close(&old->fs, f);
        if (n != static_cast<s32_t>(e.size)) continue;
        char path[96];
        std::snprintf(path, sizeof(path), "%s/%s", dst_dir, name);
        FILE* out = std::fopen(path, "wb");
        if (!out) continue;
        const bool ok = std::fwrite(buf.get(), 1, e.size, out) == e.size;
        if (std::fclose(out) != 0 || !ok) {
            std::remove(path);
            continue;
        }
        copied++;
    }
    SPIFFS_closedir(&d);
    ESP_LOGW(TAG, "copied %d script(s) from the earlier flash layout", copied);
    return copied;
}

#endif  // CONFIG_LUA_ENGINE_ENABLED
