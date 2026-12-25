// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
// Component-private scheduler API.

#include <stdbool.h>
#include <stdint.h>

#include "lua.h"

#ifdef __cplusplus
extern "C" {
#endif

// Schedule a sleep for the coroutine identified by `ref`. Returns
// false if the timer pool is saturated.
bool lua_scheduler_sleep(int coroutine_ref, uint32_t delay_ms);

// Queue an event dispatch. TaskLua walks the REG_ON_* table for the
// given `event_kind` (0=boot, 1=attr_change, 2=mqtt, 3=zcl_raw) and
// spawns one coroutine per registered handler, passing payload fields
// as args.
// `payload` is an EventBus `Event::data` (all of it is copied: 168 bytes since
// the z2m-parity widening) for the corresponding event type. Returns false
// when the queue is full (dropped-on-overflow semantics).
bool lua_scheduler_push_event(uint8_t event_kind, const void* payload);

// Trigger context handed to scripts invoked via `DO script.run "..."`.
// Mirrors `SimpleRulesScriptEvent` without taking a simple_rules
// dependency at the scheduler layer. Any field may be empty/zero when
// the trigger isn't a device-attr event.
typedef struct {
    const char* key;       // attr name, or "" for non-attr triggers
    const char* value;     // stringified trigger value (legacy arg)
    uint64_t    ieee;      // source device IEEE, 0 when not device-triggered
    uint16_t    cluster;   // ZCL cluster id, 0 for non-attr triggers
    uint16_t    attr_id;   // ZCL attribute id, 0 for non-attr triggers
    uint8_t     val_type;  // ValType enum
    int32_t     int_val;   // raw int (VAL_INT/BOOL)
    const char* str_val;   // raw string (VAL_STR), or ""
} LuaScriptInvokeArgs;

// Enqueue an on-demand execution of a named script from the SPIFFS
// cache. Used by the simple_rules `DO script.run "<name>"` hook. The
// script is resumed with a single table arg carrying `args` verbatim
// (`value`, `key`, `ieee`, `cluster`, `attr_id`, `val_type`, `int_val`,
// `str_val`). `args` may be NULL for pure trigger fire-and-forget with
// no context.
bool lua_scheduler_push_run_named(const char* name,
                                    const LuaScriptInvokeArgs* args);

// Enqueue the boot-time "compile + spawn every stored script" pass
// (MSG_LOAD_ALL). The body runs on TaskLua so it cannot race in-flight
// coroutine resumes on the shared lua_State. Returns false when the
// queue is full.
bool lua_scheduler_push_load_all(void);

// TaskLua, from inside a binding called by `L`: the call waited `us` for the radio, which is not the script's own
// run time. Moves the running resume's deadline by it, at most 30 s in one resume; past that the resume is stopped
// as soon as the binding returns.
void lua_scheduler_radio_waited(lua_State* L, int64_t us);

#ifdef __cplusplus
}
#endif
