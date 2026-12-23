// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Characterization harness for the device_shadow component's PUBLIC API,
// exercised end-to-end against the REAL device_shadow.cpp + shadow_pipeline.cpp
// linked over the proven zap_store host shims (in-memory NVS + esp/FreeRTOS
// no-ops) and the REAL event_bus + zap_store (both host-buildable). Same shape
// as components/zap_store/test/host and components/rule_store/test/host.
//
// What is covered (all deterministic, single-threaded):
//   • update_optimistic → get_attr/get_attrs round-trip (value + type)
//   • multiple keys / multiple devices (isolation by IEEE) / in-place overwrite
//   • set/get_config round-trip; set_occupancy_timeout / _debounce_ms /
//     _throttle_ms reflected in get_config; find-only vs find-or-create nuance
//   • clear_attrs (empties attrs, keeps slot+config) vs remove (drops the slot)
//   • device_shadow_process: pipeline pass-through upsert (INT/BOOL/STR), the
//     filtered-key drop, _last_seen injection, occupancy-timer arm, and the
//     debounce buffer→flush-on-disable path
//   • throttle: first report at once, the rest held and sent together
//   • the pure pipeline helpers (filter / throttle / debounce-bypass / merge /
//     flush) driven directly with explicit timestamps
//   • persistence: set_config writes a CRC-headed 'c' blob synchronously;
//     restore_from_pool rehydrates config + attrs from seeded NVS blobs; the
//     F26/T27 CRC guards reject a corrupt attr / config blob on load
//
//   • last_seen: restore raises ZapDevice.last_seen to the persisted
//     _last_seen (never lowers it, ignores pre-clock values, rewrites no
//     record); process injects no _last_seen before the clock is set
//   • flush_now writes unsaved attrs synchronously (shutdown / OTA path)
//
// NOT host-testable (documented, timer/task driven — the FreeRTOS timer service
// task and task_shadow sweep do not exist on the host):
//   • debounce/occupancy TIMER FIRING (synthetic occupancy=0 on TTL expiry,
//     the sweep's deferred attr-blob NVS write). We characterize the arm/disarm
//     bookkeeping and the flush-on-config-change path instead.
//
// Characterization only — asserts the component's ACTUAL behavior; it never
// modifies device_shadow. A failing CHECK means a prediction was wrong (fix the
// test) or the contract genuinely drifted (investigate).
#include "device_shadow.h"
#include "event_bus.h"
#include "zap_store.h"
#include "zap_common.h"
#include "zcl_attribute.h"
#include "nvs.h"            // seed / read NVS blobs directly (in-memory stub)
#include "esp_rom_crc.h"    // build valid on-disk CRCs (same fn device_shadow uses)
#include "freertos/queue.h" // stub: g_stub_queue_receives ends a sweep
#include "freertos/task.h"  // stub: g_stub_pinned_task is task_shadow
#include "esp_heap_caps.h"  // stub: g_stub_spiram_fail fails PSRAM allocations

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

// device_shadow reads the wall clock with time(). This definition replaces
// libc's for the whole test binary, so a test can stand before SNTP has set
// the clock (a hub after power-on counts from 1970). 0 = the real clock.
static time_t g_fake_now = 0;
extern "C" time_t time(time_t* t) noexcept {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    const time_t v = g_fake_now ? g_fake_now : ts.tv_sec;
    if (t) *t = v;
    return v;
}

static int s_failures = 0;
#define CHECK(cond, msg) do {                                              \
    if (!(cond)) { s_failures++; printf("  FAIL: %s\n", msg); }            \
    else         { printf("  ok:   %s\n", msg); }                          \
} while (0)

// ── The pipeline helpers are extern "C" in device_shadow.cpp; call directly ──
extern "C" uint8_t shadow_pipeline_filter(const DeviceConfig*, const ZclAttribute*, uint8_t,
                                          ZclAttribute*, uint8_t);
extern "C" bool    shadow_pipeline_throttle_pass(DeviceConfig*, uint32_t*, uint32_t);
extern "C" int8_t  shadow_pipeline_debounce_bypass(const DeviceConfig*, const PendingState*,
                                                   const ZclAttribute*);
extern "C" void    shadow_pipeline_merge_pending(const DeviceConfig*, PendingState*,
                                                 const ZclAttribute*, uint8_t);
extern "C" uint8_t shadow_pipeline_flush_pending(PendingState*, ZclAttribute*, uint8_t);

// NVS stub reset (defined in stubs/nvs_stub.cpp).
extern "C" void nvs_stub_reset(void);
extern "C" int  nvs_stub_null_sem_takes(void);

// ── Mirror of device_shadow.cpp internals needed to seed/inspect NVS ────────
// shadow_key() (base36, 15-char cap) — copied verbatim so seeded blobs land on
// the exact keys restore_from_pool reads.
static void shadow_key(char out[16], char prefix, uint64_t ieee) {
    out[0] = prefix;
    char tmp[16];
    int n = 0;
    do {
        unsigned d = (unsigned)(ieee % 36u);
        ieee /= 36u;
        tmp[n++] = (d < 10) ? (char)('0' + d) : (char)('a' + d - 10);
    } while (ieee);
    int w = 1;
    while (n > 0) out[w++] = tmp[--n];
    out[w] = '\0';
}

// On-disk blob headers (F26 attr / T27 config). Kept in lockstep with
// device_shadow.cpp — a layout drift here should break these tests loudly.
struct __attribute__((packed)) TestShadowBlobHdr { uint8_t ver; uint8_t count; uint16_t _pad; uint32_t crc; };
struct __attribute__((packed)) TestCfgBlobHdr    { uint8_t ver; uint8_t _r0;  uint16_t _pad; uint32_t crc; };
static_assert(sizeof(TestShadowBlobHdr) == 8, "attr blob header must be 8 bytes");
static_assert(sizeof(TestCfgBlobHdr) == 8, "config blob header must be 8 bytes");

// The layout every hub wrote before the z2m-parity widening (2026-12-07), blob
// version 1: fixed 84-byte attr records (key 28, value 48) and a 464-byte
// config (filter keys 28). Spelled out with literals, not ATTR_KEY_MAX /
// ATTR_STR_MAX, so this fixture stays the old format whatever those become.
struct __attribute__((packed)) V1Attr {
    char     key[28];
    uint8_t  val_type, flags;
    uint16_t _pad;
    union { int32_t int_val; char str_val[48]; };
    uint32_t ts;
};
static_assert(sizeof(V1Attr) == 84, "v1 attr record");
struct __attribute__((packed)) V1Config {
    uint32_t debounce_ms, throttle_ms;
    bool     last_seen_enabled, optimistic;
    uint8_t  filtered_count, debounce_ignore_count;
    char     filtered[8][28], debounce_ignore[8][28];
    uint16_t occupancy_timeout_s;
    uint8_t  occupancy_timeout_set, _cfg_pad;
};
static_assert(sizeof(V1Config) == 464, "v1 config");
static constexpr uint8_t kV1BlobVer = 1;

// What the old firmware would have kept of `a` (key and text cut to fit).
static V1Attr to_v1(const ShadowAttr& a) {
    V1Attr r{};
    snprintf(r.key, sizeof(r.key), "%.*s", (int)sizeof(r.key) - 1, a.key);   // cut, as the old firmware did
    r.val_type = a.val_type;
    if (a.val_type == VAL_STR) snprintf(r.str_val, sizeof(r.str_val), "%.*s", (int)sizeof(r.str_val) - 1, a.str_val);
    else r.int_val = a.int_val;
    r.ts = a.ts;
    return r;
}

static void nvs_put(char prefix, uint64_t ieee, const uint8_t* buf, size_t len) {
    nvs_handle_t h;
    nvs_open("zap_shadow", NVS_READWRITE, &h);   // stub is namespace-agnostic
    char key[16];
    shadow_key(key, prefix, ieee);
    nvs_set_blob(h, key, buf, len);
    nvs_commit(h);
    nvs_close(h);
}

// Seed a valid (or, with corrupt=true, CRC-broken) attr blob for `ieee`, in the
// OLD layout (v1): every restore test that seeds one also proves a hub's
// pre-update cache still loads.
static void seed_attr_blob(uint64_t ieee, const ShadowAttr* attrs, uint8_t count, bool corrupt) {
    uint8_t buf[sizeof(TestShadowBlobHdr) + 32 * sizeof(V1Attr)];
    size_t plen = (size_t)count * sizeof(V1Attr);
    for (uint8_t i = 0; i < count; i++) {
        const V1Attr r = to_v1(attrs[i]);
        memcpy(buf + sizeof(TestShadowBlobHdr) + i * sizeof(V1Attr), &r, sizeof(r));
    }
    auto* h  = reinterpret_cast<TestShadowBlobHdr*>(buf);
    h->ver   = kV1BlobVer;
    h->count = count;
    h->_pad  = 0;
    h->crc   = esp_rom_crc32_le(0, buf + sizeof(TestShadowBlobHdr), (uint32_t)plen);
    if (corrupt) h->crc ^= 0xFFFFFFFFu;
    nvs_put('a', ieee, buf, sizeof(TestShadowBlobHdr) + plen);
}

// The same for the config blob: the old 464-byte layout, v1.
static void seed_cfg_blob(uint64_t ieee, const DeviceConfig& cfg, bool corrupt) {
    V1Config v{};
    v.debounce_ms = cfg.debounce_ms;
    v.throttle_ms = cfg.throttle_ms;
    v.last_seen_enabled = cfg.last_seen_enabled;
    v.optimistic = cfg.optimistic;
    v.filtered_count = cfg.filtered_count;
    v.debounce_ignore_count = cfg.debounce_ignore_count;
    for (int i = 0; i < 8; i++) {
        snprintf(v.filtered[i], sizeof(v.filtered[i]), "%.*s", (int)sizeof(v.filtered[i]) - 1, cfg.filtered[i]);
        snprintf(v.debounce_ignore[i], sizeof(v.debounce_ignore[i]), "%.*s", (int)sizeof(v.debounce_ignore[i]) - 1,
                 cfg.debounce_ignore[i]);
    }
    v.occupancy_timeout_s = cfg.occupancy_timeout_s;
    v.occupancy_timeout_set = cfg.occupancy_timeout_set;
    uint8_t buf[sizeof(TestCfgBlobHdr) + sizeof(V1Config)];
    memcpy(buf + sizeof(TestCfgBlobHdr), &v, sizeof(v));
    auto* h = reinterpret_cast<TestCfgBlobHdr*>(buf);
    h->ver  = kV1BlobVer;
    h->_r0  = 0;
    h->_pad = 0;
    h->crc  = esp_rom_crc32_le(0, buf + sizeof(TestCfgBlobHdr), (uint32_t)sizeof(V1Config));
    if (corrupt) h->crc ^= 0xFFFFFFFFu;
    nvs_put('c', ieee, buf, sizeof(buf));
}

// The raw 'a' / 'c' blob of `ieee` (empty: none).
static std::vector<uint8_t> raw_blob(char prefix, uint64_t ieee) {
    nvs_handle_t h;
    nvs_open("zap_shadow", NVS_READWRITE, &h);
    char k[16];
    shadow_key(k, prefix, ieee);
    size_t len = 0;
    std::vector<uint8_t> buf;
    if (nvs_get_blob(h, k, nullptr, &len) == ESP_OK) {
        buf.resize(len);
        if (nvs_get_blob(h, k, buf.data(), &len) != ESP_OK) buf.clear();
    }
    nvs_close(h);
    return buf;
}

// Every attr of an attr blob, v1 (84-byte records) or v2 (variable records:
// key length, key, type, then a length + text or a 4-byte int). False when
// the blob does not parse.
static bool parse_attr_blob(const std::vector<uint8_t>& buf, std::vector<ShadowAttr>* out) {
    if (buf.size() < sizeof(TestShadowBlobHdr)) return false;
    TestShadowBlobHdr hdr;
    memcpy(&hdr, buf.data(), sizeof(hdr));
    const uint8_t* p   = buf.data() + sizeof(hdr);
    const uint8_t* end = buf.data() + buf.size();
    if (esp_rom_crc32_le(0, p, (uint32_t)(end - p)) != hdr.crc) return false;
    out->clear();
    const unsigned count = hdr.ver == 3 ? hdr.count | (hdr._pad << 8) : hdr.count;   // v3: 16-bit count (W6-T2)
    for (unsigned i = 0; i < count; i++) {
        ShadowAttr a{};
        if (hdr.ver == kV1BlobVer) {
            if (end - p < (long)sizeof(V1Attr)) return false;
            V1Attr r;
            memcpy(&r, p, sizeof(r));
            p += sizeof(r);
            snprintf(a.key, sizeof(a.key), "%.*s", (int)sizeof(r.key), r.key);
            a.val_type = r.val_type;
            if (r.val_type == VAL_STR) snprintf(a.str_val, sizeof(a.str_val), "%.*s", (int)sizeof(r.str_val), r.str_val);
            else a.int_val = r.int_val;
            a.ts = r.ts;
        } else if (hdr.ver == 2 || hdr.ver == 3) {
            if (end - p < 1) return false;
            const uint8_t kb = *p++;                 // key length; bit 7: "maybe cut by the old firmware"
            const uint8_t kl = kb & 0x7F;
            a.flags = kb >> 7;
            if (kl == 0 || kl >= ATTR_KEY_MAX || end - p < kl + 1) return false;
            memcpy(a.key, p, kl);
            p += kl;
            a.val_type = *p++;
            if (a.val_type == VAL_STR) {
                if (end - p < 1) return false;
                const uint8_t sl = *p++;
                if (sl >= ATTR_STR_MAX || end - p < sl) return false;
                memcpy(a.str_val, p, sl);
                p += sl;
            } else {
                if (end - p < 4) return false;
                int32_t v;
                memcpy(&v, p, 4);
                a.int_val = v;
                p += 4;
            }
        } else {
            return false;
        }
        out->push_back(a);
    }
    return p == end;
}

// Read back a config blob device_shadow wrote (to prove synchronous persist).
static bool read_cfg_blob(uint64_t ieee, DeviceConfig* out) {
    nvs_handle_t h;
    nvs_open("zap_shadow", NVS_READWRITE, &h);
    char key[16];
    shadow_key(key, 'c', ieee);
    uint8_t buf[sizeof(TestCfgBlobHdr) + sizeof(DeviceConfig)];
    size_t len = sizeof(buf);
    esp_err_t e = nvs_get_blob(h, key, buf, &len);
    nvs_close(h);
    if (e != ESP_OK || len != sizeof(buf)) return false;
    memcpy(out, buf + sizeof(TestCfgBlobHdr), sizeof(DeviceConfig));
    return true;
}

// Find `key` in the attr blob device_shadow wrote for `ieee` (false: no blob,
// or the key is not in it).
static bool read_attr_blob(uint64_t ieee, const char* key, ShadowAttr* out) {
    std::vector<ShadowAttr> all;
    if (!parse_attr_blob(raw_blob('a', ieee), &all)) return false;
    for (const ShadowAttr& a : all)
        if (strncmp(a.key, key, ATTR_KEY_MAX) == 0) { *out = a; return true; }
    return false;
}

// Restore `ieee` from the blobs another device left on flash, the way a boot
// restores a device from its own: the round trip of what device_shadow wrote.
static void restore_from_blobs_of(uint64_t from, uint64_t ieee) {
    for (char prefix : {'a', 'c'}) {
        const std::vector<uint8_t> b = raw_blob(prefix, from);
        if (!b.empty()) nvs_put(prefix, ieee, b.data(), b.size());
    }
    ZapDevice d{};
    d.ieee_addr = ieee;
    device_shadow_restore_from_pool(&d, 1);
}

// ── Small helpers ───────────────────────────────────────────────────────────
static bool keyeq(const char* a, const char* b) { return strncmp(a, b, ATTR_KEY_MAX) == 0; }

// update_optimistic uses find_entry (NOT find_or_create): the entry must exist
// first. A device becomes known via set_config (mirrors the SPA configuring a
// device before optimistic command writes land). Zeroed config = no _last_seen
// injection, no debounce/throttle — so attr_count reflects only what we write.
static void make_known(uint64_t ieee) {
    DeviceConfig c{};
    c.last_seen_enabled = false;
    device_shadow_set_config(ieee, &c);
}

static ShadowAttr make_attr(const char* key, uint8_t val_type, int32_t int_val, uint32_t ts) {
    ShadowAttr a{};
    strncpy(a.key, key, ATTR_KEY_MAX - 1);
    a.key[ATTR_KEY_MAX - 1] = '\0';
    a.val_type = val_type;
    a.int_val  = int_val;
    a.ts       = ts;
    return a;
}

// One pass of the REAL task_shadow sweep (device_shadow_init handed its entry to the task stub): its loop starts over
// with a queue receive, which the stub then ends. The tick stays 0, so the sweep's wait never runs out: only a device
// marked to be written now is written.
static void run_one_sweep() {
    g_stub_queue_receives = 1;
    try { g_stub_pinned_task(nullptr); } catch (const StubStop&) {}
    g_stub_queue_receives = -1;
}

int main() {
    printf("test_device_shadow (public API + pipeline over in-memory NVS)\n");

    // Before init: the P4 main-core starts simple_rules (which seeds rule memory
    // through get_attr) before device_shadow_init. The mutex does not exist yet.
    {
        ShadowAttr o{};
        CHECK(!device_shadow_get_attr(0x00A1ULL, "state", &o) && nvs_stub_null_sem_takes() == 0,
              "get_attr before init: false, without taking the not-yet-created mutex");
    }

    // A hub updated from the firmware before the z2m-parity widening: shadow NVS
    // format v9, its blobs in the old 84-byte layout. Seeded before the one init.
    const uint64_t kOldHub = 0x00158D00000C2901ULL;
    {
        nvs_handle_t h;
        nvs_open("zap_shadow", NVS_READWRITE, &h);
        nvs_set_u8(h, "ver", 9);
        nvs_close(h);
        ShadowAttr old[2] = { make_attr("temperature_setpoint_hold", VAL_INT, 30, 5),
                              make_attr("mode", VAL_STR, 0, 5) };
        snprintf(old[1].str_val, sizeof(old[1].str_val), "%s", "eco");
        seed_attr_blob(kOldHub, old, 2, false);
    }

    // Lifecycle: init once. device_shadow_init allocates the table, opens the
    // shadow NVS namespace and stamps the schema version; the housekeeping task
    // it spawns is a no-op on the host (see stubs/freertos/task.h).
    device_shadow_init();
    event_bus_init();   // publishes with zero subscribers are safe no-ops
    zap_store_init();   // linked so G14 can see that restore writes no device record

    // ── G0 old_hub_keeps_cache: the update to format v10 wipes nothing ───────
    {
        printf("\nG0 old_hub_keeps_cache\n");
        nvs_handle_t h;
        nvs_open("zap_shadow", NVS_READWRITE, &h);
        uint8_t ver = 0;
        nvs_get_u8(h, "ver", &ver);
        nvs_close(h);
        CHECK(ver == 10, "the v9 namespace is marked v10");
        ZapDevice d{};
        d.ieee_addr = kOldHub;
        device_shadow_restore_from_pool(&d, 1);
        ShadowAttr o{};
        CHECK(device_shadow_get_attr(kOldHub, "temperature_setpoint_hold", &o) && o.int_val == 30,
              "its v1 blob, written before the update, still loads (no wipe)");
        CHECK(device_shadow_get_attr(kOldHub, "mode", &o) && strcmp(o.str_val, "eco") == 0,
              "a text value of it too");
    }

    // ── G1: update_optimistic → get_attr/get_attrs round-trip ──────────────
    {
        printf("\nG1 optimistic writes + reads\n");
        const uint64_t A = 0x00A1ULL;
        make_known(A);

        ShadowAttr o{};
        CHECK(!device_shadow_get_attr(A, "state", &o), "no attr before first write");

        device_shadow_update_optimistic(A, "state", VAL_BOOL, 1);
        CHECK(device_shadow_get_attr(A, "state", &o), "get_attr finds written key");
        CHECK(o.val_type == VAL_BOOL && o.int_val == 1, "state round-trips value+type (BOOL 1)");

        device_shadow_update_optimistic(A, "level", VAL_INT, 200);
        CHECK(device_shadow_get_attr(A, "level", &o) && o.int_val == 200 && o.val_type == VAL_INT,
              "second key round-trips (INT 200)");

        device_shadow_update_optimistic(A, "temperature", VAL_FLOAT, 2350);
        CHECK(device_shadow_get_attr(A, "temperature", &o) && o.int_val == 2350 && o.val_type == VAL_FLOAT,
              "FLOAT attr keeps raw x100 int + VAL_FLOAT tag");

        ShadowAttr all[8]{};
        uint8_t n = device_shadow_get_attrs(A, all, 8);
        CHECK(n == 3, "get_attrs returns all three attrs for the device");

        CHECK(device_shadow_get_attrs(A, all, 1) == 1, "get_attrs honours max_count clamp");
    }

    // ── G2: in-place overwrite (no slot growth) ────────────────────────────
    {
        printf("\nG2 overwrite in place\n");
        const uint64_t A = 0x00A1ULL;   // same device from G1
        device_shadow_update_optimistic(A, "level", VAL_INT, 50);
        ShadowAttr o{};
        CHECK(device_shadow_get_attr(A, "level", &o) && o.int_val == 50,
              "re-writing an existing key updates the value");
        ShadowAttr all[8]{};
        CHECK(device_shadow_get_attrs(A, all, 8) == 3, "overwrite did NOT add a new slot (still 3)");
    }

    // ── G2b: optimistic write EMITS SHADOW_OPTIMISTIC (the HAP → cloud/local
    //    push) but NOT ZCL_ATTR (which the rule engine subscribes to). Without
    //    this event a no-report device (Tuya LED) never reflects a command-
    //    driven change past the P4 cache — the cloud webUI stays stale.
    //    This harness's queue stub is a no-op (event *delivery* is covered in
    //    the event_bus suite), so probe the publish synchronously via a
    //    subscriber FILTER — it runs in the publisher's task, before the
    //    (stubbed) enqueue, so it observes the emit without a live queue.
    {
        printf("\nG2b optimistic emit: SHADOW_OPTIMISTIC yes, ZCL_ATTR no\n");
        const uint64_t A = 0x00A1ULL;   // known device from G1

        ZclAttrEvent got{};
        int opt_seen = 0, zcl_seen = 0;
        auto noop = [](const Event&){};
        EventSubHandle opt = event_bus_subscribe(EventType::SHADOW_OPTIMISTIC, noop,
            [&](const Event& e){ opt_seen++; got = *reinterpret_cast<const ZclAttrEvent*>(e.data); return false; });
        EventSubHandle zcl = event_bus_subscribe(EventType::ZCL_ATTR, noop,
            [&](const Event&){ zcl_seen++; return false; });

        device_shadow_update_optimistic(A, "state", VAL_BOOL, 1);
        CHECK(opt_seen == 1, "optimistic write publishes exactly one SHADOW_OPTIMISTIC event");
        CHECK(got.ieee == A && strcmp(got.key, "state") == 0 &&
              got.val_type == VAL_BOOL && got.int_val == 1,
              "SHADOW_OPTIMISTIC payload carries ieee/key/type/value");
        CHECK(zcl_seen == 0, "optimistic write emits NO ZCL_ATTR (rule engine won't self-trigger)");

        device_shadow_update_optimistic(0x0DEADULL, "state", VAL_BOOL, 1);  // unknown → find-only
        CHECK(opt_seen == 1, "unknown device: no optimistic emit");

        event_bus_unsubscribe(opt);   // filters capture block-locals — remove before they dangle
        event_bus_unsubscribe(zcl);
    }

    // ── G2d: one report, several attrs -> one ZCL_ATTR event each, the last
    //    marked (more == 0), so a per-report consumer (the MQTT full state,
    //    research 2026-11-18 A12) publishes once per report, not per attr.
    {
        printf("\nG2d report batch: more=1 on all but the last event\n");
        const uint64_t A = 0x2D2DULL;   // its own device: later groups count G1's attrs
        make_known(A);
        uint8_t more[4] = {9, 9, 9, 9};
        int seen = 0;
        auto noop = [](const Event&){};
        EventSubHandle zcl = event_bus_subscribe(EventType::ZCL_ATTR, noop,
            [&](const Event& e){
                if (seen < 4) more[seen] = reinterpret_cast<const ZclAttrEvent*>(e.data)->more;
                seen++;
                return false;
            });
        ZclAttribute r[3]{};
        zcl_attr_set_int(&r[0], "temperature", 2150, VAL_FLOAT);
        zcl_attr_set_int(&r[1], "humidity", 4800, VAL_FLOAT);
        zcl_attr_set_int(&r[2], "battery", 90);
        device_shadow_process_ieee(A, r, 3);
        CHECK(seen == 3, "three attrs, three events");
        CHECK(more[0] == 1 && more[1] == 1 && more[2] == 0, "more = 1, 1, 0");
        seen = 0;
        device_shadow_process_ieee(A, r + 2, 1);
        CHECK(seen == 1 && more[0] == 0, "a one-attr report: more = 0");
        event_bus_unsubscribe(zcl);
    }

    // ── G2c: the string twin of G2b — a string optimistic write (a colour pick:
    //    color_hex / color_mode, which many lights never report back) stores
    //    VAL_STR and emits SHADOW_OPTIMISTIC only. Same probes as G2b. (Named
    //    G2c, not G3: G3 below is the multi-device isolation block.) A device of
    //    its own, so the attr counts the later blocks pin on A stay as they were.
    {
        printf("\nG2c string optimistic write: VAL_STR stored, SHADOW_OPTIMISTIC yes, ZCL_ATTR no\n");
        const uint64_t K = 0x0A10ULL;
        make_known(K);

        ZclAttrEvent got{};
        int opt_seen = 0, zcl_seen = 0;
        auto noop = [](const Event&){};
        EventSubHandle opt = event_bus_subscribe(EventType::SHADOW_OPTIMISTIC, noop,
            [&](const Event& e){ opt_seen++; got = *reinterpret_cast<const ZclAttrEvent*>(e.data); return false; });
        EventSubHandle zcl = event_bus_subscribe(EventType::ZCL_ATTR, noop,
            [&](const Event&){ zcl_seen++; return false; });

        device_shadow_update_optimistic_str(K, "color_hex", "#ff8a3d");
        ShadowAttr o{};
        CHECK(device_shadow_get_attr(K, "color_hex", &o) && o.val_type == VAL_STR &&
              strcmp(o.str_val, "#ff8a3d") == 0, "G2c: optimistic string stored as VAL_STR");
        CHECK(opt_seen == 1, "string optimistic write publishes exactly one SHADOW_OPTIMISTIC event");
        CHECK(got.ieee == K && strcmp(got.key, "color_hex") == 0 && got.val_type == VAL_STR &&
              strcmp(got.str_val, "#ff8a3d") == 0,
              "SHADOW_OPTIMISTIC payload carries ieee/key/type/text");
        CHECK(zcl_seen == 0, "string optimistic write emits NO ZCL_ATTR (rule engine won't self-trigger)");

        ShadowAttr all[8]{};
        device_shadow_update_optimistic_str(K, "color_hex", "#00ff00");
        CHECK(device_shadow_get_attr(K, "color_hex", &o) && strcmp(o.str_val, "#00ff00") == 0 &&
              device_shadow_get_attrs(K, all, 8) == 1,
              "re-writing a string key replaces the text in place (still one slot)");
        CHECK(opt_seen == 2, "second string write publishes a second event");

        device_shadow_update_optimistic_str(0x0DEADULL, "color_hex", "#ff8a3d");   // unknown → find-only
        device_shadow_update_optimistic_str(K, nullptr, "#ff8a3d");                  // no key
        device_shadow_update_optimistic_str(K, "color_hex", nullptr);                // no text
        CHECK(opt_seen == 2 && device_shadow_get_attr(K, "color_hex", &o) && strcmp(o.str_val, "#00ff00") == 0,
              "unknown device / null key / null text: no emit, nothing stored");

        event_bus_unsubscribe(opt);   // filters capture block-locals — remove before they dangle
        event_bus_unsubscribe(zcl);
    }

    // ── G3: isolation by IEEE + unknown-device reads ───────────────────────
    {
        printf("\nG3 multi-device isolation\n");
        const uint64_t A = 0x00A1ULL;
        const uint64_t B = 0x00B2ULL;
        make_known(B);
        device_shadow_update_optimistic(B, "humidity", VAL_FLOAT, 5000);

        ShadowAttr o{};
        ShadowAttr all[8]{};
        CHECK(device_shadow_get_attr(B, "humidity", &o) && o.int_val == 5000, "B has its own attr");
        CHECK(!device_shadow_get_attr(A, "humidity", &o), "A does NOT see B's attr");
        CHECK(!device_shadow_get_attr(B, "level", &o), "B does NOT see A's attr");
        CHECK(device_shadow_get_attrs(A, all, 0) == 0, "get_attrs with max_count=0 returns 0");

        CHECK(device_shadow_get_attrs(A, all, 8) == 3, "A still has exactly its 3 attrs");
        CHECK(device_shadow_get_attrs(B, all, 8) == 1, "B has exactly its 1 attr");

        const uint64_t U = 0x0DEADULL;
        CHECK(device_shadow_get_attrs(U, all, 8) == 0, "unknown IEEE get_attrs returns 0");
        CHECK(!device_shadow_get_attr(U, "state", &all[0]), "unknown IEEE get_attr returns false");
        device_shadow_update_optimistic(U, "state", VAL_INT, 1);   // no entry → no-op
        CHECK(device_shadow_get_attrs(U, all, 8) == 0,
              "update_optimistic on an unknown IEEE creates nothing (find-only)");
    }

    // ── G4: config CRUD + setters + find-only vs find-or-create ─────────────
    {
        printf("\nG4 config CRUD + setters\n");
        const uint64_t C = 0x00C3ULL;
        DeviceConfig cfg{};
        cfg.debounce_ms         = 500;
        cfg.throttle_ms         = 250;
        cfg.last_seen_enabled   = true;
        cfg.optimistic          = true;
        cfg.occupancy_timeout_s = 60;
        cfg.filtered_count      = 1;
        strncpy(cfg.filtered[0], "linkquality", ATTR_KEY_MAX - 1);
        cfg.debounce_ignore_count = 1;
        strncpy(cfg.debounce_ignore[0], "action", ATTR_KEY_MAX - 1);

        CHECK(device_shadow_set_config(C, &cfg), "set_config on a new IEEE returns true (creates entry)");

        DeviceConfig got{};
        CHECK(device_shadow_get_config(C, &got), "get_config returns true for a known device");
        CHECK(got.debounce_ms == 500 && got.throttle_ms == 250 && got.occupancy_timeout_s == 60,
              "config scalars round-trip");
        CHECK(got.last_seen_enabled && got.optimistic, "config bools round-trip");
        CHECK(got.filtered_count == 1 && keyeq(got.filtered[0], "linkquality"),
              "filtered list round-trips");
        CHECK(got.debounce_ignore_count == 1 && keyeq(got.debounce_ignore[0], "action"),
              "debounce_ignore list round-trips");

        DeviceConfig none{};
        CHECK(!device_shadow_get_config(0x0DEADULL, &none), "get_config on unknown IEEE returns false");

        // Setters mutate + persist; verify via get_config.
        CHECK(device_shadow_set_occupancy_timeout(C, 120), "set_occupancy_timeout on known device true");
        CHECK(device_shadow_get_config(C, &got) && got.occupancy_timeout_s == 120,
              "occupancy timeout updated");

        CHECK(device_shadow_set_throttle_ms(C, 999), "set_throttle_ms true");
        CHECK(device_shadow_get_config(C, &got) && got.throttle_ms == 999, "throttle updated");

        CHECK(device_shadow_set_debounce_ms(C, 0), "set_debounce_ms true");
        CHECK(device_shadow_get_config(C, &got) && got.debounce_ms == 0, "debounce updated to 0");

        // find-only vs find-or-create nuance:
        CHECK(!device_shadow_set_occupancy_timeout(0xBEEFULL, 30),
              "set_occupancy_timeout on unknown IEEE returns false (find-only)");
        CHECK(device_shadow_set_debounce_ms(0xBEE5ULL, 0),
              "set_debounce_ms on unknown IEEE returns true (find-or-create)");
        CHECK(device_shadow_get_config(0xBEE5ULL, &got),
              "set_debounce_ms created the entry");
        CHECK(device_shadow_set_throttle_ms(0xBEE6ULL, 100),
              "set_throttle_ms on unknown IEEE returns true (find-or-create)");
    }

    // ── G5: clear_attrs vs remove ──────────────────────────────────────────
    {
        printf("\nG5 clear_attrs vs remove\n");
        const uint64_t D = 0x00D4ULL;
        DeviceConfig dcfg{};
        dcfg.occupancy_timeout_s = 42;
        device_shadow_set_config(D, &dcfg);
        device_shadow_update_optimistic(D, "state", VAL_BOOL, 1);
        ShadowAttr all[8]{};
        CHECK(device_shadow_get_attrs(D, all, 8) == 1, "device has one attr before clear");

        device_shadow_clear_attrs(D);
        CHECK(device_shadow_get_attrs(D, all, 8) == 0, "clear_attrs empties the attr cache");
        DeviceConfig got{};
        CHECK(device_shadow_get_config(D, &got), "clear_attrs KEEPS the entry (get_config still true)");
        CHECK(got.occupancy_timeout_s == 42, "clear_attrs KEEPS the config");

        device_shadow_remove(D);
        CHECK(!device_shadow_get_config(D, &got), "remove drops the entry entirely (get_config false)");
        CHECK(device_shadow_get_attrs(D, all, 8) == 0, "removed device has no attrs");

        device_shadow_remove(0x0DEADULL);      // unknown — must not crash
        CHECK(true, "remove(unknown IEEE) is a safe no-op");
        device_shadow_clear_attrs(0x0DEADULL); // unknown — must not crash
        CHECK(true, "clear_attrs(unknown IEEE) is a safe no-op");
    }

    // ── G6: device_shadow_process — pipeline pass-through + STR + _last_seen ─
    {
        printf("\nG6 process: upsert + filter + last_seen\n");
        const uint64_t P = 0x00E5ULL;
        DeviceConfig pc{};
        pc.last_seen_enabled = false;
        device_shadow_set_config(P, &pc);

        ZapDevice dev{};
        dev.ieee_addr = P;

        ZclAttribute a[2]{};
        zcl_attr_set_int(&a[0], "state", 1, VAL_BOOL);
        zcl_attr_set_str(&a[1], "action", "toggle");
        device_shadow_process(&dev, a, 2);

        ShadowAttr o{};
        CHECK(device_shadow_get_attr(P, "state", &o) && o.int_val == 1 && o.val_type == VAL_BOOL,
              "process upserts an INT/BOOL attr");
        CHECK(device_shadow_get_attr(P, "action", &o) && o.val_type == VAL_STR &&
              strcmp(o.str_val, "toggle") == 0, "process upserts a STR attr (string round-trip)");

        // Now enable a filter and confirm the filtered key is dropped.
        DeviceConfig fc{};
        fc.last_seen_enabled = false;
        fc.filtered_count    = 1;
        strncpy(fc.filtered[0], "linkquality", ATTR_KEY_MAX - 1);
        device_shadow_set_config(P, &fc);

        ZclAttribute f[2]{};
        zcl_attr_set_int(&f[0], "battery", 80);
        zcl_attr_set_int(&f[1], "linkquality", 120);
        device_shadow_process(&dev, f, 2);
        CHECK(device_shadow_get_attr(P, "battery", &o) && o.int_val == 80,
              "process keeps an unfiltered attr");
        CHECK(!device_shadow_get_attr(P, "linkquality", &o),
              "process drops a filtered attr (shadow_pipeline_filter)");

        // last_seen injection when enabled.
        const uint64_t Q = 0x00E6ULL;
        DeviceConfig qc{};
        qc.last_seen_enabled = true;
        device_shadow_set_config(Q, &qc);
        ZapDevice qdev{};
        qdev.ieee_addr = Q;
        ZclAttribute qa[1]{};
        zcl_attr_set_int(&qa[0], "state", 1, VAL_BOOL);
        device_shadow_process(&qdev, qa, 1);
        CHECK(device_shadow_get_attr(Q, "_last_seen", &o),
              "process injects synthetic _last_seen when last_seen_enabled");
    }

    // ── G7: process debounce buffer → flush-on-disable ─────────────────────
    {
        printf("\nG7 debounce buffering\n");
        const uint64_t R = 0x00E7ULL;
        device_shadow_set_debounce_ms(R, 1000);   // creates entry, debounce on

        ZapDevice rdev{};
        rdev.ieee_addr = R;
        ZclAttribute ra[1]{};
        zcl_attr_set_int(&ra[0], "brightness", 128);
        device_shadow_process(&rdev, ra, 1);

        ShadowAttr o{};
        CHECK(!device_shadow_get_attr(R, "brightness", &o),
              "debounced attr is buffered in pending, NOT yet visible");

        device_shadow_set_debounce_ms(R, 0);       // flushes pending under old window
        CHECK(device_shadow_get_attr(R, "brightness", &o) && o.int_val == 128,
              "disabling debounce flushes the buffered attr into the cache");
    }

    // ── G7b: throttle: one update per window, nothing lost ─────────────────
    // _TZE200_mja3fuja sends one key per frame, ~40 ms apart: dropping every frame inside the window kept 2 % of co2.
    {
        printf("\nG7b throttle\n");
        const uint64_t R = 0x07B7ULL;
        make_known(R);
        std::vector<std::string> sent;   // "key=value" of each published attribute
        EventSubHandle hs = event_bus_subscribe(EventType::ZCL_ATTR, [](const Event&){}, [&](const Event& ev) {
            const ZclAttrEvent& z = *reinterpret_cast<const ZclAttrEvent*>(ev.data);
            if (z.ieee == R) sent.push_back(std::string(z.key) + "=" + std::to_string(z.int_val));
            return false;
        });
        ZapDevice dev{};
        dev.ieee_addr = R;
        auto report = [&](TickType_t at, const char* key, int32_t v) {
            g_stub_ticks = at;
            ZclAttribute a{};
            zcl_attr_set_int(&a, key, v);
            device_shadow_process(&dev, &a, 1);
        };
        auto value = [&](const char* key) {
            ShadowAttr o{};
            return device_shadow_get_attr(R, key, &o) ? o.int_val : -1;
        };
        // The window's timer fires; its message goes by the sweep (the queue is a stub).
        auto window_ends = [&](TickType_t at) {
            g_stub_ticks = at;
            g_stub_queue_send_fails = true;
            if (g_stub_last_timer_cb) g_stub_last_timer_cb(nullptr);
            g_stub_queue_send_fails = false;
            run_one_sweep();
        };

        g_stub_last_timer_cb = nullptr;
        device_shadow_set_throttle_ms(R, 500);
        report(10000, "co2", 400);
        CHECK(value("co2") == 400 && sent.size() == 1, "the first report passes at once");
        const int arms = g_stub_change_period_calls;
        report(10040, "voc", 7);
        report(10080, "formaldehyd", 2);
        report(10120, "co2", 410);
        report(10160, "co2", 420);
        CHECK(sent.size() == 1 && value("voc") == -1, "the rest of the window is held");
        CHECK(g_stub_change_period_calls == arms + 1 && g_stub_last_period >= 460 && g_stub_last_period <= 462,
              "  until 500 ms after the first (one timer, not restarted by each report)");
        window_ends(10500);
        CHECK(value("voc") == 7 && value("formaldehyd") == 2 && value("co2") == 420, "then every key has its last value");
        CHECK(sent == (std::vector<std::string>{"co2=400", "voc=7", "formaldehyd=2", "co2=420"}), "  published once each");
        report(10540, "co2", 430);
        CHECK(value("co2") == 420 && g_stub_last_period >= 460 && g_stub_last_period <= 462,
              "the next window counts from that update");
        window_ends(11000);
        report(11600, "co2", 440);
        CHECK(value("co2") == 440, "after a quiet window a report passes at once");

        // A value the hub sets itself is newer than the one held back.
        report(11650, "setpoint", 20);
        report(11660, "voc", 9);
        device_shadow_update_optimistic(R, "setpoint", VAL_INT, 22);
        window_ends(12100);
        CHECK(value("setpoint") == 22 && value("voc") == 9, "a held report does not undo a later command");

        report(12105, "voc", 11);
        device_shadow_remove_attr(R, "voc");
        window_ends(12106);
        CHECK(value("voc") == -1, "nor bring back a key the hub dropped");

        // More keys than the buffer holds: they go out early.
        for (int i = 0; i < 40; i++) report(12110 + i, ("k" + std::to_string(i)).c_str(), i);
        window_ends(13000);
        bool all = true;
        for (int i = 0; i < 40; i++) all = all && value(("k" + std::to_string(i)).c_str()) == i;
        CHECK(all, "40 keys in one window: none lost");

        // A device with many keys per frame: a key already held takes no new room.
        ZclAttribute wide[20]{};
        for (int i = 0; i < 20; i++) zcl_attr_set_int(&wide[i], ("w" + std::to_string(i)).c_str(), 0);
        g_stub_ticks = 14000;
        device_shadow_process(&dev, wide, 20);   // passes: the window before is over
        sent.clear();
        for (int f = 1; f <= 5; f++) {
            for (auto& w : wide) w.int_val = f;
            g_stub_ticks = 14000 + f * 50;
            device_shadow_process(&dev, wide, 20);
        }
        CHECK(sent.empty(), "20 keys per frame: held as well");
        window_ends(14500);
        CHECK(sent.size() == 20 && value("w19") == 5, "  and sent once, the last values");

        // The end of the window got lost on its way: the next report after it notices.
        report(14600, "co2", 445);
        report(15200, "co2", 446);   // past 15000, and no window_ends()
        run_one_sweep();
        CHECK(value("co2") == 446, "a lost end of the window does not silence the device");

        // The hub's echo of a command that equals the held report: the report still reaches the rules (ZCL_ATTR).
        report(15210, "state", 1);
        device_shadow_update_optimistic(R, "state", VAL_INT, 1);
        sent.clear();
        window_ends(15700);
        CHECK(sent == (std::vector<std::string>{"state=1"}), "a held report equal to the command's echo is still published");

        // device_shadow_keep of the value the cache has already: the older held one goes all the same.
        report(15710, "mode", 1);
        window_ends(16200);
        report(16210, "mode", 2);
        ZclAttribute kept{};
        zcl_attr_set_int(&kept, "mode", 1);
        device_shadow_keep(R, &kept);
        window_ends(16700);
        CHECK(value("mode") == 1, "a kept value wins over a held report");

        report(16710, "co2", 450);
        device_shadow_set_throttle_ms(R, 0);
        CHECK(value("co2") == 450, "switched off: what was held goes out");
        report(16720, "co2", 460);
        CHECK(value("co2") == 460, "  and reports pass again");

        device_shadow_set_throttle_ms(R, 500);
        report(17000, "co2", 470);
        g_stub_change_period_fails = true;   // the window's timer does not start
        report(17010, "co2", 480);
        g_stub_change_period_fails = false;
        run_one_sweep();
        CHECK(value("co2") == 480, "no timer: the sweep sends it");

        device_shadow_set_throttle_ms(R, 500);
        g_stub_spiram_fail = true;
        report(18000, "co2", 490);
        report(18010, "co2", 500);
        g_stub_spiram_fail = false;
        CHECK(value("co2") == 500, "no memory to hold reports: they pass");

        // A new debounce time counts from the next report: the timer of the old one is not used again.
        device_shadow_set_throttle_ms(R, 0);
        device_shadow_set_debounce_ms(R, 500);
        report(19000, "co2", 510);
        device_shadow_set_debounce_ms(R, 2000);
        g_stub_last_timer_cb = nullptr;
        report(19010, "co2", 520);
        CHECK(g_stub_last_timer_cb != nullptr, "debounce 500 -> 2000: a timer of the new length");

        event_bus_unsubscribe(hs);
        device_shadow_remove(R);
        g_stub_ticks = 0;
    }

    // ── G8: process occupancy-timer arm/disarm (fire not host-testable) ────
    {
        printf("\nG8 occupancy timer arm/disarm\n");
        const uint64_t S = 0x00E8ULL;
        device_shadow_set_debounce_ms(S, 0);       // create entry (debounce off)
        CHECK(device_shadow_set_occupancy_timeout(S, 30), "set occupancy timeout 30s");

        ZapDevice sdev{};
        sdev.ieee_addr = S;
        ZclAttribute occ[1]{};
        zcl_attr_set_int(&occ[0], "occupancy", 1, VAL_BOOL);
        device_shadow_process(&sdev, occ, 1);      // arms the TTL timer (stub) + upserts

        ShadowAttr o{};
        CHECK(device_shadow_get_attr(S, "occupancy", &o) && o.int_val == 1,
              "occupancy=1 upserted and TTL timer armed without crashing");

        CHECK(device_shadow_set_occupancy_timeout(S, 0), "disable occupancy timeout");
        DeviceConfig got{};
        CHECK(device_shadow_get_config(S, &got) && got.occupancy_timeout_s == 0,
              "occupancy timeout cleared in config");
    }

    // ── G9: pure pipeline helpers (direct, deterministic) ──────────────────
    {
        printf("\nG9 pipeline helpers\n");

        // filter
        DeviceConfig fc{};
        fc.filtered_count = 1;
        strncpy(fc.filtered[0], "linkquality", ATTR_KEY_MAX - 1);
        ZclAttribute in[3]{};
        zcl_attr_set_int(&in[0], "state", 1);
        zcl_attr_set_int(&in[1], "linkquality", 5);
        zcl_attr_set_int(&in[2], "battery", 90);
        ZclAttribute out[3]{};
        uint8_t n = shadow_pipeline_filter(&fc, in, 3, out, 3);
        CHECK(n == 2, "filter drops exactly the filtered key");
        CHECK(keyeq(out[0].key, "state") && keyeq(out[1].key, "battery"),
              "filter preserves survivor order");
        CHECK(shadow_pipeline_filter(&fc, in, 3, out, 1) == 1, "filter honours max_out clamp");

        // throttle
        DeviceConfig tc{};
        tc.throttle_ms = 1000;
        uint32_t last = 0;
        CHECK(shadow_pipeline_throttle_pass(&tc, &last, 5000) == true,  "throttle: first report passes");
        CHECK(shadow_pipeline_throttle_pass(&tc, &last, 5500) == false, "throttle: within window blocked");
        CHECK(shadow_pipeline_throttle_pass(&tc, &last, 6000) == true,  "throttle: window elapsed passes");
        DeviceConfig tc0{};
        tc0.throttle_ms = 0;
        uint32_t l2 = 12345;
        CHECK(shadow_pipeline_throttle_pass(&tc0, &l2, 7) == true, "throttle disabled always passes");

        // debounce bypass
        DeviceConfig dc{};
        dc.debounce_ignore_count = 1;
        strncpy(dc.debounce_ignore[0], "action", ATTR_KEY_MAX - 1);
        PendingState ps{};
        ZclAttribute at_state{};
        zcl_attr_set_int(&at_state, "state", 1);
        CHECK(shadow_pipeline_debounce_bypass(&dc, &ps, &at_state) == -1,
              "bypass: non-ignored key debounces (-1)");
        ZclAttribute at_act{};
        zcl_attr_set_int(&at_act, "action", 1);
        CHECK(shadow_pipeline_debounce_bypass(&dc, &ps, &at_act) == 0,
              "bypass: ignored key not pending → bypass (0)");
        ps.pending[0] = at_act;
        ps.pending_count = 1;
        CHECK(shadow_pipeline_debounce_bypass(&dc, &ps, &at_act) == -1,
              "bypass: ignored key equal to pending → debounce (-1)");
        ZclAttribute at_act2{};
        zcl_attr_set_int(&at_act2, "action", 2);
        CHECK(shadow_pipeline_debounce_bypass(&dc, &ps, &at_act2) == 1,
              "bypass: ignored key differs from pending → replace at idx+1");

        // merge + flush
        PendingState ps2{};
        ZclAttribute m[2]{};
        zcl_attr_set_int(&m[0], "a", 1);
        zcl_attr_set_int(&m[1], "b", 2);
        shadow_pipeline_merge_pending(&dc, &ps2, m, 2);
        CHECK(ps2.pending_count == 2, "merge inserts two new pending entries");
        ZclAttribute m2[1]{};
        zcl_attr_set_int(&m2[0], "a", 9);
        shadow_pipeline_merge_pending(&dc, &ps2, m2, 1);
        CHECK(ps2.pending_count == 2 && ps2.pending[0].int_val == 9,
              "merge updates an existing key in place (last-write-wins)");
        ZclAttribute fo[2]{};
        uint8_t fn = shadow_pipeline_flush_pending(&ps2, fo, 1);
        CHECK(fn == 1 && ps2.pending_count == 1, "flush partial (max_out=1) leaves the remainder");
        CHECK(keyeq(ps2.pending[0].key, "b"), "flush shifts the un-flushed entry to the front");
        uint8_t fn2 = shadow_pipeline_flush_pending(&ps2, fo, 8);
        CHECK(fn2 == 1 && ps2.pending_count == 0, "flush drains the remainder");
    }

    // ── G10: persistence — synchronous config write ────────────────────────
    {
        printf("\nG10 config persisted synchronously\n");
        nvs_stub_reset();
        const uint64_t W = 0x0F10ULL;
        DeviceConfig wc{};
        wc.debounce_ms         = 777;
        wc.last_seen_enabled   = true;
        wc.occupancy_timeout_s = 45;
        device_shadow_set_config(W, &wc);

        DeviceConfig back{};
        CHECK(read_cfg_blob(W, &back), "set_config wrote a 'c' NVS blob synchronously");
        CHECK(back.debounce_ms == 777 && back.occupancy_timeout_s == 45 && back.last_seen_enabled,
              "persisted config bytes match what was set");
    }

    // ── G11: persistence — restore_from_pool rehydrates from NVS ───────────
    {
        printf("\nG11 restore from NVS\n");
        nvs_stub_reset();
        const uint64_t V = 0x0F20ULL;

        DeviceConfig vc{};
        vc.debounce_ms         = 1234;
        vc.last_seen_enabled   = false;
        vc.occupancy_timeout_s = 90;
        vc.optimistic          = true;
        seed_cfg_blob(V, vc, false);

        ShadowAttr sa[2] = {
            make_attr("brightness", VAL_INT,  254, 42),
            make_attr("state",      VAL_BOOL, 1,   42),
        };
        seed_attr_blob(V, sa, 2, false);

        ZapDevice vp{};
        vp.ieee_addr = V;
        uint16_t r = device_shadow_restore_from_pool(&vp, 1);
        CHECK(r == 1, "restore_from_pool returns 1 for one pooled device");

        DeviceConfig vg{};
        CHECK(device_shadow_get_config(V, &vg), "restored device is now known");
        CHECK(vg.debounce_ms == 1234 && vg.occupancy_timeout_s == 90 && vg.optimistic,
              "restore loaded config from the NVS 'c' blob");

        ShadowAttr vo{};
        CHECK(device_shadow_get_attr(V, "brightness", &vo) && vo.int_val == 254 && vo.val_type == VAL_INT,
              "restore loaded attr #1 from the NVS 'a' blob");
        CHECK(device_shadow_get_attr(V, "state", &vo) && vo.int_val == 1 && vo.val_type == VAL_BOOL,
              "restore loaded attr #2 from the NVS 'a' blob");
    }

    // ── G12: persistence — CRC guards reject corrupt blobs on load ─────────
    {
        printf("\nG12 CRC integrity guards\n");

        // Corrupt attr blob → rejected; a valid config beside it still loads.
        nvs_stub_reset();
        const uint64_t X = 0x0F30ULL;
        DeviceConfig xc{};
        xc.debounce_ms       = 55;
        xc.last_seen_enabled = false;
        seed_cfg_blob(X, xc, false);
        ShadowAttr xa = make_attr("level", VAL_INT, 7, 1);
        seed_attr_blob(X, &xa, 1, /*corrupt=*/true);

        ZapDevice xp{};
        xp.ieee_addr = X;
        CHECK(device_shadow_restore_from_pool(&xp, 1) == 1, "restore still returns 1 with a bad attr blob");
        ShadowAttr o{};
        CHECK(!device_shadow_get_attr(X, "level", &o),
              "corrupt attr blob is rejected by the F26 CRC guard (no attrs loaded)");
        DeviceConfig xg{};
        CHECK(device_shadow_get_config(X, &xg) && xg.debounce_ms == 55,
              "the valid config blob beside it still loads");

        // Corrupt config blob → rejected; entry falls back to defaults.
        nvs_stub_reset();
        const uint64_t Y = 0x0F40ULL;
        DeviceConfig yc{};
        yc.debounce_ms = 999;
        seed_cfg_blob(Y, yc, /*corrupt=*/true);
        ZapDevice yp{};
        yp.ieee_addr = Y;
        device_shadow_restore_from_pool(&yp, 1);
        DeviceConfig yg{};
        CHECK(device_shadow_get_config(Y, &yg), "device is created even though its config blob was rejected");
        CHECK(yg.debounce_ms == 0 && yg.last_seen_enabled == true,
              "rejected config → T27 fallback to defaults (debounce 0, last_seen_enabled true)");
    }

    // ── G13: "no motion" interval — the definition's default until the user
    //    picks one (z2m option occupancy_timeout) ─────────────────────────────
    {
        printf("\nG13 occupancy interval: default vs the user's choice\n");
        DeviceConfig c{};
        CHECK(device_shadow_occupancy_effective(c, 90) == 90, "effective: nothing chosen -> the default");
        c.occupancy_timeout_s = 45;
        CHECK(device_shadow_occupancy_effective(c, 90) == 45,
              "effective: a nonzero value saved before the flag existed is the user's");
        c.occupancy_timeout_s   = 0;
        c.occupancy_timeout_set = 1;
        CHECK(device_shadow_occupancy_effective(c, 90) == 0, "effective: an explicit 0 means never");

        const uint64_t P = 0x0F50ULL;   // an Aqara-style PIR, never configured
        ZapDevice pdev{};
        pdev.ieee_addr = P;
        ZclAttribute occ[1]{};
        zcl_attr_set_int(&occ[0], "occupancy", 1, VAL_BOOL);
        CHECK(device_shadow_set_occupancy_default(P, 90), "set_occupancy_default creates the entry");
        CHECK(device_shadow_get_occupancy_timeout(P) == 90, "interval in force = the definition's default");
        const int arms0 = g_stub_change_period_calls;
        device_shadow_process(&pdev, occ, 1);
        CHECK(g_stub_change_period_calls == arms0 + 1 && g_stub_last_period == pdMS_TO_TICKS(90000),
              "occupancy=1 arms the TTL with the default (90 s)");
        device_shadow_process(&pdev, occ, 1);
        CHECK(g_stub_change_period_calls == arms0 + 2, "every occupancy=1 restarts it");

        CHECK(device_shadow_set_occupancy_timeout(P, 30), "the user picks 30 s");
        DeviceConfig got{};
        CHECK(device_shadow_get_config(P, &got) && got.occupancy_timeout_set == 1 && got.occupancy_timeout_s == 30,
              "the choice is recorded as the user's");
        device_shadow_process(&pdev, occ, 1);
        CHECK(g_stub_last_period == pdMS_TO_TICKS(30000) && device_shadow_get_occupancy_timeout(P) == 30,
              "the user's interval wins over the default");

        CHECK(device_shadow_set_occupancy_timeout(P, 0), "the user picks 0 (never)");
        const int arms1 = g_stub_change_period_calls;
        device_shadow_process(&pdev, occ, 1);
        CHECK(g_stub_change_period_calls == arms1 && device_shadow_get_occupancy_timeout(P) == 0,
              "an explicit 0 never arms, and the default does not come back");

        const uint64_t Q = 0x0F51ULL;   // a sensor whose definition has no default
        ZapDevice qdev{};
        qdev.ieee_addr = Q;
        const int arms2 = g_stub_change_period_calls;
        device_shadow_process(&qdev, occ, 1);
        CHECK(g_stub_change_period_calls == arms2 && device_shadow_get_occupancy_timeout(Q) == 0,
              "no default and nothing chosen: no timer, as before");
        CHECK(device_shadow_get_occupancy_timeout(0xDEADULL) == 0, "unknown device: 0");
    }

    // ── G13b: z2m's per-channel occupancy (occupancy_left, occupancy_2; zcl_attr_key_channel) arms the TTL too, and
    //    when it runs out every occupancy key the device has goes to 0; a property that only starts with occupancy is
    //    neither (task C7 fix round 1) ──
    {
        printf("\nG13b occupancy channels\n");
        auto fire_ttl = [] {   // the TTL's callback meets a full queue: the next sweep clears
            if (!g_stub_last_timer_cb) return false;
            g_stub_queue_send_fails = true;
            g_stub_last_timer_cb(nullptr);
            g_stub_queue_send_fails = false;
            run_one_sweep();
            return true;
        };
        ShadowAttr o{};
        const uint64_t T = 0x0F52ULL;   // TERNCY-PP01's sides
        ZapDevice tdev{};
        tdev.ieee_addr = T;
        CHECK(device_shadow_set_occupancy_default(T, 90), "the definition's interval");
        ZclAttribute occ[3]{};
        zcl_attr_set_int(&occ[0], "occupancy_left", 1, VAL_BOOL);
        zcl_attr_set_int(&occ[1], "occupancy_right", 1, VAL_BOOL);
        zcl_attr_set_int(&occ[2], "occupancy_timeout", 1, VAL_INT);
        g_stub_last_timer_cb = nullptr;
        const int arms0 = g_stub_change_period_calls;
        device_shadow_process(&tdev, &occ[2], 1);
        CHECK(g_stub_change_period_calls == arms0, "occupancy_timeout=1 is a setting: no TTL");
        device_shadow_process(&tdev, occ, 2);
        CHECK(g_stub_change_period_calls == arms0 + 1 && g_stub_last_period == pdMS_TO_TICKS(90000),
              "a channel's occupancy=1 arms the TTL with the interval");
        CHECK(fire_ttl() && device_shadow_get_attr(T, "occupancy_left", &o) && o.int_val == 0 &&
              device_shadow_get_attr(T, "occupancy_right", &o) && o.int_val == 0, "its end clears each channel");
        CHECK(!device_shadow_get_attr(T, "occupancy", &o), "and makes up no bare occupancy");
        CHECK(device_shadow_get_attr(T, "occupancy_timeout", &o) && o.int_val == 1, "the setting is left alone");

        const uint64_t B = 0x0F53ULL;   // a plain PIR: as before
        ZapDevice bdev{};
        bdev.ieee_addr = B;
        CHECK(device_shadow_set_occupancy_default(B, 60), "the bare key's interval");
        g_stub_last_timer_cb = nullptr;
        ZclAttribute bare[1]{};
        zcl_attr_set_int(&bare[0], "occupancy", 1, VAL_BOOL);
        device_shadow_process(&bdev, bare, 1);
        CHECK(fire_ttl() && device_shadow_get_attr(B, "occupancy", &o) && o.int_val == 0, "the bare key: occupancy=0 at the TTL's end");
    }

    // ── G13b2: a restart loses the running resets; resume_timers starts them again from the restored values ──
    {
        printf("\nG13b2 resets go on after a restart\n");
        auto fire = [] {   // as fire_ttl above
            if (!g_stub_last_timer_cb) return;
            g_stub_queue_send_fails = true;
            g_stub_last_timer_cb(nullptr);
            g_stub_queue_send_fails = false;
            run_one_sweep();
        };
        auto boot = [](uint64_t ieee, std::initializer_list<ShadowAttr> attrs) {
            seed_attr_blob(ieee, attrs.begin(), (uint8_t)attrs.size(), false);
            ZapDevice d{};
            d.ieee_addr = ieee;
            device_shadow_restore_from_pool(&d, 1);
            g_stub_last_timer_cb = nullptr;
        };
        ShadowAttr o{};
        nvs_stub_reset();

        const uint64_t M = 0x0F70ULL;   // motion was on when the hub restarted
        boot(M, { make_attr("occupancy", VAL_BOOL, 1, 1) });
        device_shadow_set_occupancy_default(M, 90);
        int arms = g_stub_change_period_calls;
        device_shadow_resume_timers(M);
        CHECK(g_stub_change_period_calls == arms + 1 && g_stub_last_period == pdMS_TO_TICKS(90000),
              "a restored occupancy=1 counts its interval again");
        fire();
        CHECK(device_shadow_get_attr(M, "occupancy", &o) && o.int_val == 0, "and is cleared at its end");

        const uint64_t N = 0x0F71ULL;   // the sensor reports its own "no motion"
        boot(N, { make_attr("occupancy", VAL_BOOL, 1, 1) });
        arms = g_stub_change_period_calls;
        device_shadow_resume_timers(N);
        CHECK(g_stub_change_period_calls == arms, "no interval: nothing starts");

        const uint64_t W = 0x0F72ULL;
        boot(W, { make_attr("vibration", VAL_BOOL, 1, 1) });
        device_shadow_set_vibration_default(W, 60);
        arms = g_stub_change_period_calls;
        device_shadow_resume_timers(W);
        CHECK(g_stub_change_period_calls == arms + 1 && g_stub_last_period == pdMS_TO_TICKS(60000),
              "a restored vibration=1 too");
        fire();
        CHECK(device_shadow_get_attr(W, "vibration", &o) && o.int_val == 0, "and is cleared");

        const uint64_t K = 0x0F73ULL;   // quiet, the "no motion since" count was running
        boot(K, { make_attr("occupancy", VAL_BOOL, 0, 1) });
        device_shadow_set_no_occupancy_since(K, 300);
        arms = g_stub_change_period_calls;
        device_shadow_resume_timers(K);
        CHECK(g_stub_change_period_calls == arms + 1 && g_stub_last_period == pdMS_TO_TICKS(300000),
              "a restored \"no motion\" counts no_occupancy_since again");
        fire();
        CHECK(device_shadow_get_attr(K, "no_occupancy_since", &o) && o.int_val == 300, "and publishes it at the end");

        const uint64_t D = 0x0F74ULL;   // quiet, already published before the restart
        boot(D, { make_attr("occupancy", VAL_BOOL, 0, 1), make_attr("no_occupancy_since", VAL_INT, 300, 1) });
        device_shadow_set_no_occupancy_since(D, 300);
        arms = g_stub_change_period_calls;
        device_shadow_resume_timers(D);
        CHECK(g_stub_change_period_calls == arms, "already published: nothing to count");
        ZapDevice dd{};
        dd.ieee_addr = D;
        ZclAttribute on[1]{};
        zcl_attr_set_int(&on[0], "occupancy", 1, VAL_BOOL);
        device_shadow_process(&dd, on, 1);
        CHECK(device_shadow_get_attr(D, "no_occupancy_since", &o) && o.int_val == 0,
              "the next motion takes the restored value back to 0, so the next quiet period is a change");

        device_shadow_resume_timers(0xDEAD1ULL);   // unknown device: nothing, no crash
    }

    // ── G13c: visit_attrs reads every attr in place, with no copy (the alarm's seeds; C7 fix round 2) ──
    {
        printf("\nG13c visit_attrs\n");
        const uint64_t V = 0x0F54ULL;
        ZapDevice vdev{};
        vdev.ieee_addr = V;
        ZclAttribute va[2]{};
        zcl_attr_set_int(&va[0], "contact_l1", 0, VAL_BOOL);
        zcl_attr_set_int(&va[1], "contact_l2", 1, VAL_BOOL);
        device_shadow_process(&vdev, va, 2);
        std::string seen;
        auto collect = [](const ShadowAttr& a, void* ctx) {
            *static_cast<std::string*>(ctx) += std::string(a.key) + "=" + std::to_string(a.int_val) + ";";
        };
        CHECK(device_shadow_visit_attrs(V, collect, &seen) && seen.find("contact_l1=0;") != std::string::npos &&
              seen.find("contact_l2=1;") != std::string::npos, "each attr, with its value");
        seen.clear();
        CHECK(!device_shadow_visit_attrs(0xDEAD0ULL, collect, &seen) && seen.empty(), "an unknown device: false, nothing visited");
        CHECK(!device_shadow_visit_attrs(V, nullptr, nullptr), "no visitor: false");
    }

    // ── G14: restore puts the persisted _last_seen back on the device ──────
    // The shadow saves the time of each device's last report with its attrs.
    // Restore used to copy it into a stack ZapDevice handed to
    // zap_store_mark_dirty, which keeps only the IEEE and later saves the LIVE
    // record: the value never reached the pool, and every device record was
    // rewritten 300 s after every boot for nothing.
    const uint32_t T0 = 1790000000u;   // 2026-09-21, a clock SNTP has set
    {
        printf("\nG14 restore: _last_seen -> ZapDevice.last_seen\n");
        nvs_stub_reset();
        const uint64_t L = 0x0F60ULL;
        ShadowAttr la[2] = {
            make_attr("temperature", VAL_FLOAT, 2150, 7),
            make_attr("_last_seen",  VAL_INT, (int32_t)(T0 + 3600), 7),
        };
        seed_attr_blob(L, la, 2, false);
        ZapDevice lp{};
        lp.ieee_addr = L;
        lp.last_seen = T0;                 // the record's own, older value
        device_shadow_restore_from_pool(&lp, 1);
        CHECK(lp.last_seen == T0 + 3600, "restore raises last_seen to the newer _last_seen");

        nvs_handle_t h;
        nvs_open("zap_v0", NVS_READWRITE, &h);   // the stub is namespace-agnostic
        ZapDevice rec{};
        size_t sz = sizeof(rec);
        CHECK(nvs_get_blob(h, "d0000", &rec, &sz) == ESP_ERR_NVS_NOT_FOUND,
              "restore rewrites no device record");
        nvs_close(h);

        const uint64_t M = 0x0F61ULL;
        ShadowAttr ma = make_attr("_last_seen", VAL_INT, 30, 1);   // 1970 + 30 s
        seed_attr_blob(M, &ma, 1, false);
        ZapDevice mp{};
        mp.ieee_addr = M;
        mp.last_seen = T0;
        device_shadow_restore_from_pool(&mp, 1);
        CHECK(mp.last_seen == T0, "a _last_seen taken before the clock was set is ignored");

        const uint64_t O = 0x0F62ULL;
        ShadowAttr oa = make_attr("_last_seen", VAL_INT, (int32_t)(T0 - 100), 1);
        seed_attr_blob(O, &oa, 1, false);
        ZapDevice op{};
        op.ieee_addr = O;
        op.last_seen = T0;
        device_shadow_restore_from_pool(&op, 1);
        CHECK(op.last_seen == T0, "an older _last_seen never lowers it");
    }

    // ── G15: no _last_seen from a clock that is not set ────────────────────
    {
        printf("\nG15 process: _last_seen only with a set clock\n");
        const uint64_t N = 0x0F70ULL;
        ZapDevice nd{};
        nd.ieee_addr = N;
        ZclAttribute na[1]{};
        zcl_attr_set_int(&na[0], "state", 1, VAL_BOOL);
        ShadowAttr o{};

        g_fake_now = 25;                   // 25 s after power-on, no SNTP yet
        device_shadow_process(&nd, na, 1);
        CHECK(!device_shadow_get_attr(N, "_last_seen", &o), "no _last_seen from a 1970 clock");

        g_fake_now = T0;
        device_shadow_process(&nd, na, 1);
        CHECK(device_shadow_get_attr(N, "_last_seen", &o) && o.int_val == (int32_t)T0,
              "clock set: _last_seen = now");
        g_fake_now = 0;
    }

    // ── G16: flush_now writes unsaved attrs (shutdown handler / OTA) ───────
    // The sweep writes a device at most every NVS_MIN_INTERVAL_S (300 s), so a
    // restart used to drop up to 5 min of state changes per device.
    {
        printf("\nG16 flush_now\n");
        nvs_stub_reset();
        const uint64_t F = 0x0F80ULL;
        ZapDevice fd{};
        fd.ieee_addr = F;
        ZclAttribute fa[1]{};
        zcl_attr_set_int(&fa[0], "state", 1, VAL_BOOL);
        device_shadow_process(&fd, fa, 1); // dirty; the sweep never runs here
        ShadowAttr o{};
        CHECK(!read_attr_blob(F, "state", &o), "a new report waits for the sweep");
        device_shadow_flush_now();
        CHECK(read_attr_blob(F, "state", &o) && o.int_val == 1, "flush_now writes it");
    }

    // ── G17: remove_attr drops one key from RAM and from the saved blob ────
    // A raw `dp_<id>` value saved while a Tuya datapoint was still unmapped
    // stayed on the States tab forever once the definition learnt it; the
    // adapter now retires it through this call.
    {
        printf("\nG17 remove_attr\n");
        nvs_stub_reset();
        const uint64_t R = 0x0F90ULL;
        ZapDevice rd{};
        rd.ieee_addr = R;
        ZclAttribute ra[3]{};
        zcl_attr_set_int(&ra[0], "co2", 363, VAL_INT);
        zcl_attr_set_int(&ra[1], "dp_20", 5, VAL_INT);
        zcl_attr_set_int(&ra[2], "voc", 14, VAL_INT);
        device_shadow_process(&rd, ra, 3);
        device_shadow_flush_now();
        ShadowAttr o{};
        CHECK(read_attr_blob(R, "dp_20", &o), "dp_20 saved before the definition knew DP20");

        // Every screen that shows the value has to drop it too, so the store says which one went.
        int told = 0;
        ZclAttrEvent gone{};
        EventSubHandle sub = event_bus_subscribe(EventType::ATTR_REMOVED, [](const Event&){},
            [&](const Event& e) { told++; gone = *reinterpret_cast<const ZclAttrEvent*>(e.data); return false; });

        CHECK(device_shadow_remove_attr(R, "dp_20"), "remove_attr reports the key it dropped");
        CHECK(told == 1 && gone.ieee == R && strcmp(gone.key, "dp_20") == 0, "and tells the hub: one ATTR_REMOVED, ieee and key");
        CHECK(!device_shadow_get_attr(R, "dp_20", &o), "dp_20 gone from RAM");
        CHECK(device_shadow_get_attr(R, "co2", &o) && o.int_val == 363 &&
              device_shadow_get_attr(R, "voc", &o) && o.int_val == 14, "the other keys stay");
        device_shadow_flush_now();
        CHECK(!read_attr_blob(R, "dp_20", &o) && read_attr_blob(R, "voc", &o),
              "and gone from the saved blob, which keeps the rest");

        CHECK(!device_shadow_remove_attr(R, "dp_20"), "removing an absent key is a no-op");
        CHECK(!device_shadow_remove_attr(0x0DEADULL, "dp_20"), "unknown device is a no-op");
        CHECK(told == 1, "which tells nobody");
        event_bus_unsubscribe(sub);   // its filter captures block-locals
    }

    // ── G18 no_occupancy_since state machine (z2m option, one interval) ─────
    {
        printf("\nG18 no_occupancy_since state machine\n");
        NoOccupancySince n{};
        CHECK(!n.on_occupancy(false).arm, "off by default: no motion arms nothing");

        n.set_interval(300);
        auto s = n.on_occupancy(false);
        CHECK(s.arm && !s.publish, "no motion arms the count");
        CHECK(!n.on_occupancy(false).arm, "a repeated 'no motion' does not restart it");
        s = n.on_timer();
        CHECK(s.publish && s.value == 300, "the count runs out: publish 300");
        CHECK(!n.on_occupancy(false).arm, "after it fired, 'no motion' repeats arm nothing");
        s = n.on_occupancy(true);
        CHECK(s.publish && s.value == 0 && !s.disarm, "motion after it fired: publish 0");
        s = n.on_occupancy(true);
        CHECK(!s.publish && !s.disarm, "more motion: nothing new");
        CHECK(n.on_occupancy(false).arm, "the next quiet period counts again");
        s = n.on_occupancy(true);
        CHECK(s.disarm && !s.publish, "motion while counting: stop, nothing to publish");
        CHECK(!n.on_timer().publish, "a stale timer publishes nothing");

        CHECK(n.on_occupancy(false).arm, "counting again");
        s = n.set_interval(120);
        CHECK(s.disarm, "a new interval stops the running count");
        CHECK(n.on_occupancy(false).arm && n.on_timer().value == 120,
              "the next quiet period uses the new interval");
        n.on_occupancy(true);
        n.set_interval(0);
        CHECK(!n.on_occupancy(false).arm, "interval 0 turns it off");
    }

    // ── G19 no_occupancy_since through device_shadow ───────────────────────
    {
        printf("\nG19 no_occupancy_since option\n");
        const uint64_t N = 0x00158D000A0B0C19ULL;
        CHECK(device_shadow_get_no_occupancy_since(N) == 0, "unknown device: off");
        CHECK(device_shadow_set_no_occupancy_since(N, 300),
              "set on a device that has not reported yet (boot-time restore)");
        CHECK(device_shadow_get_no_occupancy_since(N) == 300, "interval read back");

        ZapDevice nd{};
        nd.ieee_addr = N;
        ZclAttribute occ[1]{};
        const int arms0 = g_stub_change_period_calls;
        zcl_attr_set_int(&occ[0], "occupancy", 0, VAL_BOOL);
        device_shadow_process(&nd, occ, 1);
        CHECK(g_stub_change_period_calls == arms0 + 1 &&
              g_stub_last_period == pdMS_TO_TICKS(300u * 1000u),
              "occupancy=0 arms a 300 s count");
        device_shadow_process(&nd, occ, 1);
        CHECK(g_stub_change_period_calls == arms0 + 1, "a repeated occupancy=0 does not restart it");
        ShadowAttr o{};
        CHECK(!device_shadow_get_attr(N, "no_occupancy_since", &o),
              "nothing published before the count runs out");
        CHECK(device_shadow_set_no_occupancy_since(N, 0) &&
              device_shadow_get_no_occupancy_since(N) == 0, "0 turns it off");

        // Per channel (TERNCY-PP01's sides; task C7 fix round 1): no motion is no motion on any channel.
        const uint64_t M = 0x00158D000A0B0C1AULL;
        CHECK(device_shadow_set_no_occupancy_since(M, 120), "a two-sided sensor: 120 s");
        ZapDevice md{};
        md.ieee_addr = M;
        ZclAttribute sides[2]{};
        zcl_attr_set_int(&sides[0], "occupancy_left", 1, VAL_BOOL);
        zcl_attr_set_int(&sides[1], "occupancy_right", 1, VAL_BOOL);
        device_shadow_process(&md, sides, 2);
        const int arms1 = g_stub_change_period_calls;
        zcl_attr_set_int(&sides[0], "occupancy_left", 0, VAL_BOOL);
        device_shadow_process(&md, sides, 1);
        CHECK(g_stub_change_period_calls == arms1, "the left side clears, the right still sees motion: no count");
        zcl_attr_set_int(&sides[1], "occupancy_right", 0, VAL_BOOL);
        device_shadow_process(&md, &sides[1], 1);
        CHECK(g_stub_change_period_calls == arms1 + 1 && g_stub_last_period == pdMS_TO_TICKS(120u * 1000u),
              "both clear: the 120 s count starts");

        // Hours: 7200 s in milliseconds times the tick rate does not fit 32 bits.
        CHECK(device_shadow_set_no_occupancy_since(M, 65535), "the longest interval");
        zcl_attr_set_int(&sides[0], "occupancy_left", 1, VAL_BOOL);
        device_shadow_process(&md, sides, 1);
        zcl_attr_set_int(&sides[0], "occupancy_left", 0, VAL_BOOL);
        device_shadow_process(&md, sides, 1);
        CHECK(g_stub_last_period == 65535u * 1000u, "no_occupancy_since 65535 starts at 65535 s");
        CHECK(device_shadow_set_no_occupancy_since(M, 0) && device_shadow_set_occupancy_timeout(M, 7200), "a 2 h occupancy timeout");
        zcl_attr_set_int(&sides[0], "occupancy_left", 1, VAL_BOOL);
        device_shadow_process(&md, sides, 1);
        CHECK(g_stub_last_period == 7200u * 1000u, "occupancy_timeout 7200 starts at two hours, not 48 minutes");
    }

    // ── G20 optimistic text value (an enum the device reported as text) ────
    {
        printf("\nG20 update_optimistic_text\n");
        const uint64_t T = 0x00158D000A0B0C20ULL;
        ZapDevice td{};
        td.ieee_addr = T;
        ZclAttribute ta[2]{};
        zcl_attr_set_str(&ta[0], "keep_time", "30");
        zcl_attr_set_int(&ta[1], "state", 1, VAL_BOOL);
        device_shadow_process(&td, ta, 2);

        device_shadow_update_optimistic_text(T, "keep_time", "60", false);
        ShadowAttr o{};
        CHECK(device_shadow_get_attr(T, "keep_time", &o) && o.val_type == VAL_STR &&
              strcmp(o.str_val, "60") == 0, "a text value the device reported takes the new text");
        device_shadow_update_optimistic_text(T, "state", "ON", true);
        CHECK(device_shadow_get_attr(T, "state", &o) && o.val_type == VAL_BOOL && o.int_val == 1,
              "a non-text value is left alone, even for a state key");
        device_shadow_update_optimistic_text(T, "mode", "auto", false);
        CHECK(!device_shadow_get_attr(T, "mode", &o), "a key the device never reported is not created");
        // A setting the device keeps but never reports (a Tuya light's
        // color_power_on_behavior): created when the definition says it is state.
        device_shadow_update_optimistic_text(T, "color_power_on_behavior", "previous", true);
        CHECK(device_shadow_get_attr(T, "color_power_on_behavior", &o) && o.val_type == VAL_STR &&
              strcmp(o.str_val, "previous") == 0, "a state key never reported is created");
    }

    // ── G21 the saved blob holds what a restore needs, and only rewrites when it changed ──
    // Review 2026-10-24 PB-02: every report changed the bytes (the uptime stamp
    // ts, _last_seen, linkquality), so each device's whole blob was rewritten
    // every 5 min whether or not anything changed, wearing the flash.
    {
        printf("\nG21 persistence: restore content only, identical bytes are not rewritten\n");
        nvs_stub_reset();
        g_fake_now = T0;                   // clock set: process injects _last_seen
        const uint64_t P = 0x0FA0ULL;
        ZapDevice pd{};
        pd.ieee_addr = P;
        ZclAttribute pa[2]{};
        zcl_attr_set_int(&pa[0], "state", 1, VAL_BOOL);
        zcl_attr_set_int(&pa[1], "linkquality", 120, VAL_INT);
        device_shadow_process(&pd, pa, 2);
        device_shadow_flush_now();
        ShadowAttr o{};
        CHECK(read_attr_blob(P, "state", &o) && o.int_val == 1, "the state is saved");
        CHECK(!read_attr_blob(P, "linkquality", &o) && !read_attr_blob(P, "_last_seen", &o),
              "linkquality and _last_seen are not (the device store keeps last_seen)");

        // Stand-in blob: if the shadow writes again, it is replaced.
        const ShadowAttr mark = make_attr("sentinel", VAL_INT, 1, 0);
        seed_attr_blob(P, &mark, 1, false);
        g_fake_now = T0 + 60;              // a later report of the same state, new lqi
        zcl_attr_set_int(&pa[1], "linkquality", 90, VAL_INT);
        device_shadow_process(&pd, pa, 2);
        device_shadow_flush_now();
        CHECK(read_attr_blob(P, "sentinel", &o), "the same state again writes nothing");
        zcl_attr_set_int(&pa[0], "state", 0, VAL_BOOL);
        device_shadow_process(&pd, pa, 1);
        device_shadow_flush_now();
        CHECK(read_attr_blob(P, "state", &o) && o.int_val == 0 && !read_attr_blob(P, "sentinel", &o),
              "a changed state is written");

        // A restored device that reports what it had: nothing to write. Its
        // restored attrs carry the old boot's ts, which is not saved again.
        const uint64_t Q = 0x0FA1ULL;
        ShadowAttr qa[3] = { make_attr("state", VAL_BOOL, 1, 7), make_attr("power", VAL_INT, 40, 7),
                             make_attr("mode", VAL_INT, 2, 7) };
        seed_attr_blob(Q, qa, 3, false);
        ZapDevice qd{};
        qd.ieee_addr = Q;
        device_shadow_restore_from_pool(&qd, 1);
        seed_attr_blob(Q, &mark, 1, false);
        ZclAttribute qs[1]{};
        zcl_attr_set_int(&qs[0], "state", 1, VAL_BOOL);
        device_shadow_process(&qd, qs, 1);
        device_shadow_flush_now();
        CHECK(read_attr_blob(Q, "sentinel", &o), "restored, then the same value: nothing written");
        zcl_attr_set_int(&qs[0], "power", 41, VAL_INT);
        device_shadow_process(&qd, qs, 1);
        device_shadow_flush_now();
        CHECK(read_attr_blob(Q, "mode", &o) && o.int_val == 2 && o.ts == 0,
              "a restored attr is saved without its old ts");
        g_fake_now = 0;
    }

    // ── G21b the timers' read keys are not saved: their deadline lives in the timer store ──
    {
        printf("\nG21b persistence: on_at / off_at (and per-gang on_at_l2 ...) stay out of the blob\n");
        nvs_stub_reset();
        g_fake_now = T0;
        const uint64_t P = 0x0FA2ULL;
        ZapDevice pd{};
        pd.ieee_addr = P;
        ZclAttribute pa[1]{};
        zcl_attr_set_int(&pa[0], "state", 1, VAL_BOOL);
        device_shadow_process(&pd, pa, 1);
        device_shadow_update_optimistic_str(P, "on_at", "2026-12-03T10:00:00Z");
        device_shadow_update_optimistic_str(P, "off_at", "2026-12-03T11:00:00Z");
        device_shadow_update_optimistic_str(P, "on_at_l2", "2026-12-03T12:00:00Z");
        device_shadow_update_optimistic_str(P, "off_at_l2", "2026-12-03T13:00:00Z");
        device_shadow_update_optimistic_str(P, "off_at_x", "2026-12-03T14:00:00Z");   // a longer key with the prefix
        device_shadow_update_optimistic_str(P, "off_ate", "kept");                    // not the prefix: saved
        ShadowAttr o{};
        CHECK(device_shadow_get_attr(P, "on_at", &o) && device_shadow_get_attr(P, "off_at_l2", &o),
              "the timer keys are in the live shadow");
        device_shadow_flush_now();
        CHECK(read_attr_blob(P, "state", &o) && o.int_val == 1, "state is still saved");
        CHECK(read_attr_blob(P, "off_ate", &o), "a key that only starts like off_at is saved");
        CHECK(!read_attr_blob(P, "on_at", &o) && !read_attr_blob(P, "off_at", &o), "on_at / off_at are not saved");
        CHECK(!read_attr_blob(P, "on_at_l2", &o) && !read_attr_blob(P, "off_at_l2", &o) &&
              !read_attr_blob(P, "off_at_x", &o), "on_at_<gang> / off_at_<gang> are not saved");
        g_fake_now = 0;
    }

    // ── G22 a keypad's code goes out with its press and is never kept ──────
    // Review 2026-10-24 ZR-06: fz_ias_ace_arm decodes the PIN a household
    // member typed as action_code, and it sat in the shadow (device.get) and in
    // the saved blob like any state.
    {
        printf("\nG22 secret values: published, not kept, not saved, not restored\n");
        nvs_stub_reset();
        const uint64_t K = 0x0FB0ULL;
        ZapDevice kd{};
        kd.ieee_addr = K;
        ZclAttrEvent got{};
        int seen = 0;
        auto noop = [](const Event&){};
        EventSubHandle zcl = event_bus_subscribe(EventType::ZCL_ATTR, noop, [&](const Event& e){
            const auto* p = reinterpret_cast<const ZclAttrEvent*>(e.data);
            if (strcmp(p->key, "action_code") == 0) { seen++; got = *p; }
            return false;
        });
        ZclAttribute ka[2]{};
        zcl_attr_set_str(&ka[0], "action", "arm_all_zones");
        zcl_attr_set_str(&ka[1], "action_code", "4711");
        device_shadow_process(&kd, ka, 2);
        device_shadow_flush_now();
        ShadowAttr o{};
        CHECK(seen == 1 && strcmp(got.str_val, "4711") == 0, "the code is published with its press");
        CHECK(device_shadow_get_attr(K, "action", &o), "the action is kept");
        CHECK(!device_shadow_get_attr(K, "action_code", &o), "the code is not kept (device.get)");
        CHECK(!read_attr_blob(K, "action_code", &o), "nor saved");
        device_shadow_process(&kd, ka, 2);
        CHECK(seen == 2, "the same code again goes out again");
        event_bus_unsubscribe(zcl);

        // A blob older firmware saved: its code is not restored.
        const uint64_t L = 0x0FB1ULL;
        ShadowAttr la[2] = { make_attr("action", VAL_STR, 0, 0), make_attr("action_code", VAL_STR, 0, 0) };
        strcpy(la[0].str_val, "disarm");
        strcpy(la[1].str_val, "4711");
        seed_attr_blob(L, la, 2, false);
        ZapDevice ld{};
        ld.ieee_addr = L;
        device_shadow_restore_from_pool(&ld, 1);
        CHECK(device_shadow_get_attr(L, "action", &o) && !device_shadow_get_attr(L, "action_code", &o),
              "an older blob's code is not restored");
        device_shadow_flush_now();
        CHECK(read_attr_blob(L, "action", &o) && !read_attr_blob(L, "action_code", &o),
              "and its blob is written again without it");
    }

    // ── G22b fix round 2: a written secret is never echoed; older blobs lose every secret ──
    // Review secret-keys I2: a SENT pin_code (numeric on the generic lock) or admin_code (Daewoo, text) reached
    // MQTT, Home Assistant and every hub page through SHADOW_OPTIMISTIC; z2m publishes no state for a written PIN.
    {
        printf("\nG22b secret writes: no optimistic or kept echo; suffixed secrets; older blobs\n");
        nvs_stub_reset();
        const uint64_t W = 0x0FB2ULL;
        ZapDevice wd{};
        wd.ieee_addr = W;
        ZclAttribute seed{};
        zcl_attr_set_int(&seed, "battery", 90, VAL_INT);
        device_shadow_process(&wd, &seed, 1);   // the entry exists
        int opt = 0, zcl_n = 0;
        auto noop = [](const Event&){};
        EventSubHandle oh = event_bus_subscribe(EventType::SHADOW_OPTIMISTIC, noop, [&](const Event& e){
            const auto* p = reinterpret_cast<const ZclAttrEvent*>(e.data);
            if (strstr(p->key, "code") || strstr(p->key, "unlock")) opt++;
            return false;
        });
        EventSubHandle zh = event_bus_subscribe(EventType::ZCL_ATTR, noop, [&](const Event& e){
            const auto* p = reinterpret_cast<const ZclAttrEvent*>(e.data);
            if (strstr(p->key, "code") || strstr(p->key, "unlock")) zcl_n++;
            return false;
        });
        device_shadow_update_optimistic(W, "pin_code", VAL_INT, 482915);
        device_shadow_update_optimistic(W, "pin_code_l2", VAL_INT, 482915);
        device_shadow_update_optimistic_text(W, "admin_code", "482915", true);
        device_shadow_update_optimistic_str(W, "unlock_door", "482915");
        CHECK(opt == 0, "a written secret (pin_code, pin_code_l2, admin_code, unlock_door) is not echoed");
        ZclAttribute kept{};
        zcl_attr_set_str(&kept, "admin_code", "482915");
        CHECK(device_shadow_keep(W, &kept) && zcl_n == 0, "a kept secret write is done, and not published either");
        ShadowAttr o{};
        CHECK(!device_shadow_get_attr(W, "pin_code", &o) && !device_shadow_get_attr(W, "admin_code", &o) &&
              !device_shadow_get_attr(W, "unlock_door", &o), "nor kept");
        device_shadow_update_optimistic(W, "battery", VAL_INT, 80);
        CHECK(device_shadow_get_attr(W, "battery", &o) && o.int_val == 80, "another key's optimistic write still lands");
        // A report of a suffixed secret (a keypad on endpoint l1) goes out, and is not kept.
        ZclAttribute rep{};
        zcl_attr_set_str(&rep, "action_code_l1", "4711");
        device_shadow_process(&wd, &rep, 1);
        device_shadow_flush_now();
        CHECK(zcl_n == 1 && !device_shadow_get_attr(W, "action_code_l1", &o) && !read_attr_blob(W, "action_code_l1", &o),
              "a suffixed secret report is published, not kept, not saved");
        event_bus_unsubscribe(oh);
        event_bus_unsubscribe(zh);

        // A blob older firmware saved with the new secrets (Daewoo admin_code, last_added_user_code).
        const uint64_t D = 0x0FB3ULL;
        ShadowAttr da[3] = { make_attr("battery", VAL_INT, 77, 0), make_attr("admin_code", VAL_STR, 0, 0),
                             make_attr("last_added_user_code", VAL_STR, 0, 0) };
        strcpy(da[1].str_val, "482915");
        strcpy(da[2].str_val, "1234");
        seed_attr_blob(D, da, 3, false);
        ZapDevice dd{};
        dd.ieee_addr = D;
        device_shadow_restore_from_pool(&dd, 1);
        CHECK(device_shadow_get_attr(D, "battery", &o) && !device_shadow_get_attr(D, "admin_code", &o) &&
              !device_shadow_get_attr(D, "last_added_user_code", &o), "an older blob's lock codes are not restored");
        device_shadow_flush_now();
        CHECK(read_attr_blob(D, "battery", &o) && !read_attr_blob(D, "admin_code", &o) &&
              !read_attr_blob(D, "last_added_user_code", &o), "and its blob is written again without them");
    }

    // ── G23 persist_soon: the next sweep writes the device, without the sweep's wait ──
    // A value-only change waits up to NVS_VALUE_INTERVAL_S (30 min) for the sweep. The alarm panel seeds a door or a
    // leak sensor from flash at boot, so a power cut in that time restored an "open" that had closed (review F1).
    {
        printf("\nG23 persist_soon\n");
        nvs_stub_reset();
        const uint64_t S = 0x0FC0ULL;
        ZapDevice sd{};
        sd.ieee_addr = S;
        ZclAttribute sa[1]{};
        zcl_attr_set_int(&sa[0], "contact", 0, VAL_BOOL);   // open
        device_shadow_process(&sd, sa, 1);
        device_shadow_flush_now();
        zcl_attr_set_int(&sa[0], "contact", 1, VAL_BOOL);   // closed: a value-only change
        device_shadow_process(&sd, sa, 1);
        ShadowAttr o{};
        run_one_sweep();
        CHECK(read_attr_blob(S, "contact", &o) && o.int_val == 0, "a sweep keeps its wait: flash still says open");
        device_shadow_persist_soon(S);
        run_one_sweep();
        CHECK(read_attr_blob(S, "contact", &o) && o.int_val == 1, "after persist_soon, the next sweep writes it");
        device_shadow_persist_soon(0x0DEADULL);   // an unknown device: nothing to do
        CHECK(!device_shadow_get_attr(0x0DEADULL, "contact", &o), "an unknown device is not created");
    }

    // ── G24 transition_option_roundtrip: the per-device default fade, in tenths ──
    {
        printf("\nG24 transition_option_roundtrip\n");
        const uint64_t T = 0x00158D000A0B0C24ULL;
        CHECK(device_shadow_get_transition_ds(T) == 0xFFFF, "unknown device: none");
        CHECK(device_shadow_set_transition_ds(T, 20),
              "set on a device that has not reported yet (boot-time restore)");
        CHECK(device_shadow_get_transition_ds(T) == 20, "tenths read back");
        CHECK(device_shadow_set_transition_ds(T, 0) && device_shadow_get_transition_ds(T) == 0,
              "0 is a value (an instant change), not 'none'");
        CHECK(device_shadow_set_transition_ds(T, 0xFFFF) && device_shadow_get_transition_ds(T) == 0xFFFF,
              "0xFFFF clears it");
        const uint64_t U = 0x00158D000A0B0C25ULL;
        ZapDevice ud{};
        ud.ieee_addr = U;
        ZclAttribute ua[1]{};
        zcl_attr_set_int(&ua[0], "state", 1, VAL_BOOL);
        device_shadow_process(&ud, ua, 1);
        CHECK(device_shadow_get_transition_ds(U) == 0xFFFF, "a device created by a report has none");
        device_shadow_set_transition_ds(U, 65534);
        device_shadow_clear_attrs(U);
        CHECK(device_shadow_get_transition_ds(U) == 65534, "a rejoin (clear_attrs) keeps the option");
        device_shadow_remove(U);
        CHECK(device_shadow_get_transition_ds(U) == 0xFFFF, "a hard remove forgets it");
        CHECK(device_shadow_get_transition_ds(T) == 0xFFFF, "another device is unaffected");
    }

    // ── G25 vibration reset: the definition's vibration_timeout (z2m option) ──
    {
        printf("\nG25 vibration reset\n");
        const uint64_t V = 0x00158D000A0B0C26ULL;
        CHECK(device_shadow_get_vibration_timeout(V) == 0, "unknown device: 0");
        CHECK(device_shadow_set_vibration_default(V, 90), "set_vibration_default creates the entry");
        CHECK(device_shadow_get_vibration_timeout(V) == 90, "the definition's interval read back");
        ZapDevice vd{};
        vd.ieee_addr = V;
        ZclAttribute va[1]{};
        zcl_attr_set_int(&va[0], "vibration", 1, VAL_BOOL);
        const int arms0 = g_stub_change_period_calls;
        device_shadow_process(&vd, va, 1);
        CHECK(g_stub_change_period_calls == arms0 + 1 && g_stub_last_period == pdMS_TO_TICKS(90000),
              "vibration=1 arms the reset with the default (90 s)");
        device_shadow_process(&vd, va, 1);
        CHECK(g_stub_change_period_calls == arms0 + 2, "every vibration=1 restarts it");
        zcl_attr_set_int(&va[0], "vibration", 0, VAL_BOOL);
        device_shadow_process(&vd, va, 1);
        CHECK(g_stub_change_period_calls == arms0 + 2, "vibration=0 does not arm it");

        const uint64_t W = 0x00158D000A0B0C27ULL;   // a definition without the option
        ZapDevice wd{};
        wd.ieee_addr = W;
        zcl_attr_set_int(&va[0], "vibration", 1, VAL_BOOL);
        device_shadow_process(&wd, va, 1);
        CHECK(g_stub_change_period_calls == arms0 + 2 && device_shadow_get_vibration_timeout(W) == 0,
              "no default: no timer");
        CHECK(device_shadow_set_vibration_default(V, 7200), "a definition's 2 h reset");
        device_shadow_process(&vd, va, 1);
        CHECK(g_stub_last_period == 7200u * 1000u, "it starts at two hours");
        device_shadow_remove(V);
        CHECK(device_shadow_get_vibration_timeout(V) == 0, "a hard remove forgets it");
    }

    // ── G25b running reset: legacy Tuya covers (z2m legacy.fz.tuya_cover, 3 s; W6-H4) ──
    {
        printf("\nG25b running reset\n");
        const uint64_t C = 0x00158D000A0B0C28ULL;
        CHECK(!device_shadow_set_reset_default(C, "position", 3), "only vibration / running reset");
        CHECK(device_shadow_set_reset_default(C, "running", 3), "set_reset_default(running) creates the entry");
        CHECK(device_shadow_get_reset_timeout(C, "running") == 3 && device_shadow_get_vibration_timeout(C) == 0,
              "the running reset read back; no vibration reset");
        ZapDevice cd{};
        cd.ieee_addr = C;
        ZclAttribute ca[2]{};
        zcl_attr_set_int(&ca[0], "running", 1, VAL_BOOL);
        zcl_attr_set_int(&ca[1], "position", 40, VAL_INT);
        const int arms0 = g_stub_change_period_calls;
        const int stops0 = g_stub_stop_calls;
        device_shadow_process(&cd, ca, 2);
        CHECK(g_stub_change_period_calls == arms0 + 1 && g_stub_last_period == pdMS_TO_TICKS(3000),
              "running=1 arms the reset (3 s)");
        device_shadow_process(&cd, ca, 2);
        CHECK(g_stub_change_period_calls == arms0 + 2, "every running=1 restarts it");
        zcl_attr_set_int(&ca[0], "running", 0, VAL_BOOL);
        device_shadow_process(&cd, ca, 2);
        CHECK(g_stub_change_period_calls == arms0 + 2 && g_stub_stop_calls == stops0 + 1,
              "running=0 (arrived) stops it, as z2m's clearTimeout");
        zcl_attr_set_int(&ca[0], "vibration", 1, VAL_BOOL);
        device_shadow_process(&cd, ca, 1);
        CHECK(g_stub_change_period_calls == arms0 + 2, "its vibration arms nothing");
        device_shadow_remove(C);
        CHECK(device_shadow_get_reset_timeout(C, "running") == 0, "a hard remove forgets it");
    }

    // ── G26 long_keys_and_strings (z2m parity): a 47-character key, a 90-byte text ──
    {
        printf("\nG26 long_keys_and_strings\n");
        nvs_stub_reset();
        const uint64_t L = 0x00158D000A0B0C30ULL;
        const char* kKey47 = "allow_the_use_of_an_external_temperature_sensor";   // z2m's longest, 47
        const std::string text90(90, 'w');
        make_known(L);
        ZapDevice ld{};
        ld.ieee_addr = L;
        ZclAttribute in[2]{};
        zcl_attr_set_int(&in[0], kKey47, 1, VAL_BOOL);
        zcl_attr_set_str(&in[1], "schedule_settings", text90.c_str());
        CHECK(strlen(kKey47) == 47 && strlen(in[0].key) == 47 && strlen(in[1].str_val) == 90,
              "ZclAttribute holds the whole key and text");
        device_shadow_process(&ld, in, 2);
        ShadowAttr o{};
        CHECK(device_shadow_get_attr(L, kKey47, &o) && strcmp(o.key, kKey47) == 0 && o.int_val == 1,
              "a 47-character key round-trips");
        CHECK(device_shadow_get_attr(L, "schedule_settings", &o) && text90 == o.str_val,
              "a 90-byte text round-trips");
        device_shadow_flush_now();
        CHECK(read_attr_blob(L, kKey47, &o) && read_attr_blob(L, "schedule_settings", &o) && text90 == o.str_val,
              "both are saved whole");
        const uint64_t L2 = 0x00158D000A0B0C31ULL;
        restore_from_blobs_of(L, L2);
        CHECK(device_shadow_get_attr(L2, kKey47, &o) && o.int_val == 1 &&
              device_shadow_get_attr(L2, "schedule_settings", &o) && text90 == o.str_val,
              "and come back whole after a restart");
        device_shadow_update_optimistic_str(L, "schedule_settings", std::string(120, 'z').c_str());
        ShadowText t120;   // C10: past a slot it is a long text, kept whole (G30), not cut
        CHECK(device_shadow_get_attr(L, "schedule_settings", &o) && strlen(o.str_val) == kZclLongMarkLen &&
                  device_shadow_text(L, "schedule_settings", o.str_val, &t120) && t120.s == std::string(120, 'z'),
              "a text past a slot is kept whole as a long text, the slot terminated");
        device_shadow_remove(L);
        device_shadow_remove(L2);
    }

    // ── G27 many_keys: a device with 100 keys keeps them all; the cap is 255 ──
    {
        printf("\nG27 many_keys\n");
        nvs_stub_reset();
        const uint64_t K = 0x00158D000A0B0C32ULL;
        make_known(K);   // no _last_seen: the count is the keys written here
        ZapDevice kd{};
        kd.ieee_addr = K;
        auto feed = [&](int from, int to) {   // keys k<from>..k<to-1>, value = index, 20 per report
            ZclAttribute batch[20]{};
            for (int i = from; i < to;) {
                uint8_t n = 0;
                for (; n < 20 && i < to; ++n, ++i) {
                    char key[16];
                    snprintf(key, sizeof(key), "k%d", i);
                    zcl_attr_set_int(&batch[n], key, i, VAL_INT);
                }
                device_shadow_process(&kd, batch, n);
            }
        };
        auto holds = [&](uint64_t ieee, int from, int to) {
            for (int i = from; i < to; i++) {
                char key[16];
                snprintf(key, sizeof(key), "k%d", i);
                ShadowAttr o{};
                if (!device_shadow_get_attr(ieee, key, &o) || o.int_val != i) return false;
            }
            return true;
        };
        feed(0, 100);
        auto* all = static_cast<ShadowAttr*>(calloc(255, sizeof(ShadowAttr)));
        CHECK(holds(K, 0, 100) && device_shadow_get_attrs(K, all, 255) == 100,
              "100 keys: all kept, get_attrs returns 100");
        device_shadow_flush_now();
        const std::vector<uint8_t> b100 = raw_blob('a', K);
        CHECK(!b100.empty() && b100[0] == 2 && b100[1] == 100,
              "a device of 255 keys or fewer still writes the v2 record (a downgrade reads it)");
        const uint64_t K2 = 0x00158D000A0B0C33ULL;
        restore_from_blobs_of(K, K2);
        CHECK(holds(K2, 0, 100) && device_shadow_get_attrs(K2, all, 255) == 100,
              "all 100 are saved and come back after a restart");
        // W6-T2: z2m's largest definition (Danfoss Icon2) exposes 276 keys; the cap is 320.
        feed(100, 321);
        CHECK(holds(K, 0, 320), "320 keys: all kept");
        ShadowAttr o{};
        CHECK(!device_shadow_get_attr(K, "k320", &o), "the 321st key is dropped (the cap)");
        feed(7, 8);
        CHECK(holds(K, 7, 8), "a known key still updates at the cap");
        CHECK(device_shadow_get_attrs(K, all, 255) == 255, "get_attrs stops at its caller's 255");
        uint16_t cn = 0;
        ShadowAttr* copy = device_shadow_copy_attrs(K, &cn);
        CHECK(copy && cn == 320 && keyeq(copy[0].key, "k0") && copy[319].int_val == 319,
              "copy_attrs hands back all 320, in a buffer of their size");
        free(copy);
        CHECK(!device_shadow_copy_attrs(0x0DEADULL, &cn) && cn == 0, "copy_attrs of an unknown device: none");
        device_shadow_flush_now();
        const std::vector<uint8_t> b320 = raw_blob('a', K);
        CHECK(!b320.empty() && b320[0] == 3 && (b320[1] | (b320[2] << 8)) == 320,
              "320 keys: a v3 record with a 16-bit count");
        const uint64_t K3 = 0x00158D000A0B0C35ULL;
        restore_from_blobs_of(K, K3);
        CHECK(holds(K3, 0, 320), "all 320 come back after a restart");
        free(all);
        device_shadow_remove(K3);
        device_shadow_remove(K);
        device_shadow_remove(K2);
    }

    // ── G28 old_layout_loads: a hub's cache and settings from before the update ──
    {
        printf("\nG28 old_layout_loads\n");
        nvs_stub_reset();
        const uint64_t O = 0x00158D000A0B0C34ULL;
        DeviceConfig oc{};
        oc.debounce_ms = 250;
        oc.filtered_count = 1;
        snprintf(oc.filtered[0], 28, "%s", "linkquality");
        oc.debounce_ignore_count = 1;
        snprintf(oc.debounce_ignore[0], 28, "%s", "action");
        oc.occupancy_timeout_s = 60;
        oc.occupancy_timeout_set = 1;
        seed_cfg_blob(O, oc, false);   // the old 464-byte layout
        ShadowAttr oa[3] = { make_attr("local_temperature_calibrati", VAL_INT, -15, 9),   // 27, the old longest
                             make_attr("state", VAL_BOOL, 1, 9), make_attr("action", VAL_STR, 0, 9) };
        snprintf(oa[2].str_val, sizeof(oa[2].str_val), "%s", std::string(47, 'a').c_str());   // the old longest text
        seed_attr_blob(O, oa, 3, false);   // the old 84-byte records
        CHECK(raw_blob('a', O).size() == 8 + 3 * 84 && raw_blob('c', O).size() == 8 + 464, "fixture: the v1 sizes");
        ZapDevice od{};
        od.ieee_addr = O;
        CHECK(device_shadow_restore_from_pool(&od, 1) == 1, "restore takes the device");
        DeviceConfig g{};
        CHECK(device_shadow_get_config(O, &g) && g.debounce_ms == 250 && g.filtered_count == 1 &&
              strcmp(g.filtered[0], "linkquality") == 0 && g.debounce_ignore_count == 1 &&
              strcmp(g.debounce_ignore[0], "action") == 0 && g.occupancy_timeout_s == 60 &&
              g.occupancy_timeout_set == 1,
              "the old config loads, every field");
        ShadowAttr o{};
        CHECK(device_shadow_get_attr(O, "local_temperature_calibrati", &o) && o.int_val == -15 &&
              device_shadow_get_attr(O, "state", &o) && o.int_val == 1 && o.val_type == VAL_BOOL &&
              device_shadow_get_attr(O, "action", &o) && std::string(47, 'a') == o.str_val,
              "the old attrs load, every value");
        device_shadow_flush_now();
        CHECK(raw_blob('a', O).size() == 8 + 3 * 84, "unchanged values: the old blob is not rewritten");
        device_shadow_set_debounce_ms(O, 0);   // the next report goes straight to the cache
        DeviceConfig w{};
        CHECK(read_cfg_blob(O, &w) && w.debounce_ms == 0 && strcmp(w.filtered[0], "linkquality") == 0 &&
              w.occupancy_timeout_s == 60, "a config change writes the new config layout");
        ZclAttribute rep{};
        zcl_attr_set_int(&rep, "state", 0, VAL_BOOL);
        device_shadow_process(&od, &rep, 1);   // a report: the device's next change
        device_shadow_flush_now();
        std::vector<ShadowAttr> back;
        const std::vector<uint8_t> nb = raw_blob('a', O);
        CHECK(!nb.empty() && nb[0] == 2 && parse_attr_blob(nb, &back) && back.size() == 3 &&
              read_attr_blob(O, "state", &o) && o.int_val == 0 &&
              read_attr_blob(O, "action", &o) && std::string(47, 'a') == o.str_val,
              "a change rewrites it in the new layout (v2), all three keys");
        CHECK(read_attr_blob(O, "local_temperature_calibrati", &o) && (o.flags & 1),
              "the 27-character key keeps its 'maybe cut by the old firmware' mark in v2");

        // The old firmware cut `local_temperature_calibration` (29) to 27 characters. When the device reports the
        // whole key, the cut one goes: from RAM at once, from flash at the next write -- also after a restart
        // from the v2 record above.
        const uint64_t O2 = 0x00158D000A0B0C35ULL;
        restore_from_blobs_of(O, O2);
        ZapDevice od2{};
        od2.ieee_addr = O2;
        ZclAttribute full{};
        zcl_attr_set_int(&full, "local_temperature_calibration", -15, VAL_INT);
        for (ZapDevice* d : {&od, &od2}) {
            CHECK(device_shadow_get_attr(d->ieee_addr, "local_temperature_calibrati", &o), "the cut key is there");
            device_shadow_process(d, &full, 1);
            CHECK(!device_shadow_get_attr(d->ieee_addr, "local_temperature_calibrati", &o) &&
                      device_shadow_get_attr(d->ieee_addr, "local_temperature_calibration", &o) && o.int_val == -15 &&
                      device_shadow_get_attr(d->ieee_addr, "state", &o),
                  "the whole key arrives: the cut one is gone, the others stay");
            device_shadow_flush_now();
            CHECK(!read_attr_blob(d->ieee_addr, "local_temperature_calibrati", &o) &&
                      read_attr_blob(d->ieee_addr, "local_temperature_calibration", &o),
                  "  and the saved record is rewritten without it");
        }
        device_shadow_remove(O);
        device_shadow_remove(O2);
    }

    // ── G28b real_27_character_keys_stay: a key of exactly 27 characters that is a device's own ──
    // Icon2 has occupied_heating_setpoint_1 (27) beside occupied_heating_setpoint_10..15.
    {
        printf("\nG28b real_27_character_keys_stay\n");
        nvs_stub_reset();
        const char* k27 = "occupied_heating_setpoint_1";
        ZclAttribute a{}, b{};
        zcl_attr_set_int(&a, k27, 2100, VAL_INT);
        zcl_attr_set_int(&b, "occupied_heating_setpoint_10", 1800, VAL_INT);
        ShadowAttr o{};
        // Stored by this firmware: never a cut key.
        const uint64_t N = 0x00158D000A0B0C36ULL;
        ZapDevice nd{};
        nd.ieee_addr = N;
        device_shadow_process(&nd, &a, 1);
        device_shadow_process(&nd, &b, 1);
        CHECK(device_shadow_get_attr(N, k27, &o) && o.int_val == 2100, "a key this firmware stored stays");
        // From the old firmware's record, then reported under its own name: a real key.
        const uint64_t V = 0x00158D000A0B0C37ULL;
        ShadowAttr old = make_attr(k27, VAL_INT, 2000, 0);
        seed_attr_blob(V, &old, 1, false);
        ZapDevice vd{};
        vd.ieee_addr = V;
        device_shadow_restore_from_pool(&vd, 1);
        device_shadow_process(&vd, &a, 1);
        device_shadow_process(&vd, &b, 1);
        CHECK(device_shadow_get_attr(V, k27, &o) && o.int_val == 2100 &&
                  device_shadow_get_attr(V, "occupied_heating_setpoint_10", &o),
              "an old record's 27-character key the device reported itself stays");
        device_shadow_remove(N);
        device_shadow_remove(V);
    }

    // ── G29 no_memory_at_boot: saved keys that did not load are never overwritten ──
    {
        printf("\nG29 no_memory_at_boot\n");
        nvs_stub_reset();
        const uint64_t H = 0x00158D000A0B0C38ULL;
        ShadowAttr saved[2] = { make_attr("calibration", VAL_INT, 7, 0), make_attr("mode", VAL_INT, 2, 0) };
        seed_attr_blob(H, saved, 2, false);
        const std::vector<uint8_t> before = raw_blob('a', H);
        ZapDevice hd{};
        hd.ieee_addr = H;
        g_stub_spiram_fail = true;     // PSRAM is out at boot: the record does not load
        device_shadow_restore_from_pool(&hd, 1);
        g_stub_spiram_fail = false;
        ShadowAttr o{};
        CHECK(!device_shadow_get_attr(H, "calibration", &o), "fixture: the saved keys did not load");
        ZclAttribute rep{};
        zcl_attr_set_int(&rep, "state", 1, VAL_BOOL);
        device_shadow_process(&hd, &rep, 1);
        device_shadow_flush_now();
        CHECK(raw_blob('a', H) == before, "a report does not overwrite the record that did not load");
        g_stub_spiram_fail = true;
        run_one_sweep();               // the sweep tries the load again: still no memory
        g_stub_spiram_fail = false;
        device_shadow_flush_now();
        CHECK(raw_blob('a', H) == before && !device_shadow_get_attr(H, "calibration", &o),
              "  nor while the load keeps failing");
        g_stub_ticks = pdMS_TO_TICKS(61000);   // a minute on: the next retry is due
        run_one_sweep();               // memory again: the load succeeds, the saved keys join the new one
        g_stub_ticks = 0;
        CHECK(device_shadow_get_attr(H, "calibration", &o) && o.int_val == 7 && device_shadow_get_attr(H, "mode", &o) &&
                  device_shadow_get_attr(H, "state", &o) && o.int_val == 1,
              "once it loads, the saved keys join the reported one");
        device_shadow_flush_now();
        CHECK(read_attr_blob(H, "calibration", &o) && read_attr_blob(H, "mode", &o) && read_attr_blob(H, "state", &o),
              "  and the record is written with all three");
        device_shadow_remove(H);
    }

    // ── G29b late_load_drops_cut_key: the whole key arrived while the old record was held ──
    // The late merge must not bring back the 27-character key the old firmware cut (review N3).
    {
        printf("\nG29b late_load_drops_cut_key\n");
        nvs_stub_reset();
        const uint64_t H = 0x00158D000A0B0C39ULL;
        ShadowAttr saved[2] = { make_attr("local_temperature_calibrati", VAL_INT, -15, 0), make_attr("mode", VAL_INT, 2, 0) };
        seed_attr_blob(H, saved, 2, false);   // the old 84-byte records
        ZapDevice hd{};
        hd.ieee_addr = H;
        g_stub_spiram_fail = true;     // PSRAM is out at boot: the record does not load
        device_shadow_restore_from_pool(&hd, 1);
        g_stub_spiram_fail = false;
        ZclAttribute full{};
        zcl_attr_set_int(&full, "local_temperature_calibration", -20, VAL_INT);
        device_shadow_process(&hd, &full, 1);   // the whole key, while the record is held
        g_stub_ticks = pdMS_TO_TICKS(61000);
        run_one_sweep();               // memory again: the record loads late and merges
        g_stub_ticks = 0;
        ShadowAttr o{};
        CHECK(device_shadow_get_attr(H, "mode", &o) && o.int_val == 2, "fixture: the held record merged");
        CHECK(!device_shadow_get_attr(H, "local_temperature_calibrati", &o) &&
                  device_shadow_get_attr(H, "local_temperature_calibration", &o) && o.int_val == -20,
              "the cut key does not come back beside the whole one");
        device_shadow_flush_now();
        CHECK(!read_attr_blob(H, "local_temperature_calibrati", &o) &&
                  read_attr_blob(H, "local_temperature_calibration", &o) && read_attr_blob(H, "mode", &o),
              "  nor in the record written after the merge");
        device_shadow_remove(H);
    }

    // ── G30 long_texts: values past a slot, up to ZHAC_TEXT_MAX - 1 (round 2026-12-07 C10) ──
    {
        printf("\nG30 long_texts\n");
        nvs_stub_reset();
        const uint64_t L = 0x00158D000A0B0C40ULL;
        make_known(L);
        // An FP400 zone list as JSON text, about 115 bytes a zone.
        std::string zones = "[";
        for (int i = 1; i <= 6; i++)
            zones += std::string(i > 1 ? "," : "") + "{\"zone_id\":" + std::to_string(i) +
                     ",\"name\":\"zone " + std::to_string(i) + "\",\"x\":[0,100],\"y\":[0,200],\"sensitivity\":\"high\"}";
        zones += "]";
        CHECK(zones.size() > 300 && zones.size() < ZHAC_TEXT_MAX, "fixture: a 300+ byte text");
        ZclAttribute z{};
        zcl_attr_set_str(&z, "native_zones", "");
        CHECK(device_shadow_text_put(L, "native_zones", zones.data(), zones.size(), z.str_val) &&
                  z.str_val[0] == kZclLongMark && strlen(z.str_val) == kZclLongMarkLen,
              "a long text is put; its slot holds the 9-byte marker");
        device_shadow_process_ieee(L, &z, 1);
        ShadowAttr o{};
        {
            ShadowText t;
            CHECK(device_shadow_get_attr(L, "native_zones", &o) && device_shadow_text(L, "native_zones", o.str_val, &t) &&
                      t.s == zones && t.len == zones.size(),
                  "readers get the whole text back from the slot");
        }
        char again[ATTR_STR_MAX] = {}, changed[ATTR_STR_MAX] = {};
        std::string zones2 = zones;
        zones2[zones2.size() - 3] = 'w';
        CHECK(device_shadow_text_put(L, "native_zones", zones.data(), zones.size(), again) && strcmp(again, z.str_val) == 0,
              "the same text gives the same marker: the pipeline sees no change");
        CHECK(device_shadow_text_put(L, "native_zones", zones2.data(), zones2.size(), changed) &&
                  strcmp(changed, z.str_val) != 0,
              "a changed text gives another marker: the pipeline sees a change");
        {
            ShadowText t;
            CHECK(device_shadow_text(L, "native_zones", z.str_val, &t) && t.s == zones2,
                  "an older marker still reads the key's latest text");
        }
        const std::string max(ZHAC_TEXT_MAX - 1, 'x'), over(ZHAC_TEXT_MAX, 'x');
        char slot[ATTR_STR_MAX] = {};
        CHECK(device_shadow_text_put(L, "history", max.data(), max.size(), slot), "1023 bytes are taken");
        CHECK(!device_shadow_text_put(L, "history2", over.data(), over.size(), slot), "1024 bytes are refused");
        {
            ShadowText t;
            CHECK(device_shadow_text(L, "plain", "eco", &t) && strcmp(t.s, "eco") == 0 && !t.owned,
                  "a short text reads as itself, no copy");
        }
        // The set path's optimistic text: a schedule as JSON text, 200 bytes.
        const std::string sched = "{\"monday\":\"" + std::string(180, '1') + "\"}";
        device_shadow_update_optimistic_text(L, "weekly_schedule", sched.c_str(), true);
        {
            ShadowText t;
            CHECK(device_shadow_get_attr(L, "weekly_schedule", &o) && o.str_val[0] == kZclLongMark &&
                      device_shadow_text(L, "weekly_schedule", o.str_val, &t) && t.s == sched,
                  "an optimistic long text is kept whole");
        }
        device_shadow_update_optimistic_text(L, "mode", "eco", true);
        device_shadow_flush_now();
        CHECK(read_attr_blob(L, "mode", &o) && !read_attr_blob(L, "native_zones", &o) &&
                  !read_attr_blob(L, "weekly_schedule", &o),
              "a long text's marker is never written to flash; the short text beside it is");
        // A short value for the key drops its long text.
        char sched_mark[ATTR_STR_MAX] = {};
        CHECK(device_shadow_get_attr(L, "weekly_schedule", &o), "fixture: the schedule's marker");
        memcpy(sched_mark, o.str_val, sizeof(sched_mark));
        char shorter[ATTR_STR_MAX] = {};
        CHECK(device_shadow_text_put(L, "weekly_schedule", "{}", 2, shorter) && strcmp(shorter, "{}") == 0,
              "a short text is stored as itself");
        {
            ShadowText t;
            CHECK(!device_shadow_text(L, "weekly_schedule", sched_mark, &t), "  and the key's long text is gone");
        }
        CHECK(device_shadow_remove_attr(L, "native_zones"), "fixture: remove_attr");
        {
            ShadowText t;
            CHECK(!device_shadow_text(L, "native_zones", z.str_val, &t), "remove_attr drops the key's long text");
        }
        device_shadow_remove(L);
        {
            ShadowText t;
            CHECK(!device_shadow_text(L, "history", slot, &t), "removing the device drops its long texts");
        }
        // Full table: the text put longest ago gives way, nothing grows past kLongTexts.
        const uint64_t M = 0x00158D000A0B0C41ULL;
        char first[ATTR_STR_MAX] = {}, last[ATTR_STR_MAX] = {};
        bool all = true;
        for (int i = 0; i <= kLongTexts; i++) {
            char key[16];
            snprintf(key, sizeof(key), "k%d", i);
            const std::string v = std::string(120, 'a') + std::to_string(i);
            all &= device_shadow_text_put(M, key, v.data(), v.size(), i == 0 ? first : last);
        }
        {
            ShadowText t0, tn;
            char lastkey[16];
            snprintf(lastkey, sizeof(lastkey), "k%d", (int)kLongTexts);
            CHECK(all && !device_shadow_text(M, "k0", first, &t0) && device_shadow_text(M, lastkey, last, &tn) &&
                      tn.len == 120 + 2,
                  "a full table: the oldest text gives way to the new one");
        }
        g_stub_spiram_fail = true;
        CHECK(!device_shadow_text_put(M, "k70", max.data(), max.size(), slot), "no PSRAM: the long text is refused");
        g_stub_spiram_fail = false;
        // Fix round 1 (review M7): a set-path text that looks like a marker is still that text.
        const char forged[] = "\x1e" "12345678";
        char fslot[ATTR_STR_MAX] = {};
        ShadowText tf;
        CHECK(device_shadow_text_put(M, "forged", forged, 9, fslot) && device_shadow_text(M, "forged", fslot, &tf) &&
                  strcmp(tf.s, forged) == 0,
              "a text shaped like a marker reads back as itself");
        // A JSON-marked put keeps the flag, short or long.
        char jslot[ATTR_STR_MAX] = {};
        ShadowText tj;
        CHECK(device_shadow_text_put(M, "zones", "[1]", 3, jslot, true) && jslot[0] == kZclLongMark &&
                  device_shadow_text(M, "zones", jslot, &tj) && tj.json && strcmp(tj.s, "[1]") == 0,
              "a JSON text, even a short one, is kept in the table and read back as JSON");
    }

    // ── G31 keep: a state-only write is a confirmed state change (C10 fix round 2) ──
    // ZCL_ATTR (rules see it) with the rule hop it came from, past the pipeline's throttle and filter (the value is
    // final, nothing will report it again), and nothing at all when the shadow already holds that value (a rule that
    // writes what triggered it stops there).
    {
        printf("\nG31 keep\n");
        const uint64_t K = 0x00158D000A0B0C50ULL;
        DeviceConfig c{};
        c.throttle_ms    = 60000;
        c.filtered_count = 1;
        snprintf(c.filtered[0], sizeof(c.filtered[0]), "%s", "sensor_mode");
        device_shadow_set_config(K, &c);
        ZclAttribute warm{};
        zcl_attr_set_int(&warm, "battery", 90, VAL_INT);
        device_shadow_process_ieee(K, &warm, 1);   // takes the throttle window
        device_shadow_flush_now();                  // saved: from here only a kept value can mark the entry dirty
        ZclAttrEvent got{};
        int zcl = 0, opt = 0;
        auto noop = [](const Event&) {};
        EventSubHandle hz = event_bus_subscribe(EventType::ZCL_ATTR, noop,
            [&](const Event& e) { zcl++; got = *reinterpret_cast<const ZclAttrEvent*>(e.data); return false; });
        EventSubHandle ho = event_bus_subscribe(EventType::SHADOW_OPTIMISTIC, noop,
            [&](const Event&) { opt++; return false; });
        ZclAttribute a{};
        zcl_attr_set_str(&a, "sensor_mode", "contact");
        a.hop = 3;
        CHECK(device_shadow_keep(K, &a) && zcl == 1 && opt == 0 && got.hop == 3 && strcmp(got.key, "sensor_mode") == 0,
              "a kept value: one ZCL_ATTR with its hop, no optimistic event");
        ShadowAttr o{};
        CHECK(device_shadow_get_attr(K, "sensor_mode", &o) && strcmp(o.str_val, "contact") == 0,
              "  kept past the throttle window and the filter list");
        CHECK(device_shadow_keep(K, &a) && zcl == 1, "the same value again: held (true), no event (no loop)");
        zcl_attr_set_str(&a, "sensor_mode", "window");
        CHECK(device_shadow_keep(K, &a) && zcl == 2, "another value: kept and published");
        // C10 phase B: a kept value persists like a reported one (the entry is marked dirty) ...
        device_shadow_flush_now();
        ShadowAttr p{};
        CHECK(read_attr_blob(K, "sensor_mode", &p) && strcmp(p.str_val, "window") == 0,
              "  a kept value reaches the saved record");
        // ... and a device with no entry yet gets one, as its first report would (process_ieee).
        const uint64_t U = 0x0DEADULL;
        CHECK(device_shadow_keep(U, &a) && zcl == 3 && device_shadow_get_attr(U, "sensor_mode", &o) &&
              strcmp(o.str_val, "window") == 0, "a device with no entry: one is made, the value kept and published");
        device_shadow_flush_now();
        CHECK(read_attr_blob(U, "sensor_mode", &p), "  and saved");
        device_shadow_remove(U);
        // A full table: false (the set reports it), nothing published (C10 phase B fix round 1, M9).
        for (uint64_t f = 0; f < ZAP_MAX_DEVICES; ++f) {
            ZclAttribute w{};
            zcl_attr_set_int(&w, "battery", 50, VAL_INT);
            device_shadow_process_ieee(0x7000000ULL + f, &w, 1);
        }
        const int before = zcl;
        CHECK(!device_shadow_keep(0x0BADULL, &a) && zcl == before && !device_shadow_get_attr(0x0BADULL, "sensor_mode", &o),
              "a full table: false, nothing kept or published");
        for (uint64_t f = 0; f < ZAP_MAX_DEVICES; ++f) device_shadow_remove(0x7000000ULL + f);
        event_bus_unsubscribe(hz);
        event_bus_unsubscribe(ho);
        device_shadow_remove(K);
    }

    printf("\n%s — %d failure(s)\n", s_failures ? "FAILED" : "ALL PASS", s_failures);
    return s_failures ? 1 : 0;
}
