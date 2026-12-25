// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The bridge as a whole: the real ha_bridge.cpp and ha_discovery.cpp with their task, a FreeRTOS queue, an NVS and an
// MQTT client that behave as the hub's do. mqtt_gw's queue holds 16 messages and refuses the next one; the broker
// empties it while a task sleeps, unless it stalls. run() lets the bridge's task work until it has slept n seconds.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "esp_err.h"
#include "nvs.h"
#include "zigbee_pool.h"
struct nvs_stats_t { size_t used_entries, free_entries, available_entries, total_entries, namespace_count; };
esp_err_t nvs_get_stats(const char* part, nvs_stats_t* st);
#define tskIDLE_PRIORITY 0
static void* heap_caps_realloc(void* p, size_t n, unsigned) { return realloc(p, n); }

#include "../../ha_bridge.cpp"

static int g_fail = 0;
static void expect(const char* what, bool ok) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_fail++;
}

// --- time and the task
struct Slept {};                      // the task slept as long as run() allows
static int64_t g_now_us = 1000000;
static int     g_sleeps = 0;
int64_t esp_timer_get_time(void) { return g_now_us; }
BaseType_t xTaskCreate(void (*)(void*), const char*, uint32_t, void*, UBaseType_t, TaskHandle_t*) { return pdPASS; }

// --- the MQTT client and the broker
struct Pub { std::string topic, payload; bool retain; int qos; };
static std::string g_root = "zhac";
static bool     g_connected = false, g_stalled = false;
static uint32_t g_connections = 0;
static std::deque<Pub> g_mqtt_q;
static std::vector<Pub> g_arrived;                     // everything the broker got, in order
static std::map<std::string, std::string> g_retained;  // what it keeps
static std::function<void()> g_while_waiting;          // another task's work while the bridge sleeps for room

const char* mqtt_gw_get_root_topic(void) { return g_root.c_str(); }
bool        mqtt_gw_is_connected() { return g_connected; }
uint32_t    mqtt_gw_connections() { return g_connections; }
bool        mqtt_gw_topic_ok(const char* t) { return t[0] && strlen(t) < 160 && !strpbrk(t, "+#"); }
bool mqtt_gw_publish(const char* topic, const char* payload, size_t n, int qos, bool retain) {
    if (!mqtt_gw_topic_ok(topic)) return false;
    if (g_mqtt_q.size() >= 16) return false;
    std::string t = topic;                             // the topic rule of mqtt_gw_publish
    if (t[0] == '/') t.erase(0, 1);
    else if (t.compare(0, g_root.size() + 1, g_root + "/") != 0) t = g_root + "/" + t;
    g_mqtt_q.push_back({t, std::string(payload, n), retain, qos});
    return true;
}
static void broker_takes() {
    if (g_stalled || !g_connected) return;
    for (Pub& p : g_mqtt_q) {
        if (p.retain && p.payload.empty()) g_retained.erase(p.topic);
        else if (p.retain) g_retained[p.topic] = p.payload;
        g_arrived.push_back(std::move(p));
    }
    g_mqtt_q.clear();
}
static void connect() { g_connected = true; g_connections++; }
static void disconnect() { g_connected = false; }

void vTaskDelay(TickType_t ms) {
    g_now_us += ms * 1000LL;
    broker_takes();
    if (g_while_waiting) g_while_waiting();
}

// --- the bridge's queue
struct Queue { size_t depth, item; std::deque<std::vector<uint8_t>> q; };
QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t item) { return new Queue{len, item, {}}; }
void          vQueueDelete(QueueHandle_t q) { delete static_cast<Queue*>(q); }
BaseType_t xQueueSend(QueueHandle_t h, const void* item, TickType_t) {
    auto* q = static_cast<Queue*>(h);
    if (q->q.size() >= q->depth) return pdFALSE;
    const auto* b = static_cast<const uint8_t*>(item);
    q->q.emplace_back(b, b + q->item);
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t h, void* item, TickType_t ticks) {
    auto* q = static_cast<Queue*>(h);
    if (!q->q.empty()) {
        memcpy(item, q->q.front().data(), q->item);
        q->q.pop_front();
        return pdTRUE;
    }
    if (ticks == 0) {
        std::printf("FAIL the task looks at its queue without a sleep: the idle task's watchdog restarts the hub\n");
        exit(1);
    }
    if (ticks == 1) {   // a device waits: only as long as a tick
        g_now_us += 1000;
        return pdFALSE;
    }
    broker_takes();
    if (g_sleeps-- == 0) throw Slept{};
    g_now_us += ticks * 1000LL;
    return pdFALSE;
}
static void run(int seconds = 1) {
    g_sleeps = seconds;
    try { task(nullptr); } catch (Slept&) {}
}

// --- NVS
static std::map<std::string, std::string> g_nvs;   // "<part>/<ns>/<key>"
static std::vector<std::string> g_nvs_open;
static bool g_nvs_full = false;                    // no room for a discovery list
const char* zap_store_data_part() { return "zhac_data"; }
esp_err_t nvs_open_from_partition(const char* part, const char* ns, nvs_open_mode_t, nvs_handle_t* h) {
    g_nvs_open.push_back(std::string(part) + "/" + ns + "/");
    *h = static_cast<nvs_handle_t>(g_nvs_open.size());
    return ESP_OK;
}
esp_err_t nvs_open(const char* ns, nvs_open_mode_t m, nvs_handle_t* h) { return nvs_open_from_partition("nvs", ns, m, h); }
static std::string full(nvs_handle_t h, const char* key) { return g_nvs_open[h - 1] + key; }
static esp_err_t get(nvs_handle_t h, const char* key, void* out, size_t* n) {
    auto it = g_nvs.find(full(h, key));
    if (it == g_nvs.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (it->second.size() > *n) return ESP_ERR_NVS_INVALID_LENGTH;
    memcpy(out, it->second.data(), it->second.size());
    *n = it->second.size();
    return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h, const char* k, void* out, size_t* n) { return get(h, k, out, n); }
esp_err_t nvs_get_str(nvs_handle_t h, const char* k, char* out, size_t* n) { return get(h, k, out, n); }
esp_err_t nvs_get_u8(nvs_handle_t h, const char* k, uint8_t* v) { size_t n = 1; return get(h, k, v, &n); }
esp_err_t nvs_set_blob(nvs_handle_t h, const char* k, const void* v, size_t n) {
    g_nvs[full(h, k)] = std::string(static_cast<const char*>(v), n);
    return ESP_OK;
}
esp_err_t nvs_set_str(nvs_handle_t h, const char* k, const char* v) { return nvs_set_blob(h, k, v, strlen(v) + 1); }
esp_err_t nvs_set_u8(nvs_handle_t h, const char* k, uint8_t v) { return nvs_set_blob(h, k, &v, 1); }
esp_err_t nvs_erase_key(nvs_handle_t h, const char* k) { return g_nvs.erase(full(h, k)) ? ESP_OK : ESP_ERR_NVS_NOT_FOUND; }
// The entries of one namespace, as they were at nvs_entry_find().
struct NvsIter { std::vector<std::string> keys; size_t at; };
esp_err_t nvs_entry_find(const char* part, const char* ns, nvs_type_t, nvs_iterator_t* it) {
    const std::string dir = std::string(part) + "/" + ns + "/";
    auto* i = new NvsIter{{}, 0};
    for (auto& [k, v] : g_nvs) if (k.compare(0, dir.size(), dir) == 0) i->keys.push_back(k.substr(dir.size()));
    *it = i->keys.empty() ? nullptr : i;
    if (!*it) delete i;
    return *it ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_entry_next(nvs_iterator_t* it) {
    auto* i = static_cast<NvsIter*>(*it);
    if (++i->at < i->keys.size()) return ESP_OK;
    delete i;
    *it = nullptr;
    return ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_entry_info(nvs_iterator_t it, nvs_entry_info_t* out) {
    auto* i = static_cast<NvsIter*>(it);
    std::snprintf(out->key, sizeof(out->key), "%s", i->keys[i->at].c_str());
    return ESP_OK;
}
void      nvs_release_iterator(nvs_iterator_t it) { delete static_cast<NvsIter*>(it); }
esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
void      nvs_close(nvs_handle_t) {}
esp_err_t nvs_get_stats(const char*, nvs_stats_t* st) {
    const size_t left = g_nvs_full ? 100 : 900;
    *st = nvs_stats_t{1000 - left, left, left, 1000, 1};
    return ESP_OK;
}

// --- the hub's devices
struct Dev { std::string name, exposes; std::map<std::string, std::string> attrs; };
static std::map<uint64_t, Dev> g_pool;
static bool g_pool_loaded = true, g_store_ready = true;
static bool g_no_memory = false;                                         // for a device's snapshot
bool zap_store_is_ready() { return g_store_ready; }
void zigbee_pool_lock() {}
void zigbee_pool_unlock() {}
uint16_t pool_count() { return g_pool_loaded ? static_cast<uint16_t>(g_pool.size()) : 0; }
ZapDevice* pool_find_by_ieee(uint64_t ieee) {
    static ZapDevice d;
    return g_pool_loaded && g_pool.count(ieee) ? &d : nullptr;
}
struct Cmd { uint64_t ieee; std::string key, value; size_t arrived; int64_t at_us; };   // arrived: messages the broker had
static std::vector<Cmd> g_cmds;

static bool get_device(uint64_t ieee, HaDeviceCb cb, void* ctx) {
    auto it = g_pool.find(ieee);
    if (it == g_pool.end() || g_no_memory || !g_pool_loaded) return false;
    const Dev d = it->second;                                            // a snapshot, as the hub takes one
    std::string attrs = "{";
    for (auto& [k, v] : d.attrs) attrs += (attrs.size() > 1 ? ",\"" : "\"") + k + "\":" + v;
    attrs += "}";
    const HaDeviceSnapshot s{ieee, d.name.c_str(), "Vendor", "Model", d.exposes.c_str(), attrs.c_str(), false, false};
    cb(s, ctx);
    return true;
}
static void for_each_device(HaDeviceCb cb, void* ctx) {
    std::vector<uint64_t> all;
    for (auto& [ieee, d] : g_pool) all.push_back(ieee);
    for (uint64_t ieee : all) get_device(ieee, cb, ctx);
}
static bool set_attr(uint64_t ieee, const char* key, const char* value) {
    g_cmds.push_back({ieee, key, value, g_arrived.size(), g_now_us});
    return true;
}
static const HaBridgePlatform kHub = {"test", for_each_device, get_device, set_attr, nullptr};

// The shadow took a value: the event pump tells the bridge.
static void report(uint64_t ieee, const std::string& key, const char* value) {
    g_pool[ieee].attrs[key] = value;
    ha_bridge_publish_state(ieee, key.c_str(), value);
}

constexpr uint64_t kA = 0x00158D0007A1B2C3ULL;
static const char* kPlug = R"([{"name":"state","type":"binary","access":7},
    {"name":"power","type":"numeric","access":5,"unit":"W"}])";

// A hub that starts: its RAM is new, flash and broker stay.
static void boot(bool discovery = true) {
    while (s_q && !static_cast<Queue*>(s_q)->q.empty()) {
        Msg m;
        xQueueReceive(s_q, &m, 0);
        free(m.big);
    }
    for (size_t i = 0; s_pub && i < kMaxDevices; i++) { free(s_pub[i].topics); s_pub[i] = Published{}; }
    free(s_bridge_topic);
    s_bridge_topic = nullptr;
    std::snprintf(s_prefix, sizeof(s_prefix), "homeassistant");
    disconnect();
    g_mqtt_q.clear();
    g_stalled = false;
    g_while_waiting = nullptr;
    g_nvs["nvs/mqtt_cfg/ha_disc"] = std::string(1, discovery ? '\1' : '\0');
    ha_bridge_init(&kHub);
    run();                                                               // sees the broker away
}
// A new hub and a new broker.
static void reset(const char* root = "zhac") {
    g_root = root;
    g_pool.clear();
    g_nvs.clear();
    g_nvs_full = false;
    g_retained.clear();
    g_arrived.clear();
    g_cmds.clear();
    boot();
}
static bool keeps(const std::string& topic) { return g_retained.count(topic) > 0; }

// The discovery prefix may start with the root topic's letters: it is still no topic under that root.
static void test_root_that_starts_the_prefix() {
    for (const char* root : {"home", "zhac", "homeassistant"}) {
        reset(root);
        g_pool[kA] = {"Plug", kPlug, {{"state", "1"}}};
        connect();
        run();
        std::printf("root %s\n", root);
        expect("  the device is announced under homeassistant/",
               keeps("homeassistant/switch/zhac_00158d0007a1b2c3_state/config"));
        expect("  its value goes under the root", keeps(std::string(root) + "/devices/00158D0007A1B2C3/state"));
    }
}

// A device with 30 values, k00 to k29.
static Dev meter(const char* value) {
    Dev d{"Meter", "[", {}};
    for (int i = 0; i < 30; i++) {
        char k[8];
        std::snprintf(k, sizeof(k), "k%02d", i);
        d.exposes += (i ? "," : "") + std::string(R"({"name":")") + k + R"(","type":"numeric","access":1})";
        d.attrs[k] = value;
    }
    d.exposes += "]";
    return d;
}
static const std::string kValues = "zhac/devices/00158D0007A1B2C3/";
// How many of the 30 the broker keeps at `value`.
static int kept(const std::string& value) {
    int n = 0;
    for (auto& [t, v] : g_retained) n += t.compare(0, kValues.size() + 1, kValues + "k") == 0 && v == value;
    return n;
}

// Values find the MQTT queue full: they wait or go again, and the broker ends with what the hub holds.
static void test_values_past_a_full_queue() {
    reset();
    g_pool[kA] = meter("1");
    connect();
    run();
    expect("a device's 30 values all reach the broker after a connect", kept("1") == 30);

    // Live values while the broker stalls: 16 fit in the queue.
    g_stalled = true;
    for (auto& [k, v] : meter("2").attrs) report(kA, k, v.c_str());
    g_stalled = false;
    run(3);
    expect("30 live values, 14 of them refused: all go within seconds", kept("2") == 30);
    g_arrived.clear();
    run(5);
    expect("  and then the bridge is quiet", g_arrived.empty());

    // The broker takes nothing for a while: the bridge does not wait once per value, and gets there in the end.
    g_stalled = true;
    for (auto& [k, v] : meter("3").attrs) report(kA, k, v.c_str());
    const int64_t before = g_now_us;
    run(1);
    expect("a stalled broker costs the bridge 2 s a try, not 2 s a value", g_now_us - before <= 5 * 1000000LL);
    g_stalled = false;
    run(3);
    expect("  the values go when it takes them again", kept("3") == 30);

    // A value changes while the bridge sends the older ones: the newest one stays on the broker.
    g_pool[kA] = meter("4");
    bool changed = false;
    g_while_waiting = [&] {
        if (changed) return;
        changed = true;
        for (const char* k : {"k28", "k29"}) report(kA, k, "5");
    };
    disconnect();
    run();
    connect();
    run(3);
    g_while_waiting = nullptr;
    expect("a value that changed during the pass is the one the broker keeps",
           changed && kept("4") == 28 && kept("5") == 2);

    // A connection that broke and came back between two looks at it: what went out meanwhile is gone.
    disconnect();
    for (auto& [k, v] : meter("6").attrs) report(kA, k, v.c_str());
    connect();
    run(3);
    expect("a short break is noticed: every value goes again", kept("6") == 30);
}

static void set_from_home_assistant(uint64_t ieee, const char* key, const char* value) {
    char t[128];
    std::snprintf(t, sizeof(t), "zhac/devices/%016llX/%s/set", (unsigned long long)ieee, key);
    ha_bridge_on_mqtt_rx(t, (int)strlen(t), value, (int)strlen(value));
}

// The hub announces 40 devices with 30 values each: commands do not wait for the end.
static void test_commands_during_the_pass() {
    reset();
    for (uint64_t i = 0; i < 40; i++) g_pool[kA + i] = meter("1");
    size_t sent = 0, posted = 0, late = 0;       // commands; the most messages one of them had to wait for
    g_while_waiting = [&] {                      // one after the other, as a person or an automation sends them
        if (g_cmds.size() < sent || sent == 60) return;
        if (sent) late = std::max(late, g_cmds.back().arrived - posted);
        sent++;
        posted = g_arrived.size();
        set_from_home_assistant(kA, "state", "1");
    };
    connect();
    run();
    g_while_waiting = nullptr;
    // One device is 62 messages (30 configs, 30 values, its availability); the whole pass about 2500.
    expect("commands are taken between two devices", sent > 20 && g_cmds.size() == sent && late <= 2 * 62);
    size_t whole = 0;
    for (uint64_t i = 0; i < 40; i++) {
        char t[96];
        std::snprintf(t, sizeof(t), "zhac/devices/%016llX/k29", (unsigned long long)(kA + i));
        whole += keeps(t);
    }
    expect("  and every device is announced with its values", whole == 40);

    // A broker that takes nothing: a command waits for one 2 s try, not for one try per message.
    disconnect();
    run();
    g_cmds.clear();
    g_stalled = true;
    int64_t sent_at = 0;
    g_while_waiting = [&] {
        if (sent_at) return;
        sent_at = g_now_us;
        set_from_home_assistant(kA, "state", "0");
    };
    connect();
    run(1);
    expect("a stalled broker holds a command up for seconds, not minutes",
           g_cmds.size() == 1 && g_cmds[0].at_us - sent_at <= 3 * 1000000LL);
    g_while_waiting = nullptr;
    g_stalled = false;
    g_retained.clear();
    run(3);
    expect("  and the devices it did not take are announced later",
           keeps("homeassistant/sensor/zhac_00158d0007a1b2c3_k00/config") &&
               keeps("homeassistant/sensor/zhac_00158d0007a1b2ea_k29/config"));

    // A key that makes no MQTT topic is left out; it does not send the bridge round in circles.
    reset();
    g_pool[kA] = {"Plug", kPlug, {{"a#b", "1"}, {"state", "1"}}};
    connect();
    run(3);
    g_arrived.clear();
    run(5);
    expect("a key that is no topic is not tried forever", keeps(kValues + "state") && g_arrived.empty());
}

static const char* kLamp = R"([{"name":"state","type":"binary","access":7},
    {"name":"brightness","type":"numeric","access":7,"value_min":0,"value_max":254},
    {"name":"color_temp","type":"numeric","access":7,"value_min":150,"value_max":500}])";

// What the broker still keeps for a device, under any topic.
static int traces(uint64_t ieee) {
    char lower[20], upper[20];
    std::snprintf(lower, sizeof(lower), "%016llx", (unsigned long long)ieee);
    std::snprintf(upper, sizeof(upper), "%016llX", (unsigned long long)ieee);
    int n = 0;
    for (auto& [t, v] : g_retained) n += t.find(lower) != std::string::npos || t.find(upper) != std::string::npos;
    return n;
}
constexpr uint64_t kB = kA + 1;
static void lamp_and_plug() {
    reset();
    g_pool[kA] = {"Lamp", kLamp, {{"state", "1"}, {"brightness", "200"}, {"linkquality", "80"}}};
    g_pool[kB] = {"Plug", kPlug, {{"state", "1"}, {"power", "5"}}};
    connect();
    run();
    report(kA, "color_temp", "300");   // a value the pass did not have yet
    run();
}
static void remove(uint64_t ieee) {
    g_pool.erase(ieee);
    ha_bridge_device_removed(ieee);
}

// Home Assistant and the broker forget a device that left, whatever the broker did meanwhile.
// esp-mqtt sends a QoS 1 message again when its answer is late: a clear would then wipe what came after it.
static int clears_that_may_come_late() {
    int n = 0;
    for (size_t i = 0; i < g_arrived.size(); i++) {
        const Pub& c = g_arrived[i];
        if (!c.payload.empty() || !c.retain || c.qos == 0) continue;
        n += std::any_of(g_arrived.begin() + i, g_arrived.end(),
                         [&](const Pub& p) { return p.topic == c.topic && p.retain && !p.payload.empty(); });
    }
    return n;
}

static void test_removed_devices() {
    lamp_and_plug();
    const int plug = traces(kB);
    expect("a lamp and a plug are on the broker", traces(kA) > 5 && plug == 5);
    g_arrived.clear();
    remove(kA);
    run(2);
    expect("removed: its configs, values and availability go, the plug stays", traces(kA) == 0 && traces(kB) == plug);
    expect("  each clear is sent until the broker has it",
           !g_arrived.empty() && std::all_of(g_arrived.begin(), g_arrived.end(), [](const Pub& p) { return p.qos == 1; }));

    lamp_and_plug();
    disconnect();
    run();
    remove(kA);
    run();
    connect();
    run(2);
    expect("removed while the broker was away: cleared at the reconnect", traces(kA) == 0 && traces(kB) == plug);

    lamp_and_plug();
    disconnect();
    run();
    remove(kA);
    run();
    boot();
    connect();
    run(2);
    expect("  also when the hub restarted meanwhile", traces(kA) == 0 && traces(kB) == plug);
    disconnect();
    run();
    connect();
    g_arrived.clear();
    run(2);
    bool again = false;
    for (const Pub& p : g_arrived) again = again || p.topic.find("7A1B2C3") != std::string::npos;
    expect("  once", !again);

    lamp_and_plug();
    boot();
    remove(kA);
    run();
    connect();
    run(2);
    expect("removed after a restart, before the broker was back: cleared", traces(kA) == 0 && traces(kB) == plug);

    lamp_and_plug();
    g_stalled = true;
    remove(kA);
    run(2);
    g_stalled = false;
    run(3);
    expect("removed while the broker took nothing: cleared later", traces(kA) == 0 && traces(kB) == plug);

    lamp_and_plug();
    const int lamp = traces(kA);
    disconnect();
    run();
    const Dev d = g_pool[kA];
    remove(kA);
    run();
    g_pool[kA] = d;
    ha_bridge_device_changed(kA);
    run();
    connect();
    g_arrived.clear();
    run(3);
    expect("removed and paired again while the broker was away: it is there", traces(kA) == lamp);
    expect("  and no late clear takes it away", clears_that_may_come_late() == 0);
    g_arrived.clear();
    ha_bridge_configure(false, nullptr);
    ha_bridge_configure(true, nullptr);
    run(3);
    expect("discovery off and on at once: the same", traces(kA) == lamp && clears_that_may_come_late() == 0);
    boot();
    connect();
    run(3);
    expect("  also after a restart", traces(kA) == lamp);

    // The bridge never heard of the removal: its queue was full, or the hub restarted first.
    lamp_and_plug();
    g_pool.erase(kA);
    boot();
    connect();
    run(3);
    expect("a removal that was lost: cleared at the next connection", traces(kA) == 0 && traces(kB) == plug);
    expect("  and its list with it", g_nvs.size() == 2);   // the discovery switch, the plug's list

    lamp_and_plug();
    boot();
    g_no_memory = true;
    connect();
    run(3);
    g_no_memory = false;
    expect("no memory for the devices' snapshots: nobody left", traces(kA) == lamp && traces(kB) == plug);

    lamp_and_plug();
    boot();
    g_pool_loaded = false;
    connect();
    run(3);
    g_pool_loaded = true;
    expect("the hub has not loaded its devices: nobody left", traces(kA) == lamp && traces(kB) == plug);

    lamp_and_plug();
    boot();
    g_store_ready = false;                                               // its devices are not in the pool,
    g_pool = {{kB + 1, {"New", kPlug, {}}}};                                 // but one paired since is
    connect();
    run(3);
    g_store_ready = true;
    expect("the hub cannot read its devices: nobody left", traces(kA) == lamp && traces(kB) == plug);

    reset();
    boot(/*discovery=*/false);
    connect();
    g_pool[kA] = {"Lamp", kLamp, {}};
    remove(kA);
    run(2);
    expect("a device that never was in Home Assistant: nothing is sent", g_arrived.empty());
}

// Discovery switched off takes everything back, also from a broker that is away at that moment.
static void test_discovery_off() {
    lamp_and_plug();
    expect("the hub's own entity is on the broker",
           keeps("homeassistant/binary_sensor/zhac_bridge_zhac_connection/config"));
    ha_bridge_configure(false, nullptr);
    run(3);
    // <root>/devices/<IEEE>/state stays: with discovery off it is the device's JSON state, which the hub now writes.
    auto only_states = [] {
        for (auto& [t, v] : g_retained) if (t.compare(t.size() - 6, 6, "/state") != 0) return false;
        return true;
    };
    expect("discovery off: configs, values and the hub's entity go", only_states());
    disconnect();
    run();
    connect();
    g_arrived.clear();
    run(2);
    expect("  once", g_arrived.empty());

    for (const bool restart : {false, true}) {
        lamp_and_plug();
        disconnect();
        run();
        ha_bridge_configure(false, nullptr);
        run();
        if (restart) boot(/*discovery=*/false);
        connect();
        run(3);
        expect(restart ? "  also when the hub restarted meanwhile" : "off while the broker was away: gone at the reconnect",
               only_states());
    }

    lamp_and_plug();
    const size_t all = g_retained.size();
    disconnect();
    run();
    ha_bridge_configure(true, "ha");
    run();
    connect();
    run(3);
    bool old = false;
    for (auto& [t, v] : g_retained) old = old || t.compare(0, 14, "homeassistant/") == 0;
    expect("a new prefix set while the broker was away: the old configs go, the new ones come",
           !old && g_retained.size() == all);

    // The hub entity's id is made from the root topic.
    lamp_and_plug();
    g_root = "home";
    disconnect();
    run();
    connect();
    run(3);
    expect("a new root topic: the hub's entity is there once",
           keeps("homeassistant/binary_sensor/zhac_bridge_home_connection/config") &&
               !keeps("homeassistant/binary_sensor/zhac_bridge_zhac_connection/config"));
}

int main() {
    test_root_that_starts_the_prefix();
    test_values_past_a_full_queue();
    test_commands_during_the_pass();
    test_removed_devices();
    test_discovery_off();
    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "passed", g_fail);
    return g_fail ? 1 : 0;
}
