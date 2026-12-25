// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <cstdint>
#include "zhc_adapter.h"   // zhac_rpc_done_fn_t
struct StubSend {
    int calls = 0; int lock_depth = 0; bool locked_during_send = false;
    char kind[8] = {}; uint64_t ieee = 0; uint16_t nwk = 0; uint8_t ep = 0;
    char model[64] = {}; char manu[64] = {}; char key[32] = {};
    bool b = false; uint64_t u = 0; double f = 0; char s[64] = {};
    uint16_t transition_ds = 0;   // what the adapter was handed (0xFFFF = none)
    int messages = 0; int msg_n = 0; char keys[4][32] = {};   // zhac_adapter_send_message calls, the last one's keys
};
struct StubShadow {
    int writes = 0; uint64_t ieee = 0; char key[32] = {}; uint8_t vt = 0; int32_t val = 0;
    int str_writes = 0; char str_key[4][32] = {}; char str_val[4][48] = {};
    int text_writes = 0; char text_key[32] = {}; char text_val[32] = {}; bool text_create = false;
    // a state-only write kept as a confirmed state change (device_shadow_process_ieee), C10 fix round 1
    int kept = 0; char kept_key[48] = {}; uint8_t kept_vt = 0; uint8_t kept_hop = 0; int32_t kept_val = 0; char kept_str[100] = {};
    // every device_shadow_update_optimistic call in order (the first four)
    char log_key[4][32] = {}; uint8_t log_vt[4] = {}; int32_t log_val[4] = {};
};
struct StubStore {
    int dirty_marks = 0; int dirty_pri = -1; char dirty_name[30] = {}; uint8_t dirty_flags = 0;
    int deletes = 0; int shadow_removes = 0; int def_cache_invalidates = 0; int fallback_clears = 0; int held_drops = 0;
    int pool_removes = 0; int leave_reqs = 0; uint16_t leave_nwk = 0; uint64_t leave_ieee = 0;
    int permit_calls = 0; uint8_t permit_secs = 0; int backend_removes = 0;
    bool pool_had_device_at_delete = false;   // R-11: the record must go after the pool entry
    int changed_calls = 0; uint64_t changed_ieee = 0;
    int leave_events = 0; uint64_t leave_event_ieee = 0;
    int diag_forgets = 0; uint64_t diag_forget_ieee = 0;   // zb_diag_forget: the device's unhandled-frame log dropped (R4)
};
extern bool g_keep_result;   // what device_shadow_keep answers (true by default; false = table full)
extern int g_text_puts;   // device_shadow_text_put calls since stub_reset
extern bool g_kept;   // every key of the adapter's message comes back kept (state-only) when true
extern int g_status[4];   // >= 0: the adapter's outcome (zhac_set_status_t) for key i of a message
extern int32_t g_level[4];
extern zhac_rpc_done_fn_t g_rpc_done_hook;   // what device_cmd registered for queued RPC keys  // the adapter's outcome level for key i (the level z2m publishes), -1 none
extern StubSend g_send; extern StubShadow g_shadow; extern StubStore g_store;
extern bool g_send_result; extern bool g_radio_result; extern bool g_have_backend;
// What zhac_adapter_color_state answers: the light's colour as the hub will
// publish it ("#45ff74" / "xy" by default), false when g_colour_light is false.
extern bool g_colour_light; extern const char* g_state_hex; extern const char* g_state_mode;
extern int g_state_calls;
// The mireds the adapter's outcome carries for a numeric color_temp key (-1 by default: none) and the value asked.
extern int32_t g_ct_sent; extern double g_ct_asked;
// The same for a text white pick ("warm", "2700K"): the outcome carries g_ct_text_sent
// (-1 by default) and records the text it was asked about.
extern int32_t g_ct_text_sent; extern char g_ct_text_asked[32];
// What zhac_adapter_key_is_state answers (false by default) and the key it was asked about.
extern bool g_state_key; extern char g_state_key_asked[32];
// What the shadow holds for the step mirror (device_shadow_get_attr): brightness as VAL_INT,
// state as VAL_BOOL; -1 = not there. And the device option device_shadow_get_transition_ds
// answers (0xFFFF = none).
extern int32_t g_shadow_brightness; extern int32_t g_shadow_state; extern uint16_t g_option_ds;
void stub_pool_set(uint64_t ieee, uint16_t nwk, uint8_t ep0, const char* model, const char* manu);
void stub_pool_clear();
void stub_pool_set_protocol(uint8_t proto);   // the pool device's NcpProtocol
void stub_reset();
bool stub_pool_removed_flag();   // the REMOVED tombstone on the pool device
bool stub_pool_has_device();
