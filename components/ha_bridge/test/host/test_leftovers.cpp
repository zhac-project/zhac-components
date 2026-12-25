// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The discovery configs a device's earlier pass published and a later one no longer produces (task C8, z2m parity
// 2026-12-07: renamed keys, recomposed entities): publish_device, the per-device lists it keeps in NVS and device
// removal, cut out of ha_bridge.cpp (see CMakeLists.txt) and run against the real ha_discovery.cpp, a broker and an
// NVS that record what they get.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "ha_bridge.h"
#include "nvs_namespaces.h"

#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag))
static const char* TAG = "ha_bridge";

static int g_fail = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); g_fail++; } } while (0)

// NVS: the blobs of namespace ha_pub on zhac_data, and every write it took.
typedef uint32_t nvs_handle_t;
typedef int      esp_err_t;
enum nvs_open_mode_t { NVS_READONLY, NVS_READWRITE };
constexpr esp_err_t ESP_OK = 0, ESP_FAIL = -1, ESP_ERR_NVS_NOT_FOUND = 0x1102, ESP_ERR_NVS_INVALID_LENGTH = 0x110c;
[[maybe_unused]] static const char* esp_err_to_name(esp_err_t) { return "error"; }
struct nvs_stats_t { size_t used_entries, free_entries, available_entries, total_entries, namespace_count; };
static std::map<std::string, std::string> g_nvs;
static int    g_nvs_writes = 0;
static size_t g_nvs_free   = 900;   // of 1000 entries
static const char* zap_store_data_part() { return "zhac_data"; }
static esp_err_t nvs_open_from_partition(const char* part, const char* ns, nvs_open_mode_t, nvs_handle_t* h) {
    if (std::strcmp(part, "zhac_data") != 0 || std::strcmp(ns, "ha_pub") != 0) return ESP_FAIL;
    *h = 1;
    return ESP_OK;
}
static bool key_ok(const char* key) {
    const bool ok = key && key[0] && std::strlen(key) <= 15;   // NVS keys: 15 characters at most
    CHECK(ok);
    return ok;
}
static esp_err_t nvs_get_blob(nvs_handle_t, const char* key, void* out, size_t* len) {
    auto it = key_ok(key) ? g_nvs.find(key) : g_nvs.end();
    if (it == g_nvs.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (it->second.size() > *len) return ESP_ERR_NVS_INVALID_LENGTH;
    std::memcpy(out, it->second.data(), it->second.size());
    *len = it->second.size();
    return ESP_OK;
}
static esp_err_t nvs_set_blob(nvs_handle_t, const char* key, const void* v, size_t n) {
    if (!key_ok(key)) return ESP_FAIL;
    g_nvs[key] = std::string(static_cast<const char*>(v), n);
    g_nvs_writes++;
    return ESP_OK;
}
static esp_err_t nvs_erase_key(nvs_handle_t, const char* key) {
    if (!key_ok(key)) return ESP_FAIL;
    g_nvs_writes++;
    return g_nvs.erase(key) ? ESP_OK : ESP_FAIL;
}
static esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
static void      nvs_close(nvs_handle_t) {}
static esp_err_t nvs_get_stats(const char*, nvs_stats_t* st) {
    *st = nvs_stats_t{1000 - g_nvs_free, g_nvs_free, g_nvs_free, 1000, 1};
    return ESP_OK;
}

// The broker: what reached it, in order. An empty payload clears a retained config.
static std::vector<std::pair<std::string, std::string>> g_sent;
static bool g_clears_fail = false;   // the broker takes configs but no clears (gave up for 2 s)
static std::string g_refused;        // a config the broker did not take
static bool s_gave_up = false;       // as ha_bridge.cpp: after one refusal the rest of the pass fails at once
static bool publish(const char* topic, const char* payload, int, bool) {
    if (s_gave_up) return false;
    if ((g_clears_fail && !payload[0]) || (payload[0] && g_refused == topic)) {
        s_gave_up = true;
        return false;
    }
    g_sent.emplace_back(topic, payload);
    return true;
}

// The rest of the bridge publish_device and retract_device lean on.
constexpr size_t kPrefixCap = 32;
static bool  s_enabled = true;
static char  s_prefix[kPrefixCap] = "homeassistant";
static const char* mqtt_gw_get_root_topic() { return "zhac"; }
static void  bridge_id(char* out, size_t cap) { std::snprintf(out, cap, "zhac"); }
static void* ext_alloc(size_t n) { return std::malloc(n); }
static char* dup_str(const char* s) { return strdup(s); }
struct Published { uint64_t ieee; char* topics; bool announce; };
static Published g_slots[8];
static Published* slot_for(uint64_t ieee, bool create) {
    for (Published& s : g_slots) if (s.ieee == ieee) return &s;
    if (!create) return nullptr;
    for (Published& s : g_slots) if (!s.ieee) { s.ieee = ieee; return &s; }
    return nullptr;
}
static void sync_availability(Published&, bool, bool) {}
static void clear_secret_state(uint64_t, const char* = nullptr) {}
static bool publish_attrs(uint64_t, const char*) { return true; }
// ha_bridge's PSRAM allocator, counted: publish_device must hand it to build_device (C4 I-1).
static int g_psram_allocs = 0;
struct PsramJson : ArduinoJson::Allocator {
    void* allocate(size_t n) override { g_psram_allocs++; return std::malloc(n); }
    void  deallocate(void* p) override { std::free(p); }
    void* reallocate(void* p, size_t n) override { g_psram_allocs++; return std::realloc(p, n); }
};

#include "leftovers.inc"

// --- helpers
constexpr uint64_t kA = 0x00158D0007A1B2C3ULL, kB = 0x00158D0007A1B2C4ULL, kC = 0x00158D0007A1B2C5ULL,
                   kD = 0x00158D0007A1B2C6ULL;

static void pass(uint64_t ieee, const char* exposes, const char (*gangs)[ATTR_KEY_MAX] = nullptr, size_t ng = 0,
                 bool partial = false) {
    g_sent.clear();
    s_gave_up = false;
    const HaDeviceSnapshot d{ieee, "dev", "Vendor", "Model", exposes, nullptr, false, false, gangs, ng, partial};
    publish_device(d, nullptr);
}
static std::string cfg(uint64_t ieee, const char* comp, const char* key) {
    char t[160];
    ha::config_topic(t, sizeof(t), "homeassistant", comp, ieee, key);
    return t;
}
// Times the last pass cleared `topic` / published a config on it.
static int cleared(const std::string& topic) {
    int n = 0;
    for (auto& [t, p] : g_sent) n += t == topic && p.empty();
    return n;
}
static bool published(const std::string& topic) {
    for (auto& [t, p] : g_sent) if (t == topic && !p.empty()) return true;
    return false;
}
static int clears() {
    int n = 0;
    for (auto& [t, p] : g_sent) n += p.empty();
    return n;
}
// Nothing the pass produced was cleared, and nothing was cleared twice.
static bool clean() {
    std::set<std::string> made, gone;
    for (auto& [t, p] : g_sent) {
        if (!p.empty()) made.insert(t);
        else if (!gone.insert(t).second) return false;
    }
    for (auto& t : gone) if (made.count(t)) return false;
    return true;
}

// --- exposes
static const char* kPlugBare = R"([{"name":"state","type":"binary","access":7},
    {"name":"power","type":"numeric","access":5,"unit":"W"}])";
static const char* kPlugL1 = R"([{"name":"state_l1","type":"binary","access":7},
    {"name":"power","type":"numeric","access":5,"unit":"W"}])";
// A gang's brightness with a category is a setting, not a lamp's (switch + number); without it, a light.
static const char* kGangSetting = R"([{"name":"state_l1","type":"binary","access":7},
    {"name":"brightness_l1","type":"numeric","access":7,"value_min":0,"value_max":254,"category":"config"}])";
static const char* kGangLight = R"([{"name":"state_l1","type":"binary","access":7},
    {"name":"brightness_l1","type":"numeric","access":7,"value_min":0,"value_max":254}])";
static const char* kTwoGangDimmer = R"([{"name":"state_l1","type":"binary","access":7},
    {"name":"brightness_l1","type":"numeric","access":7,"value_min":0,"value_max":254},
    {"name":"state_l2","type":"binary","access":7},
    {"name":"brightness_l2","type":"numeric","access":7,"value_min":0,"value_max":254},
    {"name":"linkquality","type":"numeric","access":1}])";
static const char* kDualCurtain = R"([
    {"name":"state_left","type":"enum","access":7,"values":["OPEN","CLOSE","STOP"]},
    {"name":"position_left","type":"numeric","access":7,"value_min":0,"value_max":100},
    {"name":"state_right","type":"enum","access":7,"values":["OPEN","CLOSE","STOP"]},
    {"name":"position_right","type":"numeric","access":7,"value_min":0,"value_max":100}])";
static const char* kWiserCurtain = R"([
    {"name":"state_l1","type":"enum","access":7,"values":["OPEN","CLOSE","STOP"]},
    {"name":"position_l1","type":"numeric","access":7,"value_min":0,"value_max":100}])";
static const char* kRenamed = R"([{"name":"state_l1","type":"binary","access":7},
    {"name":"water_leak_alarm_1","type":"binary","access":1},
    {"name":"demand_percentage_1","type":"numeric","access":1,"unit":"%"},
    {"name":"demand_percentage_2","type":"numeric","access":1,"unit":"%"}])";
static const char kGangL1[][ATTR_KEY_MAX] = {"state_l1"};

static void reset() {
    g_nvs.clear();
    g_nvs_writes = 0;
    g_nvs_free = 900;
    g_clears_fail = false;
    g_refused.clear();
    for (Published& s : g_slots) { std::free(s.topics); s = Published{}; }
}

// A renamed key (bare state -> state_l1): the old config is cleared once, the new one published; then nothing.
static void test_renamed_key() {
    reset();
    pass(kA, kPlugBare);
    CHECK(published(cfg(kA, "switch", "state")) && clean());
    CHECK(g_nvs_writes == 1 && g_nvs.size() == 1);   // the device's list is kept
    pass(kA, kPlugL1);
    CHECK(published(cfg(kA, "switch", "state_l1")));
    CHECK(cleared(cfg(kA, "switch", "state")) == 1);
    CHECK(clears() == 1 && clean());
    CHECK(g_nvs_writes == 2);
    pass(kA, kPlugL1);
    CHECK(clears() == 0);                             // once
    CHECK(g_nvs_writes == 2);                         // unchanged: no flash write
}

// Recomposition without a rename (C7): switch + number become light_<ch>; both old configs go.
static void test_recomposition() {
    reset();
    pass(kA, kGangSetting);
    CHECK(published(cfg(kA, "switch", "state_l1")) && published(cfg(kA, "number", "brightness_l1")));
    pass(kA, kGangLight);
    CHECK(published(cfg(kA, "light", "light_l1")));
    CHECK(cleared(cfg(kA, "switch", "state_l1")) == 1 && cleared(cfg(kA, "number", "brightness_l1")) == 1);
    CHECK(clears() == 2 && clean());
}

// An unchanged device: no clears and no flash write, pass after pass.
static void test_unchanged() {
    reset();
    pass(kB, kTwoGangDimmer);
    const int writes = g_nvs_writes;
    for (int i = 0; i < 3; i++) {
        pass(kB, kTwoGangDimmer);
        CHECK(clears() == 0 && published(cfg(kB, "light", "light_l2")));
    }
    CHECK(g_nvs_writes == writes);
}

// A reboot (the upgrade's) empties the bridge's RAM; the list in NVS still knows what went out before.
static void test_reboot() {
    reset();
    pass(kA, kGangSetting);
    for (Published& s : g_slots) { std::free(s.topics); s = Published{}; }   // reboot
    pass(kA, kGangLight);
    CHECK(cleared(cfg(kA, "switch", "state_l1")) == 1 && cleared(cfg(kA, "number", "brightness_l1")) == 1);
    CHECK(clears() == 2 && clean());
}

// The first pass after the upgrade that brought the lists has none: the shapes this round retired are cleared
// (C7 recomposition, bare -> per-channel keys), nothing the hub produces, each once; the pass after clears nothing.
static void test_first_boot_after_upgrade() {
    reset();
    pass(kA, kTwoGangDimmer);   // switch + number per gang before C7
    for (const char* k : {"state_l1", "state_l2"}) CHECK(cleared(cfg(kA, "switch", k)) == 1);
    for (const char* k : {"brightness_l1", "brightness_l2"}) CHECK(cleared(cfg(kA, "number", k)) == 1);
    CHECK(published(cfg(kA, "light", "light_l1")) && published(cfg(kA, "light", "light_l2")) && clean());

    pass(kB, kDualCurtain);     // select + number per side before C7
    for (const char* k : {"state_left", "state_right"}) CHECK(cleared(cfg(kB, "select", k)) == 1);
    for (const char* k : {"position_left", "position_right"}) CHECK(cleared(cfg(kB, "number", k)) == 1);
    CHECK(published(cfg(kB, "cover", "cover_left")) && published(cfg(kB, "cover", "cover_right")) && clean());

    pass(kC, kWiserCurtain);    // bare cover before
    CHECK(cleared(cfg(kC, "cover", "cover")) == 1);
    CHECK(published(cfg(kC, "cover", "cover_l1")) && clean());

    pass(kD, kRenamed, kGangL1, 1);   // state, water_leak, demand_percentage and state's timers before
    CHECK(cleared(cfg(kD, "switch", "state")) == 1);
    CHECK(cleared(cfg(kD, "binary_sensor", "water_leak")) == 1);
    CHECK(cleared(cfg(kD, "sensor", "demand_percentage")) == 1);   // once for both channels
    for (const char* k : {"on_for", "on_in", "off_in"}) CHECK(cleared(cfg(kD, "number", k)) == 1);
    for (const char* k : {"on_at", "off_at"}) CHECK(cleared(cfg(kD, "sensor", k)) == 1);
    CHECK(published(cfg(kD, "switch", "state_l1")) && published(cfg(kD, "number", "on_for_l1")) && clean());

    CHECK(g_nvs.size() == 4);
    const int writes = g_nvs_writes;
    pass(kA, kTwoGangDimmer);
    pass(kD, kRenamed, kGangL1, 1);
    CHECK(clears() == 0 && g_nvs_writes == writes);
}

// Removal retracts what the device published, as before, and drops its list.
static void test_removal() {
    reset();
    pass(kA, kPlugL1);
    pass(kB, kPlugL1);
    std::set<std::string> configs;
    for (auto& [t, p] : g_sent) if (!p.empty()) configs.insert(t);
    g_sent.clear();
    remove_device(kB);
    for (auto& t : configs) CHECK(cleared(t) == 1);
    CHECK(cleared("zhac/devices/00158D0007A1B2C4/availability") == 1);
    CHECK(g_nvs.size() == 1);   // kA's stays
    pass(kA, kPlugL1);
    CHECK(clears() == 0);
}

// What could go wrong between passes.
static void test_guards() {
    // A pass that does not see the device's exposes (the adapter had none: "[]") decides nothing, also when the
    // hub's timers still give the device entities.
    reset();
    pass(kD, kRenamed, kGangL1, 1);
    int writes = g_nvs_writes;
    pass(kD, "[]");
    CHECK(clears() == 0);
    pass(kD, "[]", kGangL1, 1);
    CHECK(clears() == 0 && g_nvs_writes == writes);

    // Clears the broker did not take: the list is not moved on, the next pass clears them.
    reset();
    pass(kA, kPlugBare);
    writes = g_nvs_writes;
    g_clears_fail = true;
    pass(kA, kPlugL1);
    CHECK(g_nvs_writes == writes);
    g_clears_fail = false;
    pass(kA, kPlugL1);
    CHECK(cleared(cfg(kA, "switch", "state")) == 1 && g_nvs_writes == writes + 1);

    // A config the broker did not take this time is still the device's: never cleared as a leftover.
    reset();
    pass(kA, kPlugBare);
    g_refused = cfg(kA, "sensor", "power");
    pass(kA, kPlugL1);
    CHECK(cleared(g_refused) == 0 && slot_for(kA, false)->announce);   // and the device goes again, whole
    g_refused.clear();
    pass(kA, kPlugL1);
    CHECK(published(cfg(kA, "sensor", "power")) && cleared(cfg(kA, "switch", "state")) == 1 && clean());

    // Storage short (under a quarter free): the list is not written, the device store keeps the room.
    reset();
    g_nvs_free = 200;
    pass(kA, kPlugBare);
    CHECK(g_nvs_writes == 0);

    // A list past 2 KB is kept up to its last whole line; it still compares equal next time.
    reset();
    std::string ex = "[";
    for (int i = 0; i < 60; i++)
        ex += (i ? "," : "") + std::string(R"({"name":"a_fairly_long_measurement_name_)") + std::to_string(i) +
              R"(","type":"numeric","access":1})";
    ex += "]";
    pass(kA, ex.c_str());
    CHECK(g_nvs.size() == 1);
    const std::string& kept = g_nvs.begin()->second;
    CHECK(kept.size() <= 2048 && kept.size() > 1500 && kept.back() == '\n');
    writes = g_nvs_writes;
    pass(kA, ex.c_str());
    CHECK(clears() == 0 && g_nvs_writes == writes);

    // Two devices that differ in the IEEE's top byte only keep two lists.
    reset();
    pass(0x00158D0007A1B2C3ULL, kPlugBare);
    pass(0xFF158D0007A1B2C3ULL, kPlugBare);
    CHECK(g_nvs.size() == 2);
}

// --- Fix round 1 (review c8-review.md)

static std::string mode_exposes(int values) {   // a settable enum; 60 long values make a config past 1536 B
    std::string ex = R"([{"name":"state","type":"binary","access":7},{"name":"mode","type":"enum","access":7,"values":[)";
    for (int i = 0; i < values; i++) ex += (i ? ",\"" : "\"") + std::string("a_fairly_long_mode_value_") + std::to_string(i) + "\"";
    return ex + "]}]";
}

// I1: a snapshot the platform could not complete (the timer gangs' memory) decides nothing: its missing entities
// are not the device's loss.
static void test_partial_snapshot() {
    reset();
    pass(kD, kRenamed, kGangL1, 1);
    const int writes = g_nvs_writes;
    pass(kD, kRenamed, nullptr, 0, /*partial=*/true);
    CHECK(clears() == 0 && g_nvs_writes == writes);
    CHECK(published(cfg(kD, "switch", "state_l1")));   // still published as ever
}

// M4: a config past the payload cap is not published but is still the device's: HA keeps the working entity.
static void test_oversize_config_kept() {
    reset();
    const std::string fits = mode_exposes(3), big = mode_exposes(60);
    pass(kA, fits.c_str());
    CHECK(published(cfg(kA, "select", "mode")));
    const int writes = g_nvs_writes;
    pass(kA, big.c_str());
    CHECK(!published(cfg(kA, "select", "mode")) && cleared(cfg(kA, "select", "mode")) == 0);
    CHECK(clears() == 0 && g_nvs_writes == writes);
    g_sent.clear();
    remove_device(kA);
    CHECK(cleared(cfg(kA, "select", "mode")) == 1);   // the one an earlier pass sent goes with the device
}

// M5: the first pass after the upgrade never clears what the hub still produces -- a bare state next to its
// channels (avatto _TZE204_o9gyszw2: state + state_l1 + state_l2; 129 shipped definitions), power next to power_l1.
static void test_first_boot_keeps_bare_forms() {
    reset();
    pass(kA, R"([{"name":"state","type":"binary","access":7},{"name":"state_l1","type":"binary","access":7},
                 {"name":"state_l2","type":"binary","access":7},{"name":"power","type":"numeric","access":5,"unit":"W"},
                 {"name":"power_l1","type":"numeric","access":5,"unit":"W"}])");
    CHECK(published(cfg(kA, "switch", "state")) && cleared(cfg(kA, "switch", "state")) == 0);
    CHECK(published(cfg(kA, "sensor", "power")) && cleared(cfg(kA, "sensor", "power")) == 0);
    CHECK(clean());
}

// M6: a kept list that cannot be read (longer than this firmware keeps: a newer one wrote it) is neither replaced
// nor taken as "none": no clears, no write.
static void test_unreadable_list() {
    reset();
    char key[16];
    list_key(key, kA);
    g_nvs[key] = std::string(3000, 'x');
    pass(kA, kPlugL1);
    CHECK(clears() == 0 && g_nvs_writes == 0 && g_nvs[key].size() == 3000);
}

// C4b: a device past the expose cap is published as far as the cap goes and logged; what lies past it is not
// taken as gone.
static void test_past_expose_cap() {
    reset();
    pass(kA, kPlugBare);
    const int writes = g_nvs_writes;
    std::string ex = "[";
    for (size_t i = 0; i <= ha::kMaxExposes; i++)
        ex += (i ? "," : "") + std::string(R"({"name":"m_)") + std::to_string(i) + R"(","type":"numeric","access":1})";
    pass(kA, (ex + "]").c_str());
    CHECK(clears() == 0 && g_nvs_writes == writes);
}

// C4 I-1: the exposes are parsed through the PSRAM allocator, not malloc (internal RAM on the S31).
static void test_parse_in_psram() {
    reset();
    g_psram_allocs = 0;
    pass(kA, kPlugBare);
    CHECK(g_psram_allocs > 0 && published(cfg(kA, "switch", "state")));
}

int main() {
    test_parse_in_psram();
    test_past_expose_cap();
    test_partial_snapshot();
    test_oversize_config_kept();
    test_first_boot_keeps_bare_forms();
    test_unreadable_list();
    test_renamed_key();
    test_recomposition();
    test_unchanged();
    test_reboot();
    test_first_boot_after_upgrade();
    test_removal();
    test_guards();
    if (g_fail) { std::printf("%d check(s) failed\n", g_fail); return 1; }
    std::printf("ha_leftovers: all checks passed\n");
    return 0;
}
