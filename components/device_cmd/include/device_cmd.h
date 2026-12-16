// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// device_cmd -- set one attribute of a device, the same way from every door.
//
// Before this file each transport had its own copy of the same twenty lines
// (pool lookup, value dispatch, optimistic shadow) and they drifted: REST
// truncated decimals the WebSocket accepted, group fan-out skipped the shadow,
// the P4's HAP handler had its own rules. Now REST, WebSocket, MQTT, HAP, Lua
// and the rule engine call one function and get one set of results: a message
// of one key or several (device_cmd_set_many), the same path either way.
//
// Contract:
//   * the device pool is read under its lock and released BEFORE the radio is
//     touched (a slow send must never stall device reports);
//   * bool / integer / decimal / string go to the converter as such -- the
//     converter owns scaling; a converter that only takes integers refuses a
//     decimal and that comes back as DEVCMD_NO_CONVERTER, never a truncation;
//   * on success the shadow gets an optimistic value: "state" -> VAL_BOOL,
//     other integers -> VAL_INT, decimals -> VAL_FLOAT x100, strings -> the
//     new text, but only for a key the device itself reported as text (an
//     enum such as keep_time); other text waits for the device's report. A
//     light's white and colour are mirrored as its next report will carry
//     them: color_temp as the integer mireds it was sent (rounded, clamped to
//     the light's range; a text pick such as "warm" or "2700K" too, through
//     the library's own conversion, never stored as text), plus color_mode =
//     "color_temp"; any colour key (color_hex, color, color_xy, color_hs,
//     color_x / color_y, hue, saturation) also sets color_hex (the colour at
//     full brightness) and color_mode from the converter's memory;
//   * a text of ZHAC_TEXT_MAX (1024) bytes or more is refused as DEVCMD_TOO_LONG
//     before anything is sent, from every transport, so a converter never gets
//     more than 1023 bytes;
//   * a write the adapter kept without a frame (a state-only setting,
//     ZHAC_SET_KEPT) is a confirmed state change: the shadow takes
//     it as ZCL_ATTR (device_shadow_keep), so rules and Lua see it, text included,
//     whether or not the device ever reported the key -- past the device's
//     filter / throttle / debounce options, and not at all when the shadow
//     already holds that value; it carries the rule hop set by device_cmd_set_hop;
//   * a color_hex that is not "#rrggbb", or is black, is refused as
//     DEVCMD_BAD_COLOUR before anything is sent or stored;
//   * a key the hub owns itself (device timers) is taken by the pre-hook
//     (device_cmd_set_pre_hook) after those checks and before the pool lookup;
//   * a command that is no state (the move / step family: brightness_move,
//     color_temp_step, hue_move, ...) is sent and never stored, so the shadow
//     grows no attribute for it; brightness_step / brightness_step_onoff
//     mirror the brightness it leads to (and, for _onoff, the state), as z2m
//     computes it from the shadow's brightness and state.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DEVCMD_BOOL = 0,
    DEVCMD_INT,      // any integral number (negative allowed)
    DEVCMD_FLOAT,    // a number with a fraction
    DEVCMD_STR,      // an enum option or other text
} DevCmdKind;

typedef struct {
    DevCmdKind  kind;
    bool        b;
    int64_t     i;
    double      f;
    const char* s;   // valid for the call only
} DevCmdValue;

typedef enum {
    DEVCMD_OK = 0,
    DEVCMD_BAD_ARGS,       // no key, no value
    DEVCMD_BAD_VALUE,      // value kind not one of the four (JSON null, object, array)
    DEVCMD_NOT_FOUND,      // no such device in the pool
    DEVCMD_NO_CONVERTER,   // no converter claims the key for this device, or it refused the value
    DEVCMD_BAD_NAME,       // rename: empty, longer than 29 bytes, or holds a quote, backslash or control character
    DEVCMD_RADIO,          // the radio refused (permit join)
    DEVCMD_BAD_COLOUR,     // color_hex that is not "#rrggbb", or is black (set_attr)
    DEVCMD_LOCAL,          // remove: a device on the hub itself (Hub I/O) goes with its pin config
    DEVCMD_TIMER_ORDER,    // device timers: the turn-off time is before the turn-on time
    DEVCMD_TIMER_FULL,     // device timers: no room for one more timer
    DEVCMD_TOO_LONG,       // a text value of ZHAC_TEXT_MAX bytes or more (C10 fix round 1): nothing sent
    DEVCMD_NOT_KEPT,       // a state-only value the shadow could not keep (its table full; C10 phase B fix round 1)
    DEVCMD_NO_MEMORY,      // the hub had no memory for the command: nothing sent (W6-T2 fix round 1)
    DEVCMD_BUSY,           // a Shelly RPC setting while 4 wait to be sent already: nothing sent (W6-B fix round 3)
    // Accepted, not done: a Shelly RPC setting the hub sends in the background (the adapter's RPC task); the state
    // changes once the device confirms, and stays as it was when it refuses or says nothing (W6-B fix round 4).
    DEVCMD_QUEUED,
    DEVCMD_NOT_SAVED,      // device timers: an "on for" the hub could not save to flash: nothing sent (review 2026-12-16 R02)
} DevCmdResult;

// The set was taken: done (DEVCMD_OK) or queued (DEVCMD_QUEUED).
static inline bool device_cmd_accepted(DevCmdResult r) { return r == DEVCMD_OK || r == DEVCMD_QUEUED; }

// The words every transport answers with. Stable: the web UI and the docs use them.
const char* device_cmd_result_str(DevCmdResult r);

// The rule hop the next state-only writes on this task carry (C10 fix round 2):
// the rule engine sets its triggering event's hop + 1 around a rule's actions
// and 0 after, so a chain of rules writing state-only keys back and forth stops
// at its MAX_EVENT_HOPS. Per task (thread_local). Others leave it 0.
void device_cmd_set_hop(uint8_t hop);

// `ep` 0 = the device's first endpoint (its default).
// = device_cmd_set_attr_ex(..., -1): a light fades by its device option (rules,
// Lua, Home Assistant, MQTT and the UI's plain writes all come here).
DevCmdResult device_cmd_set_attr(uint64_t ieee, uint8_t ep, const char* key, const DevCmdValue* v);

// The same with a per-command fade, in tenths of a second as on the wire (z2m
// `transition`). The converter is told, in this order: `transition_ds` when it
// is 0..65534 (0 = an instant change, and it beats the option); else -1 =
// the device's option (device_shadow_set_transition_ds); else "none"
// (ZHAC_TRANSITION_UNSET). Anything else is DEVCMD_BAD_VALUE and nothing is
// sent. Converting seconds to tenths and clamping to the user range is the
// caller's job.
DevCmdResult device_cmd_set_attr_ex(uint64_t ieee, uint8_t ep, const char* key, const DevCmdValue* v,
                                    int32_t transition_ds);

// One set message, several keys of one device (z2m's {"gradient": [...],
// "gradient_style": "linear"}, {"state": "ON", "brightness": 200}): every
// transport with a message of several keys comes here, and set_attr_ex is a
// message of one. Each key is checked as set_attr_ex checks one (results[i]);
// the keys that pass go to the adapter as ONE message
// (zhac_adapter_send_message): in z2m's order, a converter may carry a sibling
// key in its own frame (that key is mirrored as sent: it went out with that
// frame), and sends the extra frames it asks for. Per key the same shadow work
// as a single set. Returns the first result in message order that is neither
// DEVCMD_OK nor DEVCMD_QUEUED; else DEVCMD_QUEUED when a key was queued; else
// DEVCMD_OK. `results` (n entries) may be NULL. n 0 or above
// DEVCMD_MAX_KEYS: DEVCMD_BAD_ARGS, nothing sent.
#define DEVCMD_MAX_KEYS 16
typedef struct {
    const char* key;
    DevCmdValue v;
} DevCmdKeyValue;
DevCmdResult device_cmd_set_many(uint64_t ieee, uint8_t ep, const DevCmdKeyValue* kv, size_t n,
                                 int32_t transition_ds, DevCmdResult* results);

// A device on the hub itself (protocol PROTO_LOCAL, the Hub I/O pins) has no
// radio or converter: set_attr hands it to this handler instead, which drives
// the pin and publishes the value itself. None registered: DEVCMD_NO_CONVERTER.
typedef DevCmdResult (*device_cmd_local_fn)(uint64_t ieee, const char* key, const DevCmdValue* v);
void device_cmd_set_local_handler(device_cmd_local_fn fn);

// The hub owns some write keys itself (device timers: `on_for` and the like):
// they never reach the radio. Called by set_attr_ex after its argument checks
// and before the pool lookup, with the caller's `ep` as given (0 = unresolved).
// Return true to consume the write: set_attr_ex answers `*out` and sends and
// mirrors nothing. Return false to let it go on as before (the hook may only
// look). No device_cmd lock is held while it runs, so a hook may call
// device_cmd_set_attr again (the timers send ON that way). It runs on the
// caller's task. `fn` nullptr clears it. Register once at boot.
typedef bool (*device_cmd_pre_fn)(uint64_t ieee, uint8_t ep, const char* key,
                                  const DevCmdValue* v, DevCmdResult* out);
void device_cmd_set_pre_hook(device_cmd_pre_fn fn);

static inline DevCmdValue device_cmd_bool(bool b)         { DevCmdValue v = {DEVCMD_BOOL, b, 0, 0.0, 0}; return v; }
static inline DevCmdValue device_cmd_int(int64_t i)       { DevCmdValue v = {DEVCMD_INT, false, i, 0.0, 0}; return v; }
static inline DevCmdValue device_cmd_float(double f)      { DevCmdValue v = {DEVCMD_FLOAT, false, 0, f, 0}; return v; }
static inline DevCmdValue device_cmd_str(const char* s)   { DevCmdValue v = {DEVCMD_STR, false, 0, 0.0, s}; return v; }
// A JSON number: integral values become DEVCMD_INT, others DEVCMD_FLOAT.
DevCmdValue device_cmd_number(double d);

// ── Rename ──────────────────────────────────────────────────────────────
// Validates (device.list rows are built with snprintf, so one quote or
// backslash in a name would break the whole list), writes the pool, persists
// at HIGH priority, then calls the changed hook.
DevCmdResult device_cmd_rename(uint64_t ieee, const char* name);

// What must follow a rename lives in the composition root, not here: the rule
// engine re-resolves names (simple_rules depends on this component, so it
// cannot be called from it) and Home Assistant learns the new name where that
// bridge exists. Register once at boot; one hook is enough.
typedef void (*DevCmdChangedFn)(uint64_t ieee);
void device_cmd_set_changed_hook(DevCmdChangedFn fn);

// ── Permit join ─────────────────────────────────────────────────────────
// `secs` 0 closes the window. 255 means "forever" on the air and is clamped
// to 254 (the longest bounded window) so no transport can leave the network
// open with no auto-close. The deadline is kept here so REST and WebSocket
// agree on whether the window is open.
DevCmdResult device_cmd_permit_join(uint8_t secs);
void device_cmd_permit_join_status(bool* open, int* remaining_s);

// ── Remove ──────────────────────────────────────────────────────────────
// Soft: ask the device to leave, tombstone it in the pool and persist the
// mark, so lists hide it and a rejoin keeps its name. Hard: leave, then wipe
// the pool slot, the shadow, the converter caches and the stored row; every
// step is idempotent, so hard on an unknown IEEE still returns OK (it cleans
// leftovers of a device the pool no longer has).
DevCmdResult device_cmd_remove(uint64_t ieee, bool hard);

// Records a core keeps per device outside this component (its options, its
// group-membership mirror) must go with a hard remove, or a device paired
// again later inherits them (review PB-08). Called after the hard sweep, on the
// caller's task; a soft remove keeps them for the rejoin. Register once at boot.
typedef void (*DevCmdRemovedFn)(uint64_t ieee);
void device_cmd_set_removed_hook(DevCmdRemovedFn fn);

#ifdef __cplusplus
}  // extern "C"
#endif
