// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Host in-memory NVS + minimal esp/FreeRTOS shims for the rule_store host
// test. Single-threaded; the mutex calls are no-ops. The flush task is a
// coroutine on a simulated clock: it runs only inside the test's vTaskDelay, so
// a test that never delays sees rule_store_flush_now() alone, as before.
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_timer.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <cstring>
#include <map>
#include <string>
#include <ucontext.h>
#include <vector>

// ── The clock and the one task ──────────────────────────────────────────────
static int64_t    g_time_us = 0;
static ucontext_t s_test_ctx, s_task_ctx;
static TaskFunction_t s_task_fn = nullptr;
static bool       s_in_task = false, s_waits_notify = false, s_notified = false;
static int64_t    s_wake_us = 0;
static char       s_task_stack[256 * 1024];

static int64_t now_ms() { return g_time_us / 1000; }
static void task_sleep(uint32_t ms) {   // in the task: back to the test until the time is up (or a notify)
    s_wake_us = g_time_us + ms * 1000LL;
    s_in_task = false;
    swapcontext(&s_task_ctx, &s_test_ctx);
    s_in_task = true;
}
BaseType_t xTaskCreate(TaskFunction_t fn, const char*, uint32_t, void*, UBaseType_t, TaskHandle_t* out) {
    s_task_fn = fn;
    getcontext(&s_task_ctx);
    s_task_ctx.uc_stack.ss_sp   = s_task_stack;
    s_task_ctx.uc_stack.ss_size = sizeof(s_task_stack);
    s_task_ctx.uc_link = nullptr;
    makecontext(&s_task_ctx, reinterpret_cast<void (*)()>(+[] { s_in_task = true; s_task_fn(nullptr); }), 0);
    if (out) *out = &s_task_ctx;
    return pdPASS;
}
void vTaskDelay(TickType_t ms) {
    if (s_in_task) { task_sleep(ms); return; }
    for (const int64_t end = now_ms() + ms; now_ms() < end;) {
        g_time_us += 1000;
        if (s_task_fn && (g_time_us >= s_wake_us || (s_waits_notify && s_notified)))
            swapcontext(&s_test_ctx, &s_task_ctx);
    }
}
void xTaskNotifyGive(TaskHandle_t) { s_notified = true; }
uint32_t ulTaskNotifyTake(BaseType_t, TickType_t ms) {
    s_waits_notify = true;
    if (!s_notified) task_sleep(ms);
    s_waits_notify = false;
    const bool n = s_notified;
    s_notified = false;
    return n;
}

// ── Flash that refuses, or is slow ──────────────────────────────────────────
static bool     s_refuse = false;     // full: no write and no erase of a stored key goes through
static uint32_t s_op_ms  = 0;         // how long one takes on the task
static int      s_ops    = 0;
static bool     s_in_op  = false;
extern "C" void nvs_stub_refuse(bool r)     { s_refuse = r; }
extern "C" void nvs_stub_op_ms(uint32_t ms) { s_op_ms = ms; }
extern "C" int  nvs_stub_ops(void)          { return s_ops; }
extern "C" bool nvs_stub_in_op(void)        { return s_in_op; }
static bool flash_op() {              // false: refused. Decided at the start, answered at the end.
    s_ops++;
    const bool ok = !s_refuse;
    if (s_in_task && s_op_ms) { s_in_op = true; task_sleep(s_op_ms); s_in_op = false; }
    return ok;
}

// ── In-memory store (one namespace; the test uses only rule_store's) ────────
static std::map<std::string, std::vector<uint8_t>> g_blobs;
static std::map<std::string, uint16_t>             g_u16;

esp_err_t nvs_open(const char*, nvs_open_mode_t, nvs_handle_t* out) { *out = 1; return ESP_OK; }
esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
void      nvs_close(nvs_handle_t) {}

esp_err_t nvs_set_blob(nvs_handle_t, const char* key, const void* val, size_t len) {
    if (!flash_op()) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    const uint8_t* p = static_cast<const uint8_t*>(val);
    g_blobs[key] = std::vector<uint8_t>(p, p + len);
    return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t, const char* key, void* out, size_t* len) {
    auto it = g_blobs.find(key);
    if (it == g_blobs.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (!out) { *len = it->second.size(); return ESP_OK; }      // size query
    if (*len < it->second.size()) return ESP_ERR_NVS_INVALID_LENGTH;
    memcpy(out, it->second.data(), it->second.size());
    *len = it->second.size();
    return ESP_OK;
}
esp_err_t nvs_set_u16(nvs_handle_t, const char* key, uint16_t v) { g_u16[key] = v; return ESP_OK; }
esp_err_t nvs_get_u16(nvs_handle_t, const char* key, uint16_t* out) {
    auto it = g_u16.find(key);
    if (it == g_u16.end()) return ESP_ERR_NVS_NOT_FOUND;
    *out = it->second; return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t, const char* key) {
    auto it = g_blobs.find(key);
    if (it == g_blobs.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (!flash_op()) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    g_blobs.erase(it); return ESP_OK;
}
esp_err_t nvs_erase_all(nvs_handle_t) { g_blobs.clear(); g_u16.clear(); return ESP_OK; }
esp_err_t nvs_flash_init(void)  { return ESP_OK; }
esp_err_t nvs_flash_erase(void) { g_blobs.clear(); g_u16.clear(); return ESP_OK; }

// ── Iterator: snapshot of blob keys at find() time ─────────────────────────
struct StubIter { std::vector<std::string> keys; size_t pos; };
esp_err_t nvs_entry_find(const char*, const char*, nvs_type_t, nvs_iterator_t* out) {
    auto* it = new StubIter();
    for (auto& kv : g_blobs) it->keys.push_back(kv.first);
    it->pos = 0;
    if (it->keys.empty()) { delete it; *out = nullptr; return ESP_ERR_NVS_NOT_FOUND; }
    *out = it; return ESP_OK;
}
esp_err_t nvs_entry_next(nvs_iterator_t* iter) {
    auto* it = static_cast<StubIter*>(*iter);
    if (!it) return ESP_ERR_NVS_NOT_FOUND;
    it->pos++;
    return (it->pos >= it->keys.size()) ? ESP_ERR_NVS_NOT_FOUND : ESP_OK;
}
esp_err_t nvs_entry_info(nvs_iterator_t iter, nvs_entry_info_t* info) {
    auto* it = static_cast<StubIter*>(iter);
    if (!it || it->pos >= it->keys.size()) return ESP_FAIL;
    memset(info, 0, sizeof(*info));
    strncpy(info->key, it->keys[it->pos].c_str(), sizeof(info->key) - 1);
    info->type = NVS_TYPE_BLOB;
    return ESP_OK;
}
void nvs_release_iterator(nvs_iterator_t iter) { delete static_cast<StubIter*>(iter); }

// ── esp_timer / crc32 / mutex ──────────────────────────────────────────────
int64_t esp_timer_get_time(void) { return g_time_us; }

uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t* buf, uint32_t len) {
    crc = ~crc;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    return ~crc;
}

static int s_mutex_obj = 0;
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &s_mutex_obj; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t, TickType_t) { return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t) { return pdTRUE; }

// ── Test helpers ───────────────────────────────────────────────────────────
extern "C" void nvs_stub_reset(void) { g_blobs.clear(); g_u16.clear(); }
extern "C" int  nvs_stub_rule_count(void) {
    int n = 0;
    for (auto& kv : g_blobs) if (kv.first.size() >= 2 && kv.first[0] == 'r' && kv.first[1] == '_') n++;
    return n;
}
extern "C" void nvs_stub_set_schema(uint16_t v) { g_u16["schema_ver"] = v; }
// Corrupt the first stored rule blob (flip a payload byte → CRC mismatch).
extern "C" bool nvs_stub_corrupt_first_rule(void) {
    for (auto& kv : g_blobs)
        if (kv.first.size() >= 2 && kv.first[0] == 'r' && kv.first[1] == '_' && !kv.second.empty()) {
            kv.second[0] ^= 0xFF;
            return true;
        }
    return false;
}
