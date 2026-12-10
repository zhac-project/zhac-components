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
// the old region. Runs at the first mount of every boot until it has gone
// through the whole old file system (or found none there): an NVS flag marks
// that, and a run after a cut-off one copies only what is still missing.

#include "sdkconfig.h"

#if CONFIG_LUA_ENGINE_ENABLED

#include <cstdio>
#include <cstring>
#include <memory>
#include <sys/stat.h>
#include <new>

#include "esp_log.h"
#include "esp_task_wdt.h"
#include "nvs.h"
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
static const char* kNvsNs  = "lua_mig";             // NVS flag: the copy went through
static const char* kNvsKey = "done";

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

bool flag_set() {
    nvs_handle_t h;
    if (nvs_open(kNvsNs, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t v = 0;
    const bool set = nvs_get_u8(h, kNvsKey, &v) == ESP_OK && v == 1;
    nvs_close(h);
    return set;
}

void flag_write() {
    nvs_handle_t h;
    if (nvs_open(kNvsNs, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, kNvsKey, 1) != ESP_OK || nvs_commit(h) != ESP_OK)
        ESP_LOGE(TAG, "could not note the script copy as done: it runs again next boot");
    nvs_close(h);
}

const esp_partition_t* old_region_host() {   // ota_1 when it holds the old region, else nullptr
    const esp_partition_t* now = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                          ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "scripts");
    const esp_partition_t* ota1 = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                                           ESP_PARTITION_SUBTYPE_APP_OTA_1, nullptr);
    // The old table itself, a table where the old region is not inside ota_1, or an app running from ota_1
    // (then the region may hold its code): nothing to copy from.
    if (!now || now->address == kOldAddr || !ota1 || ota1->address > kOldAddr ||
        ota1->address + ota1->size < kOldAddr + kOldSize || esp_ota_get_running_partition() == ota1)
        return nullptr;
    return ota1;
}

enum class Mount { Ok, NoFs, NoMem };

// The old file system, mounted read-only.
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

    Mount mount(const esp_partition_t& ota1) {
        part = ota1;
        part.address = kOldAddr;
        part.size = kOldSize;
        part.type = ESP_PARTITION_TYPE_DATA;
        part.subtype = ESP_PARTITION_SUBTYPE_DATA_SPIFFS;
        part.readonly = true;              // esp_partition_write/erase refuse it
        part.encrypted = false;            // a data SPIFFS is never encrypted, whatever ota_1 is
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
        if (!efs.lock || !work || !fds || (efs.cache_sz && !cache)) return Mount::NoMem;
        efs.fs = &fs;
        fs.user_data = &efs;
        mounted = SPIFFS_mount(&fs, &efs.cfg, work.get(), fds.get(), efs.fds_sz, cache.get(), efs.cache_sz,
                               nullptr) == SPIFFS_OK;
        return mounted ? Mount::Ok : Mount::NoFs;
    }
};

}  // namespace

bool lua_script_migrate_pending() {
    return old_region_host() && !flag_set();
}

int lua_script_migrate_old(const char* dst_dir) {
    const esp_partition_t* ota1 = old_region_host();
    if (!ota1 || flag_set()) return -1;

    std::unique_ptr<OldFs> old(new (std::nothrow) OldFs);
    std::unique_ptr<char[]> buf(new (std::nothrow) char[LUA_SCRIPT_SRC_MAX]);
    if (!old || !buf) return -1;                       // no memory now: next boot
    switch (old->mount(*ota1)) {
    case Mount::NoMem: return -1;
    case Mount::NoFs:
        ESP_LOGI(TAG, "no scripts of the earlier flash layout to copy");
        flag_write();
        return 0;
    case Mount::Ok: break;
    }

    spiffs_DIR d;
    if (!SPIFFS_opendir(&old->fs, "/", &d)) return -1;
    int found = 0, copied = 0, failed = 0;
    struct spiffs_dirent e;
    while (SPIFFS_readdir(&d, &e)) {
        const char* name = reinterpret_cast<const char*>(e.name);
        if (*name == '/') name++;                       // esp_spiffs keeps the path after the mount point
        const size_t len = std::strlen(name);
        if (e.type != SPIFFS_TYPE_FILE || !lua_name(name, len) || e.size > LUA_SCRIPT_SRC_MAX) continue;
        found++;
        char path[96];
        std::snprintf(path, sizeof(path), "%s/%s", dst_dir, name);
        struct stat st;
        if (stat(path, &st) == 0) continue;            // copied by an earlier, cut-off run (or saved since)
        s32_t n = 0;
        if (e.size > 0) {
            const spiffs_file f = SPIFFS_open_by_dirent(&old->fs, &e, SPIFFS_RDONLY, 0);
            if (f < 0) { failed++; continue; }
            n = SPIFFS_read(&old->fs, f, buf.get(), e.size);
            SPIFFS_close(&old->fs, f);
        }
        if (n != static_cast<s32_t>(e.size)) { failed++; continue; }
        FILE* out = std::fopen(path, "wb");
        if (!out) { failed++; continue; }
        const bool ok = std::fwrite(buf.get(), 1, e.size, out) == e.size;
        if (std::fclose(out) != 0 || !ok) {
            std::remove(path);
            failed++;
            continue;
        }
        copied++;
    }
    SPIFFS_closedir(&d);
    ESP_LOGW(TAG, "scripts of the earlier flash layout: %d found, %d copied now, %d failed%s", found, copied,
             failed, failed ? " (tried again next boot)" : "");
    if (!failed) flag_write();
    return copied;
}

LuaWdtPause::LuaWdtPause() : resume_(esp_task_wdt_status(nullptr) == ESP_OK) {
    if (resume_) esp_task_wdt_delete(nullptr);
}

LuaWdtPause::~LuaWdtPause() {
    if (resume_) esp_task_wdt_add(nullptr);
}

#endif  // CONFIG_LUA_ENGINE_ENABLED
