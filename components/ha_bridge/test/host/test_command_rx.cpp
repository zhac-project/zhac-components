// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// ha_bridge_on_mqtt_rx(), cut out of ha_bridge.cpp at build time (CMakeLists.txt): a `/set` command
// reaches the device whether Home Assistant discovery is on or off (research 2026-11-18 A12).
// The queue and the root topic are fakes; the topic and value parsing are the real ha_discovery.
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <strings.h>
#include <string>

#include "ha_discovery.h"

// The reject log of handle_command (W6-T7b5 review C1), formatted so the test can read it back.
static std::string g_log;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-security"
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
template <class... A> static void log_sink(const char*, const char* fmt, A&&... a) {
    char line[512];
    std::snprintf(line, sizeof(line), fmt, a...);
    g_log += line;
    g_log += '\n';
}
#pragma GCC diagnostic pop
#define ESP_LOGW(tag, ...) log_sink(tag, __VA_ARGS__)
static const char* TAG = "ha_bridge";
enum class Op : uint8_t { RepublishAll, Device, Removed, Command, RetractAll };
static bool        s_enabled = false;
static int         g_posted  = 0;
static std::string g_key, g_value;
static uint64_t    g_ieee = 0;
static bool post(Op op, uint64_t ieee = 0, const char* key = nullptr, const char* value = nullptr) {
    if (op != Op::Command) return false;
    g_posted++;
    g_ieee  = ieee;
    g_key   = key ? key : "";
    g_value = value ? value : "";
    return true;
}
static const char* mqtt_gw_get_root_topic() { return "zhac"; }
// handle_command's neighbours: the queued message and the platform's set (refuses everything here).
#include "ha_bridge.h"
struct Msg {
    Op       op;
    uint64_t ieee;
    char     key[ATTR_KEY_MAX];
    char     value[2 * ATTR_STR_MAX + 8];
    char*    big;
};
static bool refuse_set(uint64_t, const char*, const char*) { return false; }
static HaBridgePlatform g_plat{};
static const HaBridgePlatform* s_plat = nullptr;
#include <cstdlib>
[[maybe_unused]] static void* ext_alloc(size_t n) { return std::malloc(n); }
[[maybe_unused]] static void heap_caps_free(void* p) { std::free(p); }
static constexpr size_t kValueJsonCap = 2 * ATTR_STR_MAX + 8;   // as ha_bridge.cpp

#include "on_mqtt_rx.inc"

static int g_fail = 0;
static void expect(const char* what, bool ok) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_fail++;
}
static bool rx(const char* topic, const char* data) {
    g_posted = 0;
    g_ieee   = 0;
    g_key.clear();
    return ha_bridge_on_mqtt_rx(topic, (int)std::strlen(topic), data, (int)std::strlen(data));
}

int main() {
    const char* set = "zhac/devices/00158D0007A1B2C3/state/set";
    s_enabled = true;
    expect("discovery on: a /set command is taken", rx(set, "ON") && g_posted == 1);
    expect("a state topic is not a command", !rx("zhac/devices/00158D0007A1B2C3/state", "ON") && g_posted == 0);
    expect("another root's command is not ours", !rx("other/devices/00158D0007A1B2C3/state/set", "ON") && g_posted == 0);
    s_enabled = false;
    expect("discovery off: a /set command is taken too", rx(set, "ON"));
    expect("  and queued for that device and key", g_posted == 1 && g_ieee == 0x00158D0007A1B2C3ULL && g_key == "state");
    // z2m parity: any z2m key (47 characters at most) and a text value of up to 95 bytes.
    const std::string text(90, 'x');
    expect("a 47-character key and a 90-byte text are taken whole",
           rx("zhac/devices/00158D0007A1B2C3/allow_the_use_of_an_external_temperature_sensor/set", text.c_str()) &&
               g_key == "allow_the_use_of_an_external_temperature_sensor" && g_value == "\"" + text + "\"");
    // C10: an object value (z2m composite writes, Ubisys LD6 configure_device_setup) of up to ZHAC_TEXT_MAX - 1
    // bytes reaches the device whole, as its JSON text; a longer payload is dropped, never cut.
    std::string obj = "{\"input_configurations\":[" + std::string(600, '0') + "]}";
    std::string quoted = "\"";
    for (char c : obj) { if (c == '"') quoted += '\\'; quoted += c; }
    quoted += "\"";
    expect("a 630-byte object is taken whole as its JSON text",
           rx("zhac/devices/00158D0007A1B2C3/configure_device_setup/set", obj.c_str()) && g_posted == 1 &&
               g_value == quoted);
    // Fix round 1 (I2): the converter never gets more than ZHAC_TEXT_MAX - 1 bytes: a payload of ZHAC_TEXT_MAX is
    // dropped (an object would reach it as a string of that length), 1023 bytes are taken.
    const std::string over(ZHAC_TEXT_MAX, 'h'), max(ZHAC_TEXT_MAX - 1, 'h');
    expect("a payload of ZHAC_TEXT_MAX bytes is ours but dropped", rx(set, over.c_str()) && g_posted == 0);
    expect("  1023 bytes are taken", rx(set, max.c_str()) && g_posted == 1 && g_value == "\"" + max + "\"");
    // W6-T2: <root>/devices/<IEEE>/set with an object is ONE set message: the object goes on as it came, no key.
    const char* dev = "zhac/devices/00158D0007A1B2C3/set";
    expect("a device set message (object) is queued whole, with no key",
           rx(dev, " {\"gradient\":[\"#ff0000\"],\"gradient_style\":\"linear\"} ") && g_posted == 1 &&
               g_key.empty() && g_value == "{\"gradient\":[\"#ff0000\"],\"gradient_style\":\"linear\"}");
    // Fix round 1 (review M6): z2m maps a plain state word on the device topic to {"state": word}.
    expect("  a plain ON is {\"state\":\"ON\"}", rx(dev, "ON") && g_posted == 1 && g_key.empty() &&
                                                    g_value == "{\"state\":\"ON\"}");
    expect("  toggle in lower case too", rx(dev, " toggle\n") && g_posted == 1 && g_value == "{\"state\":\"toggle\"}");
    expect("  anything else but an object is ours but dropped", rx(dev, "21") && g_posted == 0);
    // W6-T7b5 review C1: a rejected command on a secret key (a lock PIN, an admin code) logs "<hidden>", never the
    // digits; another key's value is shown.
    g_plat.set_attr = refuse_set;
    s_plat = &g_plat;
    bool all = true;
    for (const char* key : {"pin_code", "action_code", "unlock_door", "unlock_door_with_timeout", "ephemeral_pin_code",
                            "admin_code", "last_added_user_code"}) {
        Msg m{};
        m.op = Op::Command;
        m.ieee = 0x00158D0007A1B2C3ULL;
        std::snprintf(m.key, sizeof(m.key), "%s", key);
        std::snprintf(m.value, sizeof(m.value), "\"482915\"");
        g_log.clear();
        handle_command(m);
        const bool ok = g_log.find("<hidden>") != std::string::npos && g_log.find("482915") == std::string::npos;
        if (!ok) std::printf("  %s: %s", key, g_log.c_str());
        all = all && ok;
    }
    expect("a rejected command on a secret key logs <hidden>, never the PIN", all);
    {
        Msg m{};
        m.op = Op::Command;
        std::snprintf(m.key, sizeof(m.key), "%s", "power_on_behavior");
        std::snprintf(m.value, sizeof(m.value), "\"482915\"");
        g_log.clear();
        handle_command(m);
        expect("  another key's rejected value is shown", g_log.find("482915") != std::string::npos);
    }
    // Fix round 2 (I1): a whole-object set (<root>/devices/<IEEE>/set) is queued with no key; refused, its object is
    // never logged, whatever it holds.
    for (const char* obj : {R"({"unlock_door":"482915"})",
                            R"({"pin_code":{"user":1,"user_type":"unrestricted","user_enabled":true,"pin_code":482915}})"}) {
        Msg m{};
        m.op = Op::Command;
        std::snprintf(m.value, sizeof(m.value), "%s", obj);
        g_log.clear();
        handle_command(m);
        expect("a rejected whole-object set logs <message>, never its values",
               g_log.find("<message>") != std::string::npos && g_log.find("482915") == std::string::npos);
    }
    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "passed", g_fail);
    return g_fail;
}
