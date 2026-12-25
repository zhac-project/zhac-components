// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// ha_discovery — Home Assistant MQTT discovery payloads for ZHAC devices.
//
// Pure: no ESP-IDF, no FreeRTOS, no I/O. Takes a device's exposes (the JSON
// array zhac_adapter_build_exposes_json() produces, the same the web UI gets)
// and emits one discovery config per Home Assistant entity. ha_bridge does
// the publishing; this file only decides what to say, so it can be pinned by
// host tests.
//
// Topics (root defaults to "zhac", prefix to "homeassistant"):
//   <prefix>/<component>/zhac_<ieee>_<key>/config   discovery, retained (device triggers:
//                                                    component device_automation, key action_<value>)
//   <root>/devices/<IEEE>/<key>                      state, retained, raw value
//   <root>/devices/<IEEE>/<key>/set                  commands (Home Assistant or anyone;
//                                                    taken with discovery off too)
//   <root>/availability                              "online" / "offline" (LWT)
//   <root>/devices/<IEEE>/availability               battery devices only: "offline"
//                                                    after 48 h of silence (ha_bridge)
// <ieee> is 16 lower-case hex digits, <IEEE> the same upper-case, as the
// existing <root>/devices/<IEEE>/state topic already uses.
#pragma once
#include <cstddef>
#include <cstdint>

#include "ArduinoJson.h"     // ArduinoJson::Allocator (build_device)
#include "zcl_attribute.h"   // ATTR_KEY_MAX

namespace ha {

struct Device {
    uint64_t    ieee;
    const char* name;      // friendly name; the HA device name
    const char* vendor;    // matched definition's vendor, else raw manufacturer
    const char* model;     // matched definition's model, else raw model id
    const char* exposes;   // JSON array of {name,type,access,unit?,category?,values?,value_min?,...}
    bool        battery_powered;   // from the device's power source; a `battery` expose also counts
};

struct Context {
    const char* prefix;     // discovery prefix, "homeassistant"
    const char* root;       // ZHAC MQTT root topic, "zhac"
    const char* bridge_id;  // stable id of this hub on the broker (sanitised root)
};

// One call per entity. `topic` is the config topic; `payload` the JSON config, or null for a device's config past
// the payload cap (1536 B): not to be sent, yet the device's all the same -- ha_bridge keeps it on the device's list,
// so a config an earlier pass sent is not cleared as a leftover (round 2026-12-07 C8 review M4).
using EmitFn = void (*)(const char* component, const char* topic,
                        const char* payload, void* user);

// Emit every discovery config for one device. Returns the entity count (device
// triggers are configs, not entities: not counted), or -1 when `exposes` is
// not a JSON array. Every entity needs the hub's and the device's own
// availability topic. `passive_out`, when given, says whether the device is
// passive (battery): offline after 48 h of silence, not by the availability ping.
//
// Compositions, in this order, each consuming the exposes it uses:
//   local_temperature + a writable heating setpoint   -> climate (+ system_mode, preset,
//                                                        running_state, fan_mode)
//   writable state + brightness (+ color_temp,          -> light (xy / hs colour rides
//     color_x/color_y or color_xy, hue/saturation)         the color_xy / color_hs pairs)
//   writable position and/or state enum OPEN/CLOSE     -> cover (+ tilt)
//   writable lock_state on/off, or state LOCK/UNLOCK    -> lock
//     + a worded lock_state
//   fan_state, or a fan_mode with "off"                 -> fan (+ preset modes)
//   read-only enum "action" with a value list           -> event, and one device trigger
//                                                          (device_automation) per value
// Everything else becomes the single entity its type implies.
//
// `timer_gangs` / `n_timer_gangs`: the device's on/off gangs the hub keeps timers for ("state" or
// "state_<label>", as zhac_adapter_onoff_gangs lists them; null / 0 = none). Each gang gets five entities
// beside the exposes' own, which do not count against the kMaxExposes cap: the numbers `on_for`, `on_in`,
// `off_in` (minutes 0-1440, 0 cancels; commands only) and the timestamp sensors `on_at`, `off_at`. A gang
// `state_<label>` names them `on_for_<label>`, ... `off_at_<label>`.
//
// The first kMaxExposes exposes are read; `skipped_out`, when given, gets how many came after them (none in the
// registry today: its longest list, Ensystec-Leak-Protect-Zigbee, has 102, and a supplement adds 16 at most).
//
// `alloc`, when given, holds the parsed exposes (the whole list, kept for the pass) and each config's document;
// null is ArduinoJson's default (malloc). ha_bridge passes its PSRAM one: on the S31 malloc would put the parse's
// small blocks -- 10-15 KB for an 8 KB list -- in internal RAM (round 2026-12-07 C4 I-1).
inline constexpr size_t kMaxExposes = 128;
int build_device(const Device& d, const Context& c, EmitFn emit, void* user,
                 bool* passive_out,
                 const char (*timer_gangs)[ATTR_KEY_MAX], size_t n_timer_gangs,
                 size_t* skipped_out = nullptr, ArduinoJson::Allocator* alloc = nullptr);

// <root>/devices/<IEEE>/availability. Returns length, or -1 if it does not fit.
int device_availability_topic(char* out, size_t cap, const char* root, uint64_t ieee);

// Emit the hub's own entity (a connectivity sensor on <root>/availability).
// Every device names the hub as its `via_device`, which needs it to exist.
void build_bridge(const Context& c, const char* fw_version, const char* model,
                  EmitFn emit, void* user);

// Context::bridge_id for a root topic: every character Home Assistant does not
// take in an id becomes '_' ("home/zhac-garage" -> "home_zhac-garage").
void bridge_id(char* out, size_t cap, const char* root);

// Diagnostic sensors on the hub's own device (the one build_bridge makes):
// uptime, CPU per core, free internal RAM, free PSRAM and device count, read
// with value_json templates from the JSON a firmware publishes on
// <root>/bridge/metrics (keys as in /api/status). Topics are
// <prefix>/sensor/zhac_bridge_<bridge_id>_<key>/config; an empty retained
// payload on each removes the sensor again.
void build_bridge_metrics(const Context& c, EmitFn emit, void* user);

// <root>/devices/<IEEE>/<key>. Returns length, or -1 if it does not fit.
int state_topic(char* out, size_t cap, const char* root, uint64_t ieee, const char* key);

// <prefix>/<component>/zhac_<ieee>_<key>/config. Returns length or -1.
int config_topic(char* out, size_t cap, const char* prefix, const char* component,
                 uint64_t ieee, const char* key);

// A device's discovery configs as a list, which ha_bridge keeps per device (in NVS) to clear what a later pass no
// longer produces (task C8, z2m parity 2026-12-07): one "<component>/<key>\n" line per config topic
// <prefix>/<component>/zhac_<ieee>_<key>/config, the prefix and the device being the holder's (~20 bytes a config
// instead of ~70). A list is a C string; `cap` counts its NUL.

// Adds `topic`'s line unless the list has it. False when it does not fit, or `topic` is no device config topic.
bool list_add(char* list, size_t cap, const char* topic);

// The config topic of the line `line` points at (up to its '\n'). Returns length, or -1.
int list_topic(char* out, size_t cap, const char* prefix, uint64_t ieee, const char* line);

// The values a device keeps on the broker (<root>/devices/<IEEE>/<key>) are on the same list, so that they can be
// cleared once it is gone: a config line stands for the value of its key too, and one more line, "/<key>\n", for each
// other value -- a light's `brightness`, or one no expose names. list_topic gives -1 for such a line.
// Adds `key` unless a line has it or it is never retained (state_retained). What does not fit is left out.
void list_add_value(char* list, size_t cap, const char* key);
// The same for every key an exposes list (JSON array text) names.
void list_add_values(char* list, size_t cap, const char* exposes_json);
// The same for the "/<key>" lines of `before`.
void list_keep_values(char* list, size_t cap, const char* before);
// The value topic of the line at `line`. Returns length, or -1 (a device trigger has none).
int list_value_topic(char* out, size_t cap, const char* root, uint64_t ieee, const char* line);

// Into `out`: the lines of `before` that `now` lacks -- an earlier pass's configs to clear. False when they do not
// all fit.
bool list_stale(const char* before, const char* now, char* out, size_t cap);

// Into `out`: for a device with no earlier list (the first pass after the upgrade that brought the lists), what the
// firmware before may have published for the entities `now` lists and `now` no longer produces:
//   light/light_<ch>  <- switch/state_<ch>, number/brightness_<ch>, number/color_temp_<ch>   (composed since C7)
//   cover/cover_<ch>  <- number/position_<ch>, select/state_<ch>, sensor/state_<ch>, number/tilt_<ch>
//   <c>/<base>_<ch>   <- <c>/<base>, <ch> a channel by its shape (zcl_attr_key_channel): state -> state_l1,
//                        water_leak -> water_leak_alarm_1, cover -> cover_l1, on_for -> on_for_l1
// False when they do not all fit.
bool list_retired(const char* now, char* out, size_t cap);

// Recognise "<root>/devices/<IEEE>/<key>/set". Fills ieee and key; false for
// any other topic, including the device's own state topics.
bool parse_command_topic(const char* topic, size_t len, const char* root,
                         uint64_t* ieee, char* key, size_t key_cap);

// A command payload from Home Assistant as a JSON scalar the firmware's
// attribute setter takes: "1" -> 1, "21.0" -> 21, "21.5" -> 21.5,
// "true" -> true, "heat" -> "heat". False if it does not fit `cap`.
bool command_value_json(const char* payload, size_t len, char* out, size_t cap);

// A device state value (JSON scalar) as the MQTT payload Home Assistant
// matches against: true/false -> 1/0, numbers as written, strings unquoted.
bool state_payload(const char* value_json, char* out, size_t cap);

// Whether a state value is published retained. A button press ("action", or a
// gang's "action_<x>": zcl_attr_key_is_action) is not: retained, it would fire
// again on every Home Assistant restart. Nor is
// a secret, such as a keypad code (zcl_attr_key_is_secret, review ZR-06),
// which would otherwise wait on the broker for every new subscriber.
bool state_retained(const char* key);

// Whether a state value is an event that z2m clears right after publishing it
// (publishes "" on the next tick): Inovelli's notificationComplete
// (lib/inovelli.ts led_effect_complete). ha_bridge publishes "" after it, so
// two identical completions are two changes and the retained value ends empty.
bool state_cleared_after(const char* key);

// Whether a device's exposes (JSON array text) name a secret key. Older
// firmware published those retained, and a publish without retain does not
// remove a retained message, so ha_bridge clears such a device's topic.
bool names_secret(const char* exposes_json);

// Calls fn(key, ctx) (fn may be null) for every key ("name") of the exposes
// JSON that is a secret (zcl_attr_key_is_secret: a base name, or a channel of
// one such as pin_code_l1); returns how many. A value list's words are not
// keys (pin_code_added is an action value).
size_t secret_properties(const char* exposes_json, void (*fn)(const char* key, void* ctx), void* ctx);

// A float stored x100 (the shadow's VAL_FLOAT) as JSON number text with at
// most two decimals: 2137 -> "21.37", 4820 -> "48.2", 2100 -> "21",
// -5 -> "-0.05". Returns length, or -1 if it does not fit.
int x100_to_json(char* out, size_t cap, int32_t v);

}  // namespace ha
