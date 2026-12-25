// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// ha_discovery.cpp — see ha_discovery.h. Pure: host-tested in test/host.
#include "ha_discovery.h"

#include <cctype>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

#include "ArduinoJson.h"
#include "zcl_attribute.h"   // zcl_attr_key_is_secret, zcl_attr_key_channel

namespace ha {
namespace {

constexpr unsigned kAccessState = 0b001;   // publishes (z2m access bits, as
constexpr unsigned kAccessSet   = 0b010;   // zhc_adapter emits them)
constexpr size_t   kPayloadCap  = 1536;   // a climate config is the longest
constexpr const char* kSupportUrl = "https://github.com/zhac-project/zhac-docs";   // issues + Discussions

// Read-only numeric -> sensor device_class, only for the units Home Assistant
// accepts with that class (a mismatch makes HA log a warning per update).
struct SensorClass {
    const char* key;
    const char* device_class;
    const char* units;         // '|'-separated
    const char* state_class;
};
constexpr SensorClass kSensorClasses[] = {
    {"temperature",        "temperature",    "°C|°F",                   "measurement"},
    {"local_temperature",  "temperature",    "°C|°F",                   "measurement"},
    {"device_temperature", "temperature",    "°C|°F",                   "measurement"},
    {"humidity",           "humidity",       "%",                       "measurement"},
    {"soil_moisture",      "moisture",       "%",                       "measurement"},
    {"pressure",           "pressure",       "hPa|kPa|Pa|mbar|bar|psi", "measurement"},
    {"illuminance",        "illuminance",    "lx",                      "measurement"},
    {"illuminance_lux",    "illuminance",    "lx",                      "measurement"},
    {"power",              "power",          "W|kW",                    "measurement"},
    {"energy",             "energy",         "Wh|kWh|MWh",              "total_increasing"},
    {"voltage",            "voltage",        "V|mV",                    "measurement"},
    {"current",            "current",        "A|mA",                    "measurement"},
    {"battery",            "battery",        "%",                       "measurement"},
    {"co2",                "carbon_dioxide", "ppm",                     "measurement"},
    {"pm25",               "pm25",           "µg/m³",                   "measurement"},
    {"pm10",               "pm10",           "µg/m³",                   "measurement"},
};

// Read-only binary -> binary_sensor device_class, for the key and each of its
// channels (zcl_attr_key_channel: water_leak_alarm_1, contact_l1). `inverted`: ZHAC follows
// zigbee2mqtt, where contact=true means CLOSED, while HA's door class reads
// "on" as OPEN.
struct BinaryClass {
    const char* key;
    const char* device_class;
    bool        inverted;
};
constexpr BinaryClass kBinaryClasses[] = {
    {"contact",         "door",            true},
    {"occupancy",       "occupancy",       false},
    {"presence",        "presence",        false},
    {"water_leak",      "moisture",        false},
    {"smoke",           "smoke",           false},
    {"gas",             "gas",             false},
    {"carbon_monoxide", "carbon_monoxide", false},
    {"tamper",          "tamper",          false},
    {"battery_low",     "battery",         false},
    {"vibration",       "vibration",       false},
};

// Home Assistant's own hvac mode words; anything else in a device's
// system_mode list cannot be a climate mode.
constexpr const char* kHvacModes[] = {"auto", "off", "cool", "heat", "dry", "fan_only"};

bool unit_in(const char* units, const char* unit) {
    if (!unit || !unit[0]) return false;
    const size_t n = strlen(unit);
    for (const char* p = units; *p;) {
        const char* bar = strchr(p, '|');
        const size_t len = bar ? static_cast<size_t>(bar - p) : strlen(p);
        if (len == n && strncmp(p, unit, n) == 0) return true;
        if (!bar) break;
        p = bar + 1;
    }
    return false;
}

void humanize(const char* key, char* out, size_t cap) {
    size_t i = 0;
    for (; key[i] && i + 1 < cap; i++) out[i] = key[i] == '_' ? ' ' : key[i];
    out[i] = '\0';
    if (out[0]) out[0] = static_cast<char>(toupper(static_cast<unsigned char>(out[0])));
}

struct Expose {
    const char* name     = nullptr;
    const char* type     = nullptr;
    unsigned    access   = 0;
    const char* unit     = nullptr;
    const char* category = nullptr;
    JsonArrayConst values;
    bool has_min = false, has_max = false, has_step = false;
    double min = 0, max = 0, step = 0;   // fractional too: -2.5..2.5 step 0.1 (the hub's value_decimals, W6-H H2)
    bool used = false;

    bool is(const char* t) const { return type && strcmp(type, t) == 0; }
    bool settable() const { return (access & kAccessSet) != 0; }
    bool publishes() const { return (access & kAccessState) != 0; }
    bool has_value(const char* v) const {
        for (JsonVariantConst x : values) if (x.is<const char*>() && strcmp(x.as<const char*>(), v) == 0) return true;
        return false;
    }
    bool has_values() const { return !values.isNull() && values.size() > 0; }
};

Expose read_expose(JsonObjectConst o) {
    Expose e;
    e.name     = o["name"] | (const char*)nullptr;
    e.type     = o["type"] | (const char*)nullptr;
    e.access   = o["access"] | 0u;
    e.unit     = o["unit"] | (const char*)nullptr;
    e.category = o["category"] | (const char*)nullptr;
    e.values   = o["values"].as<JsonArrayConst>();
    if (o["value_min"].is<double>())  { e.has_min = true;  e.min  = o["value_min"].as<double>(); }
    if (o["value_max"].is<double>())  { e.has_max = true;  e.max  = o["value_max"].as<double>(); }
    if (o["value_step"].is<double>()) { e.has_step = true; e.step = o["value_step"].as<double>(); }
    return e;
}

struct Writer {
    const Device&  d;
    const Context& c;
    EmitFn         emit;
    void*          user;
    int            count = 0;
    ArduinoJson::Allocator* alloc = nullptr;   // build_device's; null = ArduinoJson's default

    JsonDocument newdoc() const { return alloc ? JsonDocument(alloc) : JsonDocument(); }

    void topic_of(char* out, size_t cap, const char* key, bool set) const {
        const int n = state_topic(out, cap, c.root, d.ieee, key);
        if (n > 0 && set && static_cast<size_t>(n) + 4 < cap) strcat(out, "/set");
    }

    // Fields every entity shares. `key` names the entity; `name` null means
    // "the device itself" (HA then shows just the device name).
    void base(JsonDocument& doc, const char* key, const char* name) const {
        char buf[24 + ATTR_KEY_MAX];   // "zhac_<16 hex>_" + any z2m key: unique ids never cut
        snprintf(buf, sizeof(buf), "zhac_%016" PRIx64 "_%s", d.ieee, key);
        doc["unique_id"] = buf;
        if (name) doc["name"] = name;
        else      doc["name"] = nullptr;
        // Hub online AND the device itself: ha_bridge sets the device topic "offline"
        // after 48 h of silence (battery) or an unanswered availability ping (mains,
        // research 2026-11-18 B7).
        snprintf(buf, sizeof(buf), "%s/availability", c.root);
        JsonArray av = doc["availability"].to<JsonArray>();
        av.add<JsonObject>()["topic"] = buf;
        char dt[96];
        if (device_availability_topic(dt, sizeof(dt), c.root, d.ieee) > 0)
            av.add<JsonObject>()["topic"] = dt;
        doc["availability_mode"] = "all";
        device(doc);
    }

    // The HA device an entity or a device trigger belongs to, and who made the config.
    void device(JsonDocument& doc) const {
        char buf[64];
        JsonObject dev = doc["device"].to<JsonObject>();
        snprintf(buf, sizeof(buf), "zhac_%016" PRIx64, d.ieee);
        dev["identifiers"].to<JsonArray>().add(buf);
        dev["name"] = (d.name && d.name[0]) ? d.name : buf;
        if (d.vendor && d.vendor[0]) dev["manufacturer"] = d.vendor;
        if (d.model && d.model[0])   dev["model"] = d.model;
        snprintf(buf, sizeof(buf), "zhac_bridge_%s", c.bridge_id);
        dev["via_device"] = buf;
        JsonObject org = doc["origin"].to<JsonObject>();
        org["name"] = "ZHAC";
        org["support_url"] = kSupportUrl;
    }

    void finish(JsonDocument& doc, const char* component, const char* key, bool entity = true) {
        char topic[160];
        if (config_topic(topic, sizeof(topic), c.prefix, component, d.ieee, key) < 0) return;
        char payload[kPayloadCap];
        const size_t n = serializeJson(doc, payload, sizeof(payload));
        // Past the cap the JSON would be cut: no payload, but the config is still the device's (EmitFn).
        emit(component, topic, (n == 0 || n >= sizeof(payload)) ? nullptr : payload, user);
        if (entity) count++;
    }

    // One device trigger per press value (research 2026-11-18 A11): what HA's
    // trigger picker lists and z2m remote blueprints match, as z2m's
    // `device_automation/<ieee>/action_<value>`. It fires on the raw value the
    // action state topic carries. The value is cleaned for the topic only.
    void triggers(const Expose& e) {
        char topic[96];
        topic_of(topic, sizeof(topic), e.name, false);
        for (JsonVariantConst v : e.values) {
            const char* value = v.as<const char*>();
            if (!value || !value[0]) continue;
            char key[64];
            snprintf(key, sizeof(key), "action_%s", value);
            for (char* k = key; *k; k++) {
                const bool ok = (*k >= 'a' && *k <= 'z') || (*k >= 'A' && *k <= 'Z') ||
                                (*k >= '0' && *k <= '9') || *k == '_' || *k == '-';
                if (!ok) *k = '_';
            }
            JsonDocument doc = newdoc();
            doc["automation_type"] = "trigger";
            doc["type"]            = "action";
            doc["subtype"]         = value;
            doc["payload"]         = value;
            doc["topic"]           = topic;
            device(doc);
            finish(doc, "device_automation", key, false);
        }
    }

    void category(JsonDocument& doc, const Expose& e) const {
        if (!e.category) return;
        if (strcmp(e.category, "diagnostic") == 0) doc["entity_category"] = "diagnostic";
        // HA allows "config" only on entities you can change.
        else if (strcmp(e.category, "config") == 0)
            doc["entity_category"] = e.settable() ? "config" : "diagnostic";
    }

    // `xy` / `hs`: the device speaks colour; the converter carries the pairs
    // on the keys `color_xy` ("x,y", CIE 1931) and `color_hs` ("h,s", 0-360
    // and 0-100), the same shape Home Assistant's light uses on the wire.
    // A composed entity's fields: `key` "light" / "cover" is the device itself (no name of its own), a channel's
    // "light_l1" / "cover_l2" is named after it ("Light l1").
    void base_of(JsonDocument& doc, const char* key, const char* whole) const {
        char label[48];
        humanize(key, label, sizeof(label));
        base(doc, key, strcmp(key, whole) == 0 ? nullptr : label);
    }

    void light(const Expose& state, const Expose& bri, const Expose* ct, bool xy, bool hs, const char* key) {
        JsonDocument doc = newdoc();
        base_of(doc, key, "light");
        char t[160];
        topic_of(t, sizeof(t), state.name, false); doc["state_topic"] = t;
        topic_of(t, sizeof(t), state.name, true);  doc["command_topic"] = t;
        doc["payload_on"] = "1";
        doc["payload_off"] = "0";
        topic_of(t, sizeof(t), bri.name, false); doc["brightness_state_topic"] = t;
        topic_of(t, sizeof(t), bri.name, true);  doc["brightness_command_topic"] = t;
        doc["brightness_scale"] = (bri.has_max && bri.max > 0) ? bri.max : 254;
        if (ct) {
            topic_of(t, sizeof(t), ct->name, false); doc["color_temp_state_topic"] = t;
            topic_of(t, sizeof(t), ct->name, true);  doc["color_temp_command_topic"] = t;
            if (ct->has_min) doc["min_mireds"] = ct->min;
            if (ct->has_max) doc["max_mireds"] = ct->max;
        }
        if (xy) {
            topic_of(t, sizeof(t), "color_xy", false); doc["xy_state_topic"] = t;
            topic_of(t, sizeof(t), "color_xy", true);  doc["xy_command_topic"] = t;
        }
        if (hs) {
            topic_of(t, sizeof(t), "color_hs", false); doc["hs_state_topic"] = t;
            topic_of(t, sizeof(t), "color_hs", true);  doc["hs_command_topic"] = t;
        }
        finish(doc, "light", key);
    }

    // Enum option list -> a JSON array, skipping `drop` (HA reserves "none").
    static void options(JsonArray out, const Expose& e, const char* drop = nullptr) {
        for (JsonVariantConst v : e.values) {
            const char* o = v.as<const char*>();
            if (o && !(drop && strcmp(o, drop) == 0)) out.add(o);
        }
    }

    void topics(JsonDocument& doc, const Expose& e, const char* state_key, const char* cmd_key) {
        char t[160];
        if (state_key && e.publishes()) { topic_of(t, sizeof(t), e.name, false); doc[state_key] = t; }
        if (cmd_key && e.settable())    { topic_of(t, sizeof(t), e.name, true);  doc[cmd_key] = t; }
    }

    // Thermostats and TRVs ship flat exposes; Home Assistant wants one entity.
    void climate(const Expose& temp, const Expose& setpoint, const Expose* mode,
                 const Expose* preset, const Expose* running, const Expose* fan) {
        JsonDocument doc = newdoc();
        base(doc, "climate", nullptr);
        topics(doc, setpoint, "temperature_state_topic", "temperature_command_topic");
        topics(doc, temp, "current_temperature_topic", nullptr);
        doc["temperature_unit"] = (setpoint.unit && strchr(setpoint.unit, 'F')) ? "F" : "C";
        if (setpoint.has_min) doc["min_temp"] = setpoint.min;
        if (setpoint.has_max) doc["max_temp"] = setpoint.max;
        if (setpoint.has_step && setpoint.step > 0) doc["temp_step"] = setpoint.step;
        JsonArray modes = doc["modes"].to<JsonArray>();
        if (mode && mode->settable() && mode->has_values()) {
            for (const char* m : kHvacModes) if (mode->has_value(m)) modes.add(m);
        }
        if (modes.size() > 0) {
            topics(doc, *mode, "mode_state_topic", "mode_command_topic");
        } else {
            modes.clear();
            modes.add("heat");   // a heater with no mode switch: always heating
        }
        if (preset && preset->settable() && preset->has_values()) {
            options(doc["preset_modes"].to<JsonArray>(), *preset, "none");
            topics(doc, *preset, "preset_mode_state_topic", "preset_mode_command_topic");
        }
        if (running && running->publishes()) {
            topics(doc, *running, "action_topic", nullptr);
            // Device words (or 1/0 for a binary running_state) -> HA's action words.
            doc["action_template"] =
                "{% set m = {'heat':'heating','cool':'cooling','fan':'fan','dry':'drying',"
                "'1':'heating','0':'idle'} %}{{ m.get(value, value) }}";
        }
        if (fan && fan->settable() && fan->has_values()) {
            options(doc["fan_modes"].to<JsonArray>(), *fan);
            topics(doc, *fan, "fan_mode_state_topic", "fan_mode_command_topic");
        }
        finish(doc, "climate", "climate");
    }

    void cover(const Expose* position, const Expose* state, const Expose* tilt, const char* key) {
        JsonDocument doc = newdoc();
        base_of(doc, key, "cover");
        if (state) {
            topics(doc, *state, "state_topic", "command_topic");
            doc["payload_open"]  = "OPEN";
            doc["payload_close"] = "CLOSE";
            if (state->has_value("STOP")) doc["payload_stop"] = "STOP";
            else                          doc["payload_stop"] = nullptr;
            doc["state_open"]    = "OPEN";
            doc["state_closed"]  = "CLOSE";
            doc["state_stopped"] = "STOP";
        }
        if (position) {
            topics(doc, *position, "position_topic", "set_position_topic");
            doc["position_open"]   = position->has_max ? position->max : 100;
            doc["position_closed"] = position->has_min ? position->min : 0;
        }
        if (tilt) {
            topics(doc, *tilt, "tilt_status_topic", "tilt_command_topic");
            doc["tilt_min"] = tilt->has_min ? tilt->min : 0;
            doc["tilt_max"] = tilt->has_max ? tilt->max : 100;
        }
        finish(doc, "cover", key);
    }

    // Binary `lock_state` (1/0 both ways), or the zigbee2mqtt shape: commands
    // LOCK / UNLOCK on `state`, the reported word on `lock_state`.
    void lock(const Expose& e) {
        JsonDocument doc = newdoc();
        base(doc, "lock", nullptr);
        topics(doc, e, "state_topic", "command_topic");
        doc["payload_lock"]   = "1";
        doc["payload_unlock"] = "0";
        doc["state_locked"]   = "1";
        doc["state_unlocked"] = "0";
        finish(doc, "lock", "lock");
    }
    void lock_worded(const Expose& state_cmd, const Expose& lock_state) {
        JsonDocument doc = newdoc();
        base(doc, "lock", nullptr);
        topics(doc, state_cmd, nullptr, "command_topic");
        topics(doc, lock_state, "state_topic", nullptr);
        doc["payload_lock"]   = "LOCK";
        doc["payload_unlock"] = "UNLOCK";
        doc["state_locked"]   = "locked";
        doc["state_unlocked"] = "unlocked";
        finish(doc, "lock", "lock");
    }

    // `power`: the on/off expose (fan_state, or a binary fan_mode); null when
    // the enum fan_mode carries "off" itself. `modes`: the enum, for presets.
    void fan(const Expose* power, const Expose* modes) {
        JsonDocument doc = newdoc();
        base(doc, "fan", nullptr);
        if (power) {
            topics(doc, *power, "state_topic", "command_topic");
            doc["payload_on"]  = "1";
            doc["payload_off"] = "0";
        } else {
            // The mode word doubles as the power switch: "off", or the first
            // real speed for on. HA compares the state template's output with
            // payload_on/payload_off, so the template must yield those words.
            const char* on = modes->has_value("on") ? "on" : modes->has_value("auto") ? "auto" : nullptr;
            if (!on) for (JsonVariantConst v : modes->values) {
                const char* o = v.as<const char*>();
                if (o && strcmp(o, "off") != 0) { on = o; break; }
            }
            topics(doc, *modes, "state_topic", "command_topic");
            doc["payload_on"]  = on;
            doc["payload_off"] = "off";
            char tpl[96];
            snprintf(tpl, sizeof(tpl), "{{ 'off' if value == 'off' else '%s' }}", on);
            doc["state_value_template"] = tpl;
        }
        if (modes) {
            JsonArray presets = doc["preset_modes"].to<JsonArray>();
            for (JsonVariantConst v : modes->values) {
                const char* o = v.as<const char*>();
                if (o && strcmp(o, "off") != 0 && strcmp(o, "on") != 0) presets.add(o);
            }
            if (presets.size() == 0) doc.remove("preset_modes");
            else topics(doc, *modes, "preset_mode_state_topic", "preset_mode_command_topic");
        }
        finish(doc, "fan", "fan");
    }

    void one(const Expose& e) {
        const bool set = e.settable();
        char label[48];
        humanize(e.name, label, sizeof(label));
        // A device whose main job is "state" (a plug, a relay) is that entity.
        const char* name = strcmp(e.name, "state") == 0 ? nullptr : label;
        JsonDocument doc = newdoc();
        base(doc, e.name, name);
        char t[160];
        topic_of(t, sizeof(t), e.name, false);
        doc["state_topic"] = t;
        if (set) { topic_of(t, sizeof(t), e.name, true); doc["command_topic"] = t; }
        category(doc, e);

        if (e.is("binary")) {
            if (set) {
                doc["payload_on"] = "1";  doc["payload_off"] = "0";
                doc["state_on"]   = "1";  doc["state_off"]   = "0";
                return finish(doc, "switch", e.name);
            }
            bool inverted = false;
            for (const auto& b : kBinaryClasses) {   // each channel of a key is its own entity of the key's class
                if (zcl_attr_key_channel(e.name, b.key) >= 0) {
                    doc["device_class"] = b.device_class;
                    inverted = b.inverted;
                    break;
                }
            }
            doc["payload_on"]  = inverted ? "0" : "1";
            doc["payload_off"] = inverted ? "1" : "0";
            return finish(doc, "binary_sensor", e.name);
        }
        if (e.is("numeric")) {
            if (e.unit && e.unit[0]) doc["unit_of_measurement"] = e.unit;
            if (set) {
                if (e.has_min && e.has_max && e.max > e.min) {
                    doc["min"] = e.min;
                    doc["max"] = e.max;
                } else {                      // range unknown: don't let HA's
                    doc["min"] = -1000000;    // default 1..100 reject values
                    doc["max"] = 1000000;
                    doc["mode"] = "box";
                }
                if (e.has_step && e.step > 0) doc["step"] = e.step;
                return finish(doc, "number", e.name);
            }
            const char* sc = "measurement";
            for (const auto& s : kSensorClasses) {   // the key or a channel of it (temperature_l1, power_2)
                if (zcl_attr_key_channel(e.name, s.key) >= 0 && unit_in(s.units, e.unit)) {
                    doc["device_class"] = s.device_class;
                    sc = s.state_class;
                    break;
                }
            }
            doc["state_class"] = sc;
            return finish(doc, "sensor", e.name);
        }
        if (e.is("enum")) {
            if (set && e.has_values()) {
                options(doc["options"].to<JsonArray>(), e);
                return finish(doc, "select", e.name);
            }
            // Button and remote presses: an event fires on every press, where
            // a sensor would miss two "single" in a row. ha_bridge publishes
            // this key without retain so HA does not replay the last press.
            if (strcmp(e.name, "action") == 0 && e.has_values()) {
                options(doc["event_types"].to<JsonArray>(), e);
                doc["value_template"] = "{\"event_type\":\"{{ value }}\"}";
                finish(doc, "event", e.name);
                return triggers(e);
            }
            return finish(doc, "sensor", e.name);
        }
        if (e.is("text")) return finish(doc, set ? "text" : "sensor", e.name);
    }

    // The hub's timers for one on/off gang, which the device's own exposes do not list (the hub keeps them):
    // numbers to start one (`on_for`, `on_in`, `off_in`: minutes, 0 cancels; commands only) and the times they
    // fire (`on_at`, `off_at`: a timestamp, "" or "unknown" otherwise). `gang` is "state" or "state_<label>";
    // the keys carry the same suffix (`on_for`, `on_for_l2`). The state topics are per key, like every entity's.
    void timers(const char* gang) {
        if (strncmp(gang, "state", 5) != 0 || (gang[5] != '\0' && gang[5] != '_')) return;
        const char* suffix = gang + 5;   // "" or "_<label>"
        static constexpr struct { const char* prefix; bool number; } kTimers[] = {
            {"on_for", true}, {"on_in", true}, {"off_in", true}, {"on_at", false}, {"off_at", false}};
        for (const auto& t : kTimers) {
            char key[ATTR_KEY_MAX], label[48], topic[160];
            if (snprintf(key, sizeof(key), "%s%s", t.prefix, suffix) >= static_cast<int>(sizeof(key))) continue;
            humanize(key, label, sizeof(label));
            JsonDocument doc = newdoc();
            base(doc, key, label);
            if (t.number) {
                topic_of(topic, sizeof(topic), key, true);
                doc["command_topic"]        = topic;
                doc["min"]                  = 0;
                doc["max"]                  = 1440;
                doc["step"]                 = 1;
                doc["unit_of_measurement"]  = "min";
                doc["mode"]                 = "box";
                finish(doc, "number", key);
            } else {
                topic_of(topic, sizeof(topic), key, false);
                doc["state_topic"]    = topic;
                doc["device_class"]   = "timestamp";
                doc["value_template"] = "{{ value if value not in ['', 'unknown', None] else None }}";
                finish(doc, "sensor", key);
            }
        }
    }
};

}  // namespace

int build_device(const Device& d, const Context& c, EmitFn emit, void* user, bool* passive_out,
                 const char (*timer_gangs)[ATTR_KEY_MAX], size_t n_timer_gangs, size_t* skipped_out,
                 ArduinoJson::Allocator* alloc) {
    if (passive_out) *passive_out = false;
    if (skipped_out) *skipped_out = 0;
    JsonDocument in = alloc ? JsonDocument(alloc) : JsonDocument();
    if (!d.exposes || deserializeJson(in, d.exposes) || !in.is<JsonArrayConst>()) return -1;
    JsonArrayConst arr = in.as<JsonArrayConst>();

    // 128 x 64 B on the hub (riscv32; double bounds since W6-B2) = 8 KB: past malloc's 4 KB internal threshold
    // (SPIRAM_MALLOC_ALWAYSINTERNAL), so PSRAM -- the 64 it was (3 KB) came out of internal RAM on every publish.
    constexpr size_t kMax = kMaxExposes;
    std::unique_ptr<Expose[]> ex(new (std::nothrow) Expose[kMax]);
    if (!ex) return -1;
    size_t n = 0;
    for (JsonObjectConst o : arr) {
        if (n == kMax) {
            if (skipped_out) ++*skipped_out;
            continue;
        }
        Expose e = read_expose(o);
        if (!e.name || !e.name[0] || !e.type) continue;
        ex[n++] = e;
    }
    auto find = [&](const char* name, const char* type) -> Expose* {
        for (size_t i = 0; i < n; i++)
            if (strcmp(ex[i].name, name) == 0 && ex[i].is(type)) return &ex[i];
        return nullptr;
    };

    auto find_settable = [&](const char* name, const char* type) -> Expose* {
        Expose* e = find(name, type);
        return (e && e->settable()) ? e : nullptr;
    };
    auto find_any = [&](const char* name) -> Expose* {
        for (size_t i = 0; i < n; i++) if (strcmp(ex[i].name, name) == 0) return &ex[i];
        return nullptr;
    };
    auto use = [](Expose* e) { if (e) e->used = true; };

    const bool passive = d.battery_powered || find("battery", "numeric") || find("battery_low", "binary");
    if (passive_out) *passive_out = passive;
    Writer w{d, c, emit, user, 0, alloc};

    // Thermostat: a measured temperature and a writable heating setpoint.
    Expose* lt = find("local_temperature", "numeric");
    Expose* sp = find_settable("current_heating_setpoint", "numeric");
    if (!sp) sp = find_settable("occupied_heating_setpoint", "numeric");
    Expose* fan_mode = find("fan_mode", "enum");
    if (lt && sp) {
        Expose* mode    = find("system_mode", "enum");
        Expose* preset  = find("preset", "enum");
        Expose* running = find("running_state", "enum");
        if (!running) running = find("running_state", "binary");
        Expose* fan = (fan_mode && fan_mode->settable()) ? fan_mode : nullptr;
        w.climate(*lt, *sp, mode, preset, running, fan);
        use(lt); use(sp); use(mode); use(preset); use(running); use(fan);
    }

    // A light and a cover are the device's own (state, position) or one channel's: one entity each, on that channel's
    // keys. `sfx` "" is the device's own, else the channel. A channel is found by structure, its keys pairing on one
    // suffix whatever it is (state_l1 + brightness_l1, state_top + position_top): an endpoint label has any shape.
    char k[64];
    auto key = [&k](const char* base, const char* sfx) -> const char* {
        snprintf(k, sizeof(k), "%s%s%s", base, sfx[0] ? "_" : "", sfx);
        return k;
    };
    auto suffix = [](const Expose& e, const char* base) -> const char* {   // `base_<s>`'s s, else null
        const size_t len = strlen(base);
        return strncmp(e.name, base, len) == 0 && e.name[len] == '_' && e.name[len + 1] ? e.name + len + 1 : nullptr;
    };

    // state + brightness (+ color_temp), all writable, is a dimmable light. A brightness or state with a category
    // (config, diagnostic) is a setting, not a lamp's: Slacky OS_Thermostat pairs a relay's state_1 with its display's
    // brightness_1. Colour: the device's own light only.
    auto light_of = [&](const char* sfx) {
        Expose* st = find(key("state", sfx), "binary");
        Expose* br = find(key("brightness", sfx), "numeric");
        if (!(st && br && st->settable() && br->settable()) || st->category || br->category) return;
        Expose* ct  = find_settable(key("color_temp", sfx), "numeric");
        Expose *cx = nullptr, *cy = nullptr, *cxy = nullptr, *hue = nullptr, *sat = nullptr, *chs = nullptr;
        if (!sfx[0]) {
            cx  = find_settable("color_x", "numeric");
            cy  = find_settable("color_y", "numeric");
            cxy = find_any("color_xy");
            hue = find_settable("hue", "numeric");
            sat = find_settable("saturation", "numeric");
            chs = find_any("color_hs");
        }
        const bool xy = (cx && cy) || cxy;
        const bool hs = (hue && sat) || chs;
        w.light(*st, *br, ct, xy, hs, key("light", sfx));
        use(st); use(br); use(ct);
        if (xy) { use(cx); use(cy); use(cxy); }
        if (hs) { use(hue); use(sat); use(chs); }
    };
    light_of("");
    for (size_t i = 0; i < n; i++)
        if (const char* s = suffix(ex[i], "state"); s && !ex[i].used && ex[i].is("binary")) light_of(s);

    // Cover: a writable position, and/or a state enum spoken in OPEN / CLOSE. A channel's state in those words anchors
    // it whatever its suffix; a channel's position alone only with zcl_attr_key_channel's suffix (position_l1), as a
    // setting may start with position too.
    auto cover_of = [&](const char* sfx) {
        Expose* pos = find_settable(key("position", sfx), "numeric");
        Expose* cs  = find(key("state", sfx), "enum");
        if (cs && !(cs->has_value("OPEN") && cs->has_value("CLOSE"))) cs = nullptr;
        if (pos && pos->used) pos = nullptr;   // a channel is met by its position and by its state: one cover
        if (cs && cs->used) cs = nullptr;
        if (!pos && !cs) return;
        Expose* tilt = find_settable(key("tilt", sfx), "numeric");
        w.cover(pos, cs, tilt, key("cover", sfx));
        use(pos); use(cs); use(tilt);
    };
    cover_of("");
    for (size_t i = 0; i < n; i++) {
        if (ex[i].used) continue;
        if (const char* s = suffix(ex[i], "state"); s && ex[i].is("enum") && ex[i].has_value("OPEN") && ex[i].has_value("CLOSE"))
            cover_of(s);
        else if (const char* p = suffix(ex[i], "position"); p && zcl_attr_key_channel(ex[i].name, "position") > 0) cover_of(p);
    }

    if (Expose* lk = find_settable("lock_state", "binary")) {
        w.lock(*lk);
        use(lk);
    } else if (Expose* ls = find("lock_state", "enum")) {
        Expose* cmd = find_settable("state", "enum");
        if (ls->publishes() && cmd && cmd->has_value("LOCK") && cmd->has_value("UNLOCK")) {
            w.lock_worded(*cmd, *ls);
            use(ls); use(cmd);
        }
    }

    // Fan, unless the fan speed already belongs to a thermostat above.
    if (!(fan_mode && fan_mode->used)) {
        Expose* power = find_settable("fan_state", "binary");
        if (!power) power = find_settable("fan_mode", "binary");
        Expose* modes = (fan_mode && fan_mode->settable() && fan_mode->has_values()) ? fan_mode : nullptr;
        if (power || (modes && modes->has_value("off"))) {
            w.fan(power, modes);
            use(power); use(modes);
        }
    }

    for (size_t i = 0; i < n; i++) {
        // Write-only exposes (identify, effect triggers) have no state to show;
        // they stay on the web UI's Commands tab.
        if (ex[i].used || !ex[i].publishes()) continue;
        w.one(ex[i]);
    }
    // After the exposes, so the expose cap (kMaxExposes) never takes a timer entity.
    if (timer_gangs) for (size_t i = 0; i < n_timer_gangs; i++) w.timers(timer_gangs[i]);
    return w.count;
}

void build_bridge(const Context& c, const char* fw_version, const char* model,
                  EmitFn emit, void* user) {
    JsonDocument doc;
    char buf[96];
    doc["name"] = "Connection";
    snprintf(buf, sizeof(buf), "zhac_bridge_%s_connection", c.bridge_id);
    doc["unique_id"] = buf;
    snprintf(buf, sizeof(buf), "%s/availability", c.root);
    doc["state_topic"] = buf;
    doc["payload_on"] = "online";
    doc["payload_off"] = "offline";
    doc["device_class"] = "connectivity";
    doc["entity_category"] = "diagnostic";
    JsonObject dev = doc["device"].to<JsonObject>();
    snprintf(buf, sizeof(buf), "zhac_bridge_%s", c.bridge_id);
    dev["identifiers"].to<JsonArray>().add(buf);
    if (strcmp(c.bridge_id, "zhac") == 0) dev["name"] = "ZHAC hub";
    else { snprintf(buf, sizeof(buf), "ZHAC hub %s", c.bridge_id); dev["name"] = buf; }
    dev["manufacturer"] = "ZHAC";
    if (model && model[0]) dev["model"] = model;
    if (fw_version && fw_version[0]) dev["sw_version"] = fw_version;
    JsonObject org = doc["origin"].to<JsonObject>();
    org["name"] = "ZHAC";
    org["support_url"] = kSupportUrl;

    char topic[160];
    snprintf(topic, sizeof(topic), "%s/binary_sensor/zhac_bridge_%s_connection/config",
             c.prefix, c.bridge_id);
    char payload[kPayloadCap];
    const size_t n = serializeJson(doc, payload, sizeof(payload));
    if (n > 0 && n < sizeof(payload)) emit("binary_sensor", topic, payload, user);
}

void bridge_id(char* out, size_t cap, const char* root) {
    if (!cap) return;
    size_t i = 0;
    for (; root && root[i] && i + 1 < cap; i++) {
        const char ch = root[i];
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        out[i] = ok ? ch : '_';
    }
    out[i] = '\0';
}

void build_bridge_metrics(const Context& c, EmitFn emit, void* user) {
    struct Sensor { const char* key; const char* name; const char* unit; const char* device_class; const char* icon; };
    static constexpr Sensor kSensors[] = {
        {"uptime",       "Uptime",            "s",     "duration",  nullptr},
        {"cpu_c0",       "CPU core 0",        "%",     nullptr,     "mdi:cpu-32-bit"},
        {"cpu_c1",       "CPU core 1",        "%",     nullptr,     "mdi:cpu-32-bit"},
        {"int_free",     "Internal RAM free", "B",     "data_size", nullptr},
        {"psram_free",   "PSRAM free",        "B",     "data_size", nullptr},
        {"device_count", "Devices",           nullptr, nullptr,     "mdi:zigbee"},
    };
    for (const Sensor& s : kSensors) {
        JsonDocument doc;
        char buf[96];   // char[], so each assignment below is copied
        doc["name"] = s.name;
        snprintf(buf, sizeof(buf), "zhac_bridge_%s_%s", c.bridge_id, s.key);
        doc["unique_id"] = buf;
        snprintf(buf, sizeof(buf), "%s/bridge/metrics", c.root);
        doc["state_topic"] = buf;
        snprintf(buf, sizeof(buf), "{{ value_json.%s }}", s.key);
        doc["value_template"] = buf;
        if (s.unit) doc["unit_of_measurement"] = s.unit;
        if (s.device_class) doc["device_class"] = s.device_class;
        // Uptime only ever climbs; long-term statistics of it are noise.
        if (strcmp(s.key, "uptime") != 0) doc["state_class"] = "measurement";
        if (s.icon) doc["icon"] = s.icon;
        doc["entity_category"] = "diagnostic";
        snprintf(buf, sizeof(buf), "%s/availability", c.root);
        doc["availability_topic"] = buf;
        // Identifiers alone attach the sensor to the device build_bridge
        // describes; its name, model and version stay in one place.
        snprintf(buf, sizeof(buf), "zhac_bridge_%s", c.bridge_id);
        doc["device"]["identifiers"].to<JsonArray>().add(buf);
        JsonObject org = doc["origin"].to<JsonObject>();
        org["name"] = "ZHAC";
        org["support_url"] = kSupportUrl;

        char topic[160];
        snprintf(topic, sizeof(topic), "%s/sensor/zhac_bridge_%s_%s/config", c.prefix, c.bridge_id, s.key);
        char payload[768];   // ~500 B with a 31-character root; not kPayloadCap: the caller's stack is small
        const size_t n = serializeJson(doc, payload, sizeof(payload));
        if (n > 0 && n < sizeof(payload)) emit("sensor", topic, payload, user);
    }
}

int state_topic(char* out, size_t cap, const char* root, uint64_t ieee, const char* key) {
    const int n = snprintf(out, cap, "%s/devices/%016" PRIX64 "/%s", root, ieee, key);
    return (n < 0 || static_cast<size_t>(n) >= cap) ? -1 : n;
}

int device_availability_topic(char* out, size_t cap, const char* root, uint64_t ieee) {
    const int n = snprintf(out, cap, "%s/devices/%016" PRIX64 "/availability", root, ieee);
    return (n < 0 || static_cast<size_t>(n) >= cap) ? -1 : n;
}

int config_topic(char* out, size_t cap, const char* prefix, const char* component,
                 uint64_t ieee, const char* key) {
    const int n = snprintf(out, cap, "%s/%s/zhac_%016" PRIx64 "_%s/config",
                           prefix, component, ieee, key);
    return (n < 0 || static_cast<size_t>(n) >= cap) ? -1 : n;
}

namespace {

template <class Fn> void each_line(const char* list, Fn fn) {   // fn(line, length without the '\n')
    for (const char* p = list; *p;) {
        const char* nl = strchr(p, '\n');
        const size_t n = nl ? static_cast<size_t>(nl - p) : strlen(p);
        fn(p, n);
        if (!nl) break;
        p = nl + 1;
    }
}

template <class Fn> void each_property(const char* exposes_json, Fn fn) {   // fn(key) for every key the exposes name
    static constexpr char kProp[] = "\"name\":\"";   // the hub's exposes name each key so (zhac_adapter)
    for (const char* p = exposes_json ? strstr(exposes_json, kProp) : nullptr; p; p = strstr(p, kProp)) {
        p += sizeof(kProp) - 1;
        const char* end = strchr(p, '"');
        if (!end) break;
        char key[ATTR_KEY_MAX];
        const size_t len = static_cast<size_t>(end - p);
        if (len < sizeof(key)) {
            memcpy(key, p, len);
            key[len] = '\0';
            fn(key);
        }
        p = end;
    }
}

// ponytail: linear scans, a few hundred lines a device at most; a sorted list if one ever holds thousands.
bool list_has(const char* list, const char* line, size_t n) {
    bool found = false;
    each_line(list, [&](const char* l, size_t len) { found = found || (len == n && memcmp(l, line, n) == 0); });
    return found;
}

bool list_put(char* list, size_t cap, const char* line, size_t n) {
    if (list_has(list, line, n)) return true;
    const size_t len = strlen(list);
    if (len + n + 2 > cap) return false;
    memcpy(list + len, line, n);
    list[len + n]     = '\n';
    list[len + n + 1] = '\0';
    return true;
}

}  // namespace

bool list_add(char* list, size_t cap, const char* topic) {
    const char* comp = strchr(topic, '/');                   // <prefix>/<component>/zhac_<16 hex>_<key>/config
    const char* obj  = comp ? strchr(comp + 1, '/') : nullptr;
    const size_t tl  = strlen(topic);
    if (!obj || tl < 7 || strcmp(topic + tl - 7, "/config") != 0) return false;
    comp++;
    obj++;
    const char* end = topic + tl - 7;
    if (end - obj <= 22 || strncmp(obj, "zhac_", 5) != 0 || obj[21] != '_') return false;
    char line[160];
    const int n = snprintf(line, sizeof(line), "%.*s/%.*s", static_cast<int>(obj - 1 - comp), comp,
                           static_cast<int>(end - obj - 22), obj + 22);
    return n > 0 && static_cast<size_t>(n) < sizeof(line) && list_put(list, cap, line, n);
}

int list_topic(char* out, size_t cap, const char* prefix, uint64_t ieee, const char* line) {
    const char* nl    = strchr(line, '\n');
    const char* end   = nl ? nl : line + strlen(line);
    const char* slash = static_cast<const char*>(memchr(line, '/', end - line));
    if (!slash || slash == line || slash + 1 == end) return -1;
    const int n = snprintf(out, cap, "%s/%.*s/zhac_%016" PRIx64 "_%.*s/config", prefix,
                           static_cast<int>(slash - line), line, ieee, static_cast<int>(end - slash - 1), slash + 1);
    return (n < 0 || static_cast<size_t>(n) >= cap) ? -1 : n;
}

void list_add_value(char* list, size_t cap, const char* key) {
    if (!state_retained(key)) return;
    char line[ATTR_KEY_MAX + 1];
    const int n = snprintf(line, sizeof(line), "/%s", key);
    if (n < 2 || static_cast<size_t>(n) >= sizeof(line)) return;
    bool found = false;
    each_line(list, [&](const char* l, size_t len) {
        const char* slash = static_cast<const char*>(memchr(l, '/', len));
        found = found || (slash && len - (slash - l) == static_cast<size_t>(n) && memcmp(slash, line, n) == 0);
    });
    if (!found) list_put(list, cap, line, n);
}

void list_add_values(char* list, size_t cap, const char* exposes_json) {
    each_property(exposes_json, [&](const char* key) { list_add_value(list, cap, key); });
}

void list_keep_values(char* list, size_t cap, const char* before) {
    each_line(before, [&](const char* l, size_t n) {
        char key[ATTR_KEY_MAX];
        if (n < 2 || l[0] != '/' || n > sizeof(key)) return;
        memcpy(key, l + 1, n - 1);
        key[n - 1] = '\0';
        list_add_value(list, cap, key);
    });
}

int list_value_topic(char* out, size_t cap, const char* root, uint64_t ieee, const char* line) {
    const char* nl    = strchr(line, '\n');
    const char* end   = nl ? nl : line + strlen(line);
    const char* slash = static_cast<const char*>(memchr(line, '/', end - line));
    if (!slash || slash + 1 == end || strncmp(line, "device_automation/", 18) == 0) return -1;
    const int n = snprintf(out, cap, "%s/devices/%016" PRIX64 "/%.*s", root, ieee,
                           static_cast<int>(end - slash - 1), slash + 1);
    return (n < 0 || static_cast<size_t>(n) >= cap) ? -1 : n;
}

bool list_stale(const char* before, const char* now, char* out, size_t cap) {
    out[0] = '\0';
    bool ok = true;
    each_line(before, [&](const char* l, size_t n) {
        if (n && !list_has(now, l, n)) ok = list_put(out, cap, l, n) && ok;
    });
    return ok;
}

bool list_retired(const char* now, char* out, size_t cap) {
    out[0] = '\0';
    bool ok = true;
    each_line(now, [&](const char* l, size_t n) {
        const char* slash = static_cast<const char*>(memchr(l, '/', n));
        char comp[24], key[128];
        if (!slash || slash == l) return;   // "/<key>": a value, no config
        const size_t cl = static_cast<size_t>(slash - l), kl = n - cl - 1;
        if (cl >= sizeof(comp) || kl >= sizeof(key)) return;
        memcpy(comp, l, cl);
        comp[cl] = '\0';
        memcpy(key, slash + 1, kl);
        key[kl] = '\0';
        auto retire = [&](const char* c, const char* base, const char* sfx) {
            char line[160];
            const int m = snprintf(line, sizeof(line), "%s/%s%s", c, base, sfx);
            if (m > 0 && static_cast<size_t>(m) < sizeof(line) && !list_has(now, line, m))
                ok = list_put(out, cap, line, m) && ok;
        };
        if (strcmp(comp, "light") == 0 && strncmp(key, "light_", 6) == 0) {
            retire("switch", "state", key + 5);
            retire("number", "brightness", key + 5);
            retire("number", "color_temp", key + 5);
        }
        if (strcmp(comp, "cover") == 0 && strncmp(key, "cover_", 6) == 0) {
            retire("number", "position", key + 5);
            retire("select", "state", key + 5);
            retire("sensor", "state", key + 5);
            retire("number", "tilt", key + 5);
        }
        for (const char* u = strchr(key, '_'); u; u = strchr(u + 1, '_')) {
            char base[sizeof(key)];
            memcpy(base, key, u - key);
            base[u - key] = '\0';
            if (u > key && zcl_attr_key_channel(key, base) >= 0) retire(comp, base, "");
        }
    });
    return ok;
}

bool parse_command_topic(const char* topic, size_t len, const char* root,
                         uint64_t* ieee, char* key, size_t key_cap) {
    const size_t rlen = strlen(root);
    static constexpr char kDev[] = "/devices/";
    static constexpr char kSet[] = "/set";
    const size_t dlen = sizeof(kDev) - 1, slen = sizeof(kSet) - 1;
    // root + "/devices/" + 16 hex + "/" + key(>=1) + "/set", or root + "/devices/" + 16 hex + "/set" (a set
    // message of several keys, z2m's device topic: key "")
    if (len < rlen + dlen + 16 + slen) return false;
    if (strncmp(topic, root, rlen) != 0 || strncmp(topic + rlen, kDev, dlen) != 0) return false;
    if (strncmp(topic + len - slen, kSet, slen) != 0) return false;
    const char* hex = topic + rlen + dlen;
    uint64_t v = 0;
    for (int i = 0; i < 16; i++) {
        const char ch = hex[i];
        int nib;
        if (ch >= '0' && ch <= '9')      nib = ch - '0';
        else if (ch >= 'a' && ch <= 'f') nib = ch - 'a' + 10;
        else if (ch >= 'A' && ch <= 'F') nib = ch - 'A' + 10;
        else return false;
        v = (v << 4) | static_cast<uint64_t>(nib);
    }
    if (hex[16] != '/') return false;
    if (topic + len - slen == hex + 16) {   // the device's own set topic
        if (key_cap == 0) return false;
        key[0] = '\0';
        *ieee = v;
        return v != 0;
    }
    if (len < rlen + dlen + 16 + 1 + 1 + slen) return false;
    const char* k = hex + 17;
    const size_t klen = static_cast<size_t>(topic + len - slen - k);
    if (klen == 0 || klen >= key_cap) return false;
    for (size_t i = 0; i < klen; i++) {
        const char ch = k[i];
        if (!(islower(static_cast<unsigned char>(ch)) || isdigit(static_cast<unsigned char>(ch)) || ch == '_'))
            return false;                 // also rejects a nested '/'
    }
    memcpy(key, k, klen);
    key[klen] = '\0';
    *ieee = v;
    return v != 0;
}

bool command_value_json(const char* payload, size_t len, char* out, size_t cap) {
    while (len && isspace(static_cast<unsigned char>(payload[0]))) { payload++; len--; }
    while (len && isspace(static_cast<unsigned char>(payload[len - 1]))) len--;
    // A plain decimal number: pass through, dropping an all-zero fraction so
    // "21.0" reaches the integer-only attribute setters as 21.
    size_t i = (len && payload[0] == '-') ? 1 : 0;
    size_t digits = 0, dot = 0, frac_nonzero = 0;
    bool numeric = len > i;
    for (; i < len && numeric; i++) {
        const char ch = payload[i];
        if (isdigit(static_cast<unsigned char>(ch))) { digits++; if (dot && ch != '0') frac_nonzero++; }
        else if (ch == '.' && !dot) dot = i;
        else numeric = false;
    }
    if (numeric && digits) {
        const size_t keep = (dot && !frac_nonzero) ? dot : len;
        if (keep + 1 > cap) return false;
        memcpy(out, payload, keep);
        out[keep] = '\0';
        return true;
    }
    if ((len == 4 && strncmp(payload, "true", 4) == 0) ||
        (len == 5 && strncmp(payload, "false", 5) == 0)) {
        if (len + 1 > cap) return false;
        memcpy(out, payload, len);
        out[len] = '\0';
        return true;
    }
    size_t o = 0;                          // anything else is a string
    if (cap < 3) return false;
    out[o++] = '"';
    for (size_t j = 0; j < len; j++) {
        const unsigned char ch = static_cast<unsigned char>(payload[j]);
        if (ch < 0x20) continue;
        if (ch == '"' || ch == '\\') { if (o + 2 >= cap) return false; out[o++] = '\\'; }
        if (o + 2 >= cap) return false;
        out[o++] = static_cast<char>(ch);
    }
    out[o++] = '"';
    out[o] = '\0';
    return true;
}

bool state_retained(const char* key) {
    return key && !zcl_attr_key_is_action(key) && !zcl_attr_key_is_secret(key);
}

bool state_cleared_after(const char* key) {
    return key && strcmp(key, "notificationComplete") == 0;
}

size_t secret_properties(const char* exposes_json, void (*fn)(const char* key, void* ctx), void* ctx) {
    size_t n = 0;
    each_property(exposes_json, [&](const char* key) {
        if (!zcl_attr_key_is_secret(key)) return;
        ++n;
        if (fn) fn(key, ctx);
    });
    return n;
}

bool names_secret(const char* exposes_json) {
    return secret_properties(exposes_json, nullptr, nullptr) > 0;
}

bool state_payload(const char* value_json, char* out, size_t cap) {
    if (!value_json || cap < 2) return false;
    JsonDocument doc;
    if (deserializeJson(doc, value_json) || doc.isNull()) return false;
    if (doc.is<bool>()) {
        out[0] = doc.as<bool>() ? '1' : '0';
        out[1] = '\0';
        return true;
    }
    if (doc.is<const char*>()) {
        const char* s = doc.as<const char*>();
        const size_t n = strlen(s);
        if (n + 1 > cap) return false;
        memcpy(out, s, n + 1);
        return true;
    }
    if (doc.is<JsonObjectConst>() || doc.is<JsonArrayConst>()) return false;
    const size_t n = strlen(value_json);    // a number: keep the caller's text
    if (n + 1 > cap) return false;
    memcpy(out, value_json, n + 1);
    return true;
}

int x100_to_json(char* out, size_t cap, int32_t v) {
    const bool neg = v < 0;
    const uint32_t a = neg ? static_cast<uint32_t>(-(int64_t)v) : static_cast<uint32_t>(v);
    const uint32_t whole = a / 100, frac = a % 100;
    int n;
    if (frac == 0)           n = snprintf(out, cap, "%s%lu", neg ? "-" : "", (unsigned long)whole);
    else if (frac % 10 == 0) n = snprintf(out, cap, "%s%lu.%lu", neg ? "-" : "", (unsigned long)whole, (unsigned long)(frac / 10));
    else                     n = snprintf(out, cap, "%s%lu.%02lu", neg ? "-" : "", (unsigned long)whole, (unsigned long)frac);
    return (n < 0 || static_cast<size_t>(n) >= cap) ? -1 : n;
}

}  // namespace ha
