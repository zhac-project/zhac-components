// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// What the bridge publishes for one state value, and the retained-secret clean-up: publish_value(),
// clear_secret_topic() and clear_secret_state(), cut out of ha_bridge.cpp at build time (CMakeLists.txt), against a
// fake MQTT client and the real ha_discovery.cpp (SLS W6-B6 / B7, fix round 1 m-2).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "ha_discovery.h"
#include "zcl_attribute.h"

struct Pub { std::string topic, payload; bool retain; };
static std::vector<Pub> g_pubs;
static const char* mqtt_gw_get_root_topic() { return "zhac"; }
static bool mqtt_gw_topic_ok(const char*) { return true; }
static bool mqtt_gw_publish(const char* topic, const char* payload, size_t n, int, bool retain) {
    g_pubs.push_back({topic, std::string(payload, n), retain});
    return true;
}
static bool publish(const char* topic, const char* payload, int, bool retain) {
    return mqtt_gw_publish(topic, payload, std::strlen(payload), 0, retain);
}
static void* ext_alloc(size_t n) { return std::malloc(n); }
static void heap_caps_free(void* p) { std::free(p); }
static constexpr size_t kValueJsonCap = 2 * ATTR_STR_MAX + 8;   // as ha_bridge.cpp

#include "publish_value.inc"

static int g_fail = 0;
static void expect(const char* what, bool ok) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_fail++;
}
static bool ends_with(const std::string& s, const std::string& tail) {
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

int main() {
    const uint64_t kIeee = 0x00158D0007A1B2C3ULL;

    // B6: a completion is the value, then "", both retained, on its own state topic (z2m led_effect_complete).
    publish_value(kIeee, "notificationComplete", "\"ALL_LEDS\"", false);
    expect("notificationComplete: the value, then \"\"",
           g_pubs.size() == 2 && g_pubs[0].payload == "ALL_LEDS" && g_pubs[1].payload.empty() &&
               g_pubs[0].topic == g_pubs[1].topic && ends_with(g_pubs[0].topic, "/notificationComplete") &&
               g_pubs[0].retain && g_pubs[1].retain);
    g_pubs.clear();
    publish_value(kIeee, "notificationComplete", "\"\"", false);
    expect("  an empty one is not cleared again", g_pubs.size() == 1 && g_pubs[0].payload.empty());
    g_pubs.clear();
    publish_value(kIeee, "temperature", "21.5", false);
    expect("any other value: once, retained", g_pubs.size() == 1 && g_pubs[0].payload == "21.5" && g_pubs[0].retain);
    g_pubs.clear();
    publish_value(kIeee, "action", "\"single\"", false);
    expect("a press: once, not retained, never cleared", g_pubs.size() == 1 && !g_pubs[0].retain);

    // B7 N2: the clean-up clears every base secret, plus each endpoint's secret the exposes name, retained empty.
    g_pubs.clear();
    clear_secret_state(kIeee, R"([{"type":"text","name":"pin_code_l1","access":2},{"type":"numeric","name":"battery"}])");
    size_t bases = 0;
    for (const char* k : kZclSecretKeys) (void)k, ++bases;
    bool all_empty_retained = true, has_l1 = false, has_pin = false;
    for (const auto& p : g_pubs) {
        all_empty_retained = all_empty_retained && p.payload.empty() && p.retain;
        has_l1 = has_l1 || ends_with(p.topic, "/pin_code_l1");
        has_pin = has_pin || ends_with(p.topic, "/pin_code");
    }
    expect("clean-up: the base secrets and pin_code_l1, each once, empty and retained",
           g_pubs.size() == bases + 1 && all_empty_retained && has_l1 && has_pin);
    g_pubs.clear();
    clear_secret_state(kIeee);
    expect("  without exposes (device removed): the base secrets only", g_pubs.size() == bases);

    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "passed", g_fail);
    return g_fail ? 1 : 0;
}
