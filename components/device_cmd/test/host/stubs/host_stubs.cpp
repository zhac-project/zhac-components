// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// Fakes for the three things device_cmd touches: the device pool, the
// adapter's send functions, the shadow's optimistic update. Each records
// its last call so the test can pin the contract.
#include <cstdio>
#include <cstring>
#include "device_backend.h"
#include "event_bus.h"
#include "device_shadow.h"
#include "esp_timer.h"
#include "zap_common.h"
#include "zap_store.h"
#include "zhc_adapter.h"
#include "zigbee_diagnostics.h"
#include "zigbee_mgr.h"
#include "zigbee_pool.h"
#include "test_stubs.h"

static ZapDevice s_dev{};
static bool s_have_dev = false;
StubSend  g_send{};
StubShadow g_shadow{};
StubStore g_store{};
bool g_send_result = true;
bool g_radio_result = true;
bool g_have_backend = false;
bool g_colour_light = true;
const char* g_state_hex = "#45ff74";
const char* g_state_mode = "xy";
int g_state_calls = 0;
int32_t g_ct_sent = -1;
double g_ct_asked = 0;
int32_t g_ct_text_sent = -1;
char g_ct_text_asked[32] = {};
bool g_state_key = false;
char g_state_key_asked[32] = {};
int64_t g_fake_time_us = 0;
int32_t g_shadow_brightness = -1;
int32_t g_shadow_state = -1;
uint16_t g_option_ds = 0xFFFF;

void stub_pool_set(uint64_t ieee, uint16_t nwk, uint8_t ep0, const char* model, const char* manu) {
    std::memset(&s_dev, 0, sizeof(s_dev));
    s_dev.ieee_addr = ieee; s_dev.nwk_addr = nwk;
    s_dev.endpoints[0] = ep0; s_dev.endpoint_count = ep0 ? 1 : 0;
    std::snprintf(s_dev.model_id, sizeof(s_dev.model_id), "%s", model);
    std::snprintf(s_dev.manufacturer_name, sizeof(s_dev.manufacturer_name), "%s", manu);
    s_have_dev = true;
}
void stub_pool_clear() { s_have_dev = false; }
void stub_pool_set_protocol(uint8_t proto) { s_dev.protocol = static_cast<NcpProtocol>(proto); }
bool g_kept = false;
bool g_keep_result = true;   // device_shadow_keep: false = the shadow table is full
int g_status[4] = {-1, -1, -1, -1};
int32_t g_level[4] = {-1, -1, -1, -1};
int g_text_puts = 0;   // device_shadow_text_put calls since stub_reset
bool device_shadow_text_put(uint64_t, const char*, const char* text, size_t len, char* slot, bool) {
    g_text_puts++;
    if (len >= ZHAC_TEXT_MAX) return false;
    if (len < ATTR_STR_MAX) { std::memcpy(slot, text, len); slot[len] = '\0'; }
    else std::snprintf(slot, ATTR_STR_MAX, "%c%08x", kZclLongMark, 0xabcdef01u);
    return true;
}
bool device_shadow_keep(uint64_t ieee, const ZclAttribute* a) {
    g_shadow.kept++; g_shadow.ieee = ieee; g_shadow.kept_vt = a->val_type; g_shadow.kept_hop = a->hop;
    std::snprintf(g_shadow.kept_key, sizeof(g_shadow.kept_key), "%s", a->key);
    if (a->val_type == VAL_STR) std::snprintf(g_shadow.kept_str, sizeof(g_shadow.kept_str), "%s", a->str_val);
    else g_shadow.kept_val = a->int_val;
    return g_keep_result;
}
void stub_reset() {
    g_kept = false;
    g_text_puts = 0;
    g_keep_result = true;
    for (int& st : g_status) st = -1;
    for (int32_t& l : g_level) l = -1;
    g_send = StubSend{}; g_shadow = StubShadow{}; g_store = StubStore{};
    g_send_result = true; g_radio_result = true; g_have_backend = false;
    g_colour_light = true; g_state_hex = "#45ff74"; g_state_mode = "xy"; g_state_calls = 0;
    g_ct_sent = -1; g_ct_asked = 0; g_ct_text_sent = -1; g_ct_text_asked[0] = '\0';
    g_state_key = false; g_state_key_asked[0] = '\0';
    g_shadow_brightness = -1; g_shadow_state = -1; g_option_ds = 0xFFFF;
}
bool stub_pool_removed_flag() { return s_have_dev && zap_dev_is_removed(&s_dev); }
bool stub_pool_has_device()   { return s_have_dev; }

void zigbee_pool_lock()   { g_send.lock_depth++; }
void zigbee_pool_unlock() { g_send.lock_depth--; }
ZapDevice* pool_find_by_ieee(uint64_t ieee) { return (s_have_dev && s_dev.ieee_addr == ieee) ? &s_dev : nullptr; }

// The adapter's message: every key recorded in order (g_send keeps the last one, as the one-key tests read it);
// each key's outcome from g_send_result / g_kept, or g_status[i] when a test sets it (>= 0).
extern "C" void zhac_adapter_send_message(uint64_t ieee, const char* m, const char* manu, uint16_t nwk, uint8_t ep,
                                          const zhac_set_item_t* items, size_t n, uint16_t td,
                                          zhac_set_outcome_t* out) {
    g_send.messages++;
    g_send.msg_n = static_cast<int>(n);
    for (size_t i = 0; i < n; ++i) {
        const zhac_set_item_t& it = items[i];
        static const char* const kKind[] = {"bool", "uint", "number", "float", "string"};
        g_send.calls++;
        g_send.transition_ds = td;
        g_send.locked_during_send = g_send.lock_depth != 0;   // must be false: the lock is released first
        std::snprintf(g_send.kind, sizeof(g_send.kind), "%s", it.kind < 5 ? kKind[it.kind] : "?");
        g_send.ieee = ieee; g_send.nwk = nwk; g_send.ep = ep;
        std::snprintf(g_send.model, sizeof(g_send.model), "%s", m);
        std::snprintf(g_send.manu, sizeof(g_send.manu), "%s", manu);
        std::snprintf(g_send.key, sizeof(g_send.key), "%s", it.key);
        if (i < 4) std::snprintf(g_send.keys[i], sizeof(g_send.keys[i]), "%s", it.key);
        g_send.b = it.b; g_send.u = it.u;
        g_send.f = it.kind == ZHAC_VAL_INT ? static_cast<double>(it.i) : it.f;
        std::snprintf(g_send.s, sizeof(g_send.s), "%s", it.kind == ZHAC_VAL_STR && it.s ? it.s : "");
        out[i].status = static_cast<uint8_t>(i < 4 && g_status[i] >= 0 ? g_status[i]
                                             : !g_send_result ? ZHAC_SET_FAILED
                                             : g_kept ? ZHAC_SET_KEPT : ZHAC_SET_SENT);
        out[i].ct_mireds = -1;
        out[i].level = i < 4 ? g_level[i] : -1;
        // what the adapter says the light got: a moveToColorTemp goes out for the light's white (a key such as
        // color_temp_startup is a setting, whose frame is no moveToColorTemp)
        if (std::strcmp(it.key, "color_temp") == 0 || std::strncmp(it.key, "color_temp_l", 12) == 0) {
            if (it.kind == ZHAC_VAL_STR) {
                std::snprintf(g_ct_text_asked, sizeof(g_ct_text_asked), "%s", it.s ? it.s : "");
                out[i].ct_mireds = g_ct_text_sent;
            } else {
                g_ct_asked = it.kind == ZHAC_VAL_UINT ? static_cast<double>(it.u) : g_send.f;
                out[i].ct_mireds = g_ct_sent;
            }
        }
    }
}
void device_shadow_update_optimistic(uint64_t ieee, const char* key, uint8_t val_type, int32_t val) {
    if (g_shadow.writes < 4) {
        std::snprintf(g_shadow.log_key[g_shadow.writes], sizeof(g_shadow.log_key[0]), "%s", key);
        g_shadow.log_vt[g_shadow.writes] = val_type; g_shadow.log_val[g_shadow.writes] = val;
    }
    g_shadow.writes++; g_shadow.ieee = ieee; g_shadow.vt = val_type; g_shadow.val = val;
    std::snprintf(g_shadow.key, sizeof(g_shadow.key), "%s", key);
}
bool device_shadow_get_attr(uint64_t, const char* key, ShadowAttr* out) {
    const int32_t v = std::strcmp(key, "brightness") == 0 ? g_shadow_brightness
                    : std::strcmp(key, "state") == 0      ? g_shadow_state : -1;
    if (v < 0) return false;
    std::memset(out, 0, sizeof(*out));
    std::snprintf(out->key, sizeof(out->key), "%s", key);
    out->val_type = std::strcmp(key, "state") == 0 ? VAL_BOOL : VAL_INT;
    out->int_val = v;
    return true;
}
uint16_t device_shadow_get_transition_ds(uint64_t) { return g_option_ds; }
void device_shadow_update_optimistic_text(uint64_t ieee, const char* key, const char* value, bool create) {
    g_shadow.text_writes++; g_shadow.ieee = ieee; g_shadow.text_create = create;
    std::snprintf(g_shadow.text_key, sizeof(g_shadow.text_key), "%s", key);
    std::snprintf(g_shadow.text_val, sizeof(g_shadow.text_val), "%s", value);
}
void device_shadow_update_optimistic_str(uint64_t ieee, const char* key, const char* val) {
    g_shadow.ieee = ieee;
    if (g_shadow.str_writes < 4) {
        std::snprintf(g_shadow.str_key[g_shadow.str_writes], sizeof(g_shadow.str_key[0]), "%s", key ? key : "");
        std::snprintf(g_shadow.str_val[g_shadow.str_writes], sizeof(g_shadow.str_val[0]), "%s", val ? val : "");
    }
    g_shadow.str_writes++;
}
zhac_rpc_done_fn_t g_rpc_done_hook = nullptr;
extern "C" void zhac_adapter_register_rpc_done(zhac_rpc_done_fn_t fn) { g_rpc_done_hook = fn; }
extern "C" bool zhac_adapter_color_state(uint64_t, const char*, const char*, char* hex, const char** mode) {
    g_state_calls++;
    std::snprintf(hex, 8, "%s", g_colour_light ? g_state_hex : "");
    *mode = g_colour_light ? g_state_mode : nullptr;
    return g_colour_light;
}
extern "C" bool zhac_adapter_key_is_state(uint64_t, const char*, const char*, const char* key) {
    std::snprintf(g_state_key_asked, sizeof(g_state_key_asked), "%s", key ? key : "");
    return g_state_key;
}

// ── cut two: rename / permit join / remove ──────────────────────────────
void zap_store_mark_dirty(const ZapDevice* dev, ZapPersistPriority pri) {
    g_store.dirty_marks++; g_store.dirty_pri = pri;
    g_store.dirty_flags = dev ? dev->flags : 0;
    std::snprintf(g_store.dirty_name, sizeof(g_store.dirty_name), "%s", dev ? dev->friendly_name : "");
}
bool zap_store_delete_device(uint64_t) {
    g_store.deletes++;
    g_store.pool_had_device_at_delete = s_have_dev;
    return true;
}
void device_shadow_remove(uint64_t) { g_store.shadow_removes++; }
extern "C" void zhac_adapter_invalidate_def_cache(uint64_t) { g_store.def_cache_invalidates++; }
extern "C" void zhac_adapter_fallback_clear(uint64_t) { g_store.fallback_clears++; }
extern "C" void zhac_adapter_drop_waiting(uint64_t) { g_store.held_drops++; }
void zb_diag_forget(uint64_t ieee) { g_store.diag_forgets++; g_store.diag_forget_ieee = ieee; }
bool zigbee_pool_remove(uint64_t ieee) {
    g_store.pool_removes++;
    if (s_have_dev && s_dev.ieee_addr == ieee) { s_have_dev = false; return true; }
    return false;
}
bool zigbee_leave_req(uint16_t nwk, uint64_t ieee) {
    g_store.leave_reqs++; g_store.leave_nwk = nwk; g_store.leave_ieee = ieee; return true;
}
bool zigbee_permit_join(uint8_t secs) { g_store.permit_calls++; g_store.permit_secs = secs; return g_radio_result; }
static bool fake_backend_remove(uint64_t ieee) { g_store.backend_removes++; return zigbee_pool_remove(ieee); }
static DeviceBackend s_backend{};
DeviceBackend* device_backend_find(NcpProtocol) {
    if (!g_have_backend) return nullptr;
    s_backend.remove_device = fake_backend_remove;
    return &s_backend;
}
void event_bus_publish(const Event& e) {
    if (e.type == EventType::DEVICE_LEAVE) { g_store.leave_events++; std::memcpy(&g_store.leave_event_ieee, e.data, sizeof(uint64_t)); }
}
