// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Host stub for the zhc_adapter (embedded-zhc <-> platform) boundary. The real
// adapter pulls in the entire zhc device-definition library; the zigbee_mgr
// harness only needs the SYMBOLS to resolve and a couple of observable hooks.
// Every function is a deterministic no-op EXCEPT zhac_adapter_invalidate_def_
// cache(), which records its argument so the test can assert that
// zigbee_pool_remove() drops the adapter's cached definition.
//
// Signatures come from the real zhc_adapter.h (extern "C"); definitions here
// inherit that linkage. Parameters are left unnamed so the stub stays clean
// under -Wall -Wextra -Werror (no production code is modified).
#include "zhc_adapter.h"
#include "znp_stub.h"   // spy accessor declarations

#include <cstdio>
#include <cstring>
#include <string>

namespace {
uint64_t g_last_invalidated_ieee = 0;
int      g_invalidate_count      = 0;
}  // namespace

// ── cache-invalidation spy ──────────────────────────────────────────────
uint64_t zhac_stub_last_invalidated_ieee() { return g_last_invalidated_ieee; }
int      zhac_stub_invalidate_count()       { return g_invalidate_count; }
void     zhac_stub_reset() { g_last_invalidated_ieee = 0; g_invalidate_count = 0; }

// ── lifecycle / registration hooks (no-ops) ─────────────────────────────
void zhac_adapter_init(void) {}
void zhac_adapter_register_send(zhac_af_send_fn_t) {}
void zhac_adapter_register_sleepy(zhac_is_sleepy_fn_t) {}
zhac_poll_device_fn_t g_stub_poll_source = nullptr;
void zhac_adapter_register_poll_source(zhac_poll_device_fn_t fn) { g_stub_poll_source = fn; }
zhac_seen_fn_t g_stub_seen_fn = nullptr;
void zhac_adapter_register_seen(zhac_seen_fn_t fn) { g_stub_seen_fn = fn; }
zhac_seen_fn_t g_stub_offline_fn = nullptr;
void zhac_adapter_register_offline(zhac_seen_fn_t fn) { g_stub_offline_fn = fn; }
// Captured rather than discarded so a test can drive the REAL
// zhc_shadow_bridge callback (which lives in an anonymous namespace and is
// otherwise unreachable) exactly the way zhc_adapter would.
zhac_shadow_update_fn_t g_stub_shadow_fn = nullptr;
void zhac_adapter_register_shadow(zhac_shadow_update_fn_t fn) { g_stub_shadow_fn = fn; }
zhac_state_text_fn_t g_stub_state_text_fn = nullptr;
void zhac_adapter_register_state_text(zhac_state_text_fn_t fn) { g_stub_state_text_fn = fn; }
zhac_attr_blob_load_fn_t g_stub_attr_load = nullptr;
zhac_attr_blob_save_fn_t g_stub_attr_save = nullptr;
void zhac_adapter_register_attr_blob(zhac_attr_blob_load_fn_t load, zhac_attr_blob_save_fn_t save) {
    g_stub_attr_load = load;
    g_stub_attr_save = save;
}
zhac_node_endpoints_fn_t g_stub_node_endpoints = nullptr;
void zhac_adapter_register_node_endpoints(zhac_node_endpoints_fn_t fn) { g_stub_node_endpoints = fn; }
void zhac_adapter_register_configure(zhac_configure_bind_fn_t,
                                     zhac_configure_report_fn_t) {}
void zhac_adapter_register_configure_ex(zhac_configure_cmd_fn_t,
                                        zhac_configure_read_fn_t,
                                        zhac_configure_sleep_fn_t) {}
void zhac_adapter_register_configure_write(zhac_configure_write_fn_t) {}
void zhac_adapter_set_runtime_addr(uint64_t, uint16_t) {}
void zhac_adapter_fallback_clear(uint64_t) {}
zhac_node_refill_fn_t g_stub_node_refill = nullptr;
void zhac_adapter_register_node_refill(zhac_node_refill_fn_t fn) { g_stub_node_refill = fn; }
// Every registration, "<ieee low byte>:<ep> in <clusters> out <clusters>;", for G18.
std::string g_stub_registered;
void zhac_adapter_register_endpoint(uint64_t ieee, uint8_t ep, uint16_t, uint16_t,
                                    const uint16_t* in, size_t n_in,
                                    const uint16_t* out, size_t n_out) {
    char b[16];
    std::snprintf(b, sizeof b, "%02X:%u in", (unsigned)(ieee & 0xFF), (unsigned)ep);
    g_stub_registered += b;
    for (size_t i = 0; i < n_in; i++) { std::snprintf(b, sizeof b, " %04X", (unsigned)in[i]); g_stub_registered += b; }
    g_stub_registered += " out";
    for (size_t i = 0; i < n_out; i++) { std::snprintf(b, sizeof b, " %04X", (unsigned)out[i]); g_stub_registered += b; }
    g_stub_registered += ";";
}

void zhac_adapter_invalidate_def_cache(uint64_t ieee) {
    g_last_invalidated_ieee = ieee;
    g_invalidate_count++;
}

// ── query / decode / configure / send (deterministic stubs) ─────────────
bool zhac_adapter_has_def(uint64_t, const char*, const char*) { return false; }

uint8_t zhac_adapter_power_source_override(const char*, const char*) { return 0; }

// The matched definitions with a when-unknown power source (z2m configureSetPowerSourceWhenUnknown): TS011F mains, TS0201 battery.
uint8_t zhac_adapter_power_source_when_unknown(const char* model_id, const char*) {
    if (model_id && std::strcmp(model_id, "TS011F") == 0) return 0x01;
    if (model_id && std::strcmp(model_id, "TS0201") == 0) return 0x03;
    return 0;
}

// The matched definitions with a "no motion" default (z2m occupancy_timeout):
// the Aqara PIR and TERNCY-PP01 (per side), 90 s. Everything else has none.
uint16_t zhac_adapter_occupancy_timeout_default(const char* model_id, const char*) {
    return (model_id && (std::strcmp(model_id, "lumi.sensor_motion.aq2") == 0 ||
                         std::strcmp(model_id, "TERNCY-PP01") == 0)) ? 90 : 0;
}
// And one with a vibration reset (z2m vibration_timeout): DJT11LM, 90 s.
uint16_t zhac_adapter_vibration_timeout_default(const char* model_id, const char*) {
    return (model_id && std::strcmp(model_id, "lumi.vibration.aq1") == 0) ? 90 : 0;
}
// And a legacy Tuya curtain motor's running reset (z2m legacy.fz.tuya_cover, 3 s; W6-H4): TS0601 here.
uint16_t zhac_adapter_running_reset_default(const char* model_id, const char*) {
    return (model_id && std::strcmp(model_id, "TS0601") == 0) ? 3 : 0;
}

bool zhac_adapter_try_decode(uint64_t, const char*, const char*, uint16_t,
                             uint16_t, uint8_t, uint8_t, const uint8_t*,
                             size_t) {
    return false;
}

bool zhac_adapter_resolve_labels(const char*, const char*, char*, size_t,
                                 char*, size_t, uint64_t) {
    return false;
}

size_t zhac_adapter_build_exposes_json(uint64_t, const char*, const char*,
                                       char*, size_t) {
    return 0;
}

bool zhac_adapter_configure(uint64_t, uint16_t, const char*, const char*) {
    return true;
}

void zhac_adapter_send_message(uint64_t, const char*, const char*, uint16_t, uint8_t,
                               const zhac_set_item_t*, size_t n, uint16_t, zhac_set_outcome_t* out) {
    for (size_t i = 0; i < n; ++i) out[i] = zhac_set_outcome_t{ZHAC_SET_FAILED, -1, -1};
}
