// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// publish_attrs() and its JSON allocator, cut out of ha_bridge.cpp at build time (CMakeLists.txt). A 255-key
// device's attrs parse to about 40 KB of ArduinoJson nodes: that document must live in PSRAM (on the S31 every
// default allocation up to 4 KB comes from internal RAM), and a parse that runs out of memory publishes nothing.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>   // malloc_usable_size
#include <string>
#include <vector>

#include "ArduinoJson.h"
#include "ha_discovery.h"   // ha::state_cleared_after
#include "zcl_attribute.h"

#define MALLOC_CAP_8BIT   (1u << 2)
#define MALLOC_CAP_SPIRAM (1u << 10)
static int  g_psram_calls = 0;      // heap_caps calls asking for PSRAM
static int  g_other_calls = 0;      // heap_caps calls asking for anything else
static int  g_fail_after  = -1;     // fail every PSRAM call after this many (-1: never)
static long g_live        = 0;      // blocks allocated and not freed
static bool take(uint32_t caps) {
    if (!(caps & MALLOC_CAP_SPIRAM)) { g_other_calls++; return true; }
    g_psram_calls++;
    return g_fail_after < 0 || g_psram_calls <= g_fail_after;
}
void* heap_caps_malloc(size_t n, uint32_t caps) {
    if (!take(caps)) return nullptr;
    void* p = std::malloc(n);
    if (p) g_live++;
    return p;
}
void* heap_caps_realloc(void* p, size_t n, uint32_t caps) {
    // Shrinking stays in place and never fails (IDF's TLSF; ArduinoJson relies on it).
    if (!take(caps) && !(p && n <= malloc_usable_size(p))) return nullptr;
    void* q = std::realloc(p, n);
    if (q && !p) g_live++;
    return q;
}
void heap_caps_free(void* p) {
    if (p) g_live--;
    std::free(p);
}

#define ESP_LOGW(tag, ...) ((void)(tag))
[[maybe_unused]] static const char* TAG = "ha_bridge";
static constexpr size_t kValueJsonCap = 2 * ATTR_STR_MAX + 8;   // as ha_bridge.cpp
static std::vector<std::pair<std::string, std::string>> g_pub;
static size_t g_room = SIZE_MAX;   // values the MQTT queue takes
static bool publish_value(uint64_t, const char* key, const char* value_json, bool wait) {
    if (!wait || g_pub.size() >= g_room) return false;
    g_pub.emplace_back(key, value_json);
    return true;
}
struct Published { volatile bool live, resend; };
static Published  g_slot{};
static Published* slot_for(uint64_t, bool) { return &g_slot; }

struct Collect { char list[256]; };   // the keys for the device's list

#include "publish_attrs.inc"

static int g_fail = 0;
static void expect(const char* what, bool ok) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_fail++;
}

// A device at the shadow's limits: 255 keys of 47 characters, every value a 95-byte text.
static std::string big_device() {
    std::string j = "{";
    for (int i = 0; i < 255; i++) {
        char key[ATTR_KEY_MAX];
        std::snprintf(key, sizeof(key), "k%03d_%s", i, std::string(ATTR_KEY_MAX - 1 - 5, 'a').c_str());
        if (i) j += ",";
        j += "\"" + std::string(key) + "\":\"" + std::string(ATTR_STR_MAX - 1, 'v') + "\"";
    }
    return j + ",\"_internal\":1}";
}

static Collect g_col;
static void run(const std::string& attrs, int fail_after) {
    g_col.list[0] = '\0';
    g_pub.clear();
    g_psram_calls = g_other_calls = 0;
    g_fail_after  = fail_after;
    publish_attrs(0x00158D0007A1B2C3ULL, attrs.c_str(), &g_col);
    g_fail_after = -1;
}

int main() {
    const std::string big = big_device();

    run(big, -1);
    expect("a 255-key device: every key is published", g_pub.size() == 255);
    expect("  with its 47-character key and 95-byte text whole",
           g_pub.size() == 255 && g_pub[254].first.size() == ATTR_KEY_MAX - 1 &&
               g_pub[254].second == "\"" + std::string(ATTR_STR_MAX - 1, 'v') + "\"");
    expect("  the parsed document lives in PSRAM", g_psram_calls > 0 && g_other_calls == 0);
    expect("  and is freed", g_live == 0);

    run(big, 0);
    expect("no PSRAM at all: nothing is published", g_pub.empty());
    expect("  and nothing leaks", g_live == 0);

    run(big, 3);
    expect("PSRAM runs out mid-parse: nothing is published, not the keys parsed so far", g_pub.empty());
    expect("  and nothing leaks", g_live == 0);

    // C10: a long text (a zone list as JSON text, up to 1023 bytes) is published whole, not dropped at a buffer.
    const std::string zones = "[{\\\"zone_id\\\":1}" + std::string(900, 'z') + "]";   // escaped quotes inside
    run("{\"native_zones\":\"" + zones + "\",\"battery\":80}", -1);
    expect("a 900+ byte text value is published whole",
           g_pub.size() == 2 && g_pub[0].first == "native_zones" && g_pub[0].second == "\"" + zones + "\"" &&
               g_live == 0);

    run("{\"temperature\":21.5,\"state\":\"ON\"}", -1);
    expect("a small device still publishes", g_pub.size() == 2 && g_pub[0].second == "21.5");

    // SLS W6-B fix round 1 (I-1): a republish (MQTT reconnect, rejoin, rename, discovery on) never replays the kept
    // notificationComplete: the broker holds the "" that followed it, and the value again would be a new HA event.
    run("{\"notificationComplete\":\"ALL_LEDS\",\"battery\":80}", -1);
    expect("a republish leaves out notificationComplete", g_pub.size() == 1 && g_pub[0].first == "battery");
    // Re-grade by effect: the same for every momentary key (zcl_attr_key_is_momentary): a republish replaying the last
    // `action` fired Home Assistant device triggers / automations without a press. z2m never caches an action.
    run("{\"action\":\"single\",\"action_1\":\"double\",\"click\":\"hold\",\"event\":\"x\",\"scene\":3,"
        "\"temperature\":21.5}", -1);
    expect("a republish sends no momentary key (action, action_1, click, event, scene)",
           g_pub.size() == 1 && g_pub[0].first == "temperature");
    expect("  and the device's list gets the keys that went out", std::string(g_col.list) == "/temperature\n");

    // No room for a value: the rest is not tried (each try waits 2 s), and the device is marked to go again.
    expect("values that all went leave no mark", !g_slot.resend);
    g_room = 1;
    run("{\"temperature\":21.5,\"battery\":80,\"humidity\":40}", -1);
    expect("a value the queue refuses marks the device", g_pub.size() == 1 && g_slot.resend);
    g_room = SIZE_MAX;
    g_slot.resend = false;
    g_slot.live = true;
    run("{\"temperature\":21.5}", -1);
    expect("  as does one that went out live meanwhile", g_pub.size() == 1 && g_slot.resend);

    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "passed", g_fail);
    return g_fail ? 1 : 0;
}
