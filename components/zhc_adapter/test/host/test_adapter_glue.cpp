// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// zhc_adapter.cpp's glue, cut out at build time (see CMakeLists.txt): how a decoded report reaches the shadow
// bridge (review 2026-11-19 P3 #1), and, against the real scheduler (meter_poll.cpp), what answers the
// availability ping and when a ping is booked (research 2026-11-18 B7, review P3 #3 and #4), and what a send nobody
// took does to it (B1).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "meter_poll.hpp"
#include "zhc_adapter.h"
#include "zhc/runtime/dispatch.hpp"
#include "zhc/zcl/decoder.hpp"   // decode_for_def: the real decode_frame

// Every log line the glue writes, formatted (the secret checks read it back).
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
#define ESP_LOGD(tag, ...) log_sink(tag, __VA_ARGS__)
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) (ms)
#define portMAX_DELAY 0xFFFFFFFFu
using SemaphoreHandle_t = int*;
static int               g_mtx_storage;
static SemaphoreHandle_t g_meter_mtx = &g_mtx_storage;
static int  xSemaphoreTake(SemaphoreHandle_t, std::uint32_t) { return pdTRUE; }
static void xSemaphoreGive(SemaphoreHandle_t) {}
static const char* TAG = "zhc_adapter";

constexpr std::uint32_t kPingIntervalMs = 10u * 60u * 1000u;
static std::uint32_t g_now = 0;
static std::uint32_t wake_now_ms() { return g_now; }
static zhac_meter::Scheduler    g_meter;
static zhac_seen_fn_t           g_seen_cb  = nullptr;
static zhac_configure_read_fn_t g_cfg_read = nullptr;
static zhac_shadow_update_fn_t  g_shadow_update = nullptr;

// What the definition checks make of a frame from a device the hub has no definition for: nothing.
static int  g_decoded = 0;
static bool g_published = false;   // the last decode published its keys (a retry's replay does not)
static bool decode_frame(uint64_t, const char*, const char*, uint16_t, uint16_t, uint8_t, uint8_t, const uint8_t*,
                         size_t, bool publish = true) {
    g_decoded++;
    g_published = publish;
    return false;
}
void ping_heard(uint64_t ieee);

// The registries no_supplement() reads: a stand-in Aqara and Livolo definition, and one from elsewhere.
#include "zhc/devices/livolo_registry.hpp"
#include "zhc/devices/lumi_registry.hpp"
static const zhc::PreparedDefinition kAqara{}, kLivolo2Gang{}, kOther{};
namespace zhc::devices::lumi {
const PreparedDefinition* const kLumiRegistry[] = {&kAqara};
const std::size_t kLumiRegistryCount = 1;
}  // namespace zhc::devices::lumi
namespace zhc::devices::livolo {
const PreparedDefinition* const kLivoloRegistry[] = {&kLivolo2Gang};
const std::size_t kLivoloRegistryCount = 1;
}  // namespace zhc::devices::livolo

// The node's simple descriptors, for a bind / report row with endpoint 0: a Develco sensor with temperature on its
// vendor endpoints 35 and 38; and kAsleep, whose descriptors the interview never got (-1).
constexpr std::uint64_t kAsleep = 0x0015BC00000000AAULL;
static int g_lookups = 0;
static int develco_endpoints(uint64_t ieee, uint16_t cluster, uint8_t* out, size_t cap) {
    g_lookups++;
    if (ieee == kAsleep) return -1;
    if (cluster != 0x0402 || cap < 2) return 0;
    out[0] = 35;
    out[1] = 38;
    return 2;
}
static zhac_node_endpoints_fn_t g_node_endpoints = nullptr;

// What the exposes list and the gang list are built from: the definition, the supplement next to it, and the rows
// a Tuya datapoint map yields (stand-ins for the adapter's lookups).
#include <memory>
#include "definitions/_generic/_shared.hpp"
#include "zhc/runtime/expose_range.hpp"
#include "onoff_gangs.hpp"
namespace zhc::generic {
ColorHexSupport color_hex_support(const PreparedDefinition&) { return {}; }
}  // namespace zhc::generic
static zhac_local_exposes_fn s_local_exposes = nullptr;
static const zhc::PreparedDefinition* g_def  = nullptr;
static const zhc::PreparedDefinition* g_supp = nullptr;
static const zhc::PreparedDefinition* resolve_definition(uint64_t, const char*, const char*) { return g_def; }
// The registry lookup behind zhac_adapter_power_source_override / _when_unknown: one TS011F plug (mains when unknown) and one
// forced one, found by model id and manufacturer as the library's match would (the real fingerprints are pinned by embedded-zhc's t34).
static zhc::PreparedDefinition g_ps_plug{}, g_ps_forced{};
// TELINK / TLSR82xx: the 2 button remote only at application version 0 (its fingerprint names it; the hub passes no endpoints), else the
// plain-model definition EGLO 99106 (embedded-zhc Task 40, probe-diff).
static zhc::PreparedDefinition g_lbl_remote{}, g_lbl_eglo{};
static const zhc::PreparedDefinition* find_definition(const char* model_id, const char* manu, int app_version = -1) {
    if (!model_id) return nullptr;
    if (std::strcmp(model_id, "TLSR82xx") == 0 && manu && std::strcmp(manu, "TELINK") == 0) return app_version == 0 ? &g_lbl_remote : &g_lbl_eglo;
    if (std::strcmp(model_id, "R4VER") == 0 && manu && std::strcmp(manu, "TELINK") == 0) return app_version == 0 ? &g_lbl_remote : nullptr;   // R4: only at version 0
    if (std::strcmp(model_id, "TS011F") == 0 && manu && std::strcmp(manu, "_TZ3000_okaz9tjs") == 0) return &g_ps_plug;
    if (std::strcmp(model_id, "TS0012") == 0) return &g_ps_forced;
    return nullptr;
}
static const zhc::PreparedDefinition* resolve_supplement(uint64_t, const char*, const char*,
                                                         const zhc::PreparedDefinition*) { return g_supp; }
// The decoder a datapoint map hangs on; dp_map_of() only compares its address.
#include "definitions/tuya/_shared.hpp"
namespace zhc::tuya {
bool fz_tuya_datapoints(std::span<const TuyaDpRecord>, const DecodedMessage&, const FzConverter&, const PreparedDefinition&,
                        RuntimeContext&, FixedPayload<ZHC_FIXED_PAYLOAD_CAP>&) { return false; }
}  // namespace zhc::tuya
static bool g_synth_no_memory = false;   // the real one's two blocks could not be allocated
static std::size_t synth_tuya_exposes(const zhc::PreparedDefinition*, std::unique_ptr<zhc::Expose[]>& out,
                                      std::unique_ptr<const char*[]>& labels) {
    if (g_synth_no_memory) return ZHAC_ADAPTER_NO_MEMORY;
    out.reset(new zhc::Expose[2]{{"temperature", zhc::ExposeType::Numeric, zhc::Access::State, "°C", nullptr, nullptr, 0},
                                 {"state_l1", zhc::ExposeType::Binary, zhc::Access::StateSet, nullptr, nullptr, nullptr, 0}});
    labels.reset(new const char*[1]);
    return 2;
}

// The kept meter pairs (attr_* bridges, D2 fix round 1 I2): a slot table of 8 devices, a flash of blobs per IEEE.
#include <algorithm>
#include <map>
#include "attr_store.hpp"
#include "zhc/runtime/attr_store.hpp"   // kStepFlagEveryEndpoint
#ifndef ESP_LOGI
#define ESP_LOGI(tag, ...) log_sink(tag, __VA_ARGS__)
#endif
struct BridgeAddr { std::uint64_t ieee; std::uint16_t nwk; bool ok; };
static BridgeAddr bridge_addr_for(std::uint16_t idx) {
    return idx < 8 ? BridgeAddr{0xAB00000000000000ULL + idx, 0x1000, true} : BridgeAddr{0, 0, false};
}
static int               g_attr_mtx_storage;
static SemaphoreHandle_t g_attr_mtx = &g_attr_mtx_storage;
static zhac_attr::Kept<8, 64> g_kept;
static std::uint8_t g_attr_blob[64 * zhac_attr::kRecBytes];
static std::uint8_t g_attr_flush_blob[64 * zhac_attr::kRecBytes];
static std::map<std::uint64_t, std::vector<std::uint8_t>> g_flash;
static int  g_flash_writes = 0, g_flash_reads = 0;
static bool g_flash_broken = false;
static int flash_load(uint64_t ieee, uint8_t* out, size_t cap) {
    g_flash_reads++;
    if (g_flash_broken) return -1;
    auto it = g_flash.find(ieee);
    if (it == g_flash.end()) return 0;
    const std::size_t n = std::min(cap, it->second.size());
    std::memcpy(out, it->second.data(), n);
    return static_cast<int>(n);
}
static bool g_flash_fails = false;   // NVS refuses the write (full, worn page)
static std::uint64_t g_flash_fails_for = 0;   // NVS refuses this one device's write
static bool flash_save(uint64_t ieee, const uint8_t* blob, size_t len) {
    g_flash_writes++;
    if (g_flash_fails || ieee == g_flash_fails_for) return false;
    if (len) g_flash[ieee].assign(blob, blob + len);
    else g_flash.erase(ieee);
    return true;
}
static zhac_attr_blob_load_fn_t g_attr_load = flash_load;
static zhac_attr_blob_save_fn_t g_attr_save = flash_save;
// For the pairs' re-read (D2 fix round 2, N2): the meter's registry definition and the configure read hook.
static const zhc::PreparedDefinition* g_reread_def = nullptr;
static const zhc::PreparedDefinition* registry_def_of(std::uint16_t) { return g_reread_def; }
struct ReadSent { std::uint16_t idx; std::uint8_t ep; std::uint16_t cluster; std::uint8_t count; };
static std::vector<ReadSent> g_reads_sent;
static bool configure_read_bridge(std::uint16_t idx, std::uint8_t ep, std::uint16_t cluster, const std::uint8_t*,
                                  std::uint8_t count, std::uint16_t) {
    g_reads_sent.push_back({idx, ep, cluster, count});
    return true;
}

// The reply path (C9): what configure_cmd_bridge, wall_clock_bridge, zhac_adapter_announced and
// zhac_adapter_answers_read reach — the platform's cmd transport, the state text, the device slot.
#include "time_attrs.hpp"
struct CmdSent { std::uint64_t ieee; std::uint16_t nwk; std::uint8_t ep; std::uint16_t cluster; std::uint8_t cmd;
                 std::vector<std::uint8_t> body; std::uint8_t flags; std::uint16_t manu; std::uint8_t tsn; };
static std::vector<CmdSent> g_cmds;
static bool platform_cmd(uint64_t ieee, uint16_t nwk, uint8_t ep, uint16_t cluster, uint8_t cmd, const uint8_t* p,
                         uint8_t n, uint8_t flags, uint16_t manu, uint8_t tsn) {
    g_cmds.push_back({ieee, nwk, ep, cluster, cmd, std::vector<std::uint8_t>(p, p + n), flags, manu, tsn});
    return true;
}
static zhac_configure_cmd_fn_t g_cfg_cmd = nullptr;
static zhac_state_text_fn_t    g_state_text = nullptr;
static bool state_text_bridge(std::uint16_t, const char*, char*, std::size_t) { return false; }
static std::uint32_t now_ms() { return 0; }
constexpr std::size_t   kMaxDevices = 8;
constexpr std::uint16_t kInvalidDeviceIndex = 0xFFFF;
static zhc::RuntimeStore<kMaxDevices> g_store;
static std::uint16_t g_announce_idx = 3;
static std::uint16_t resolve_device_index(std::uint64_t) { return g_announce_idx; }
static std::uint16_t g_runtime_nwk = 0;
extern "C" void zhac_adapter_set_runtime_addr(uint64_t, uint16_t nwk) { g_runtime_nwk = nwk; }
static std::uint16_t g_asked_cluster = 0;
static bool g_clock_set = true;   // SNTP has set the hub clock
static bool hub_clock_set() { return g_clock_set; }
namespace zhc {
bool answers_read(const PreparedDefinition& def, std::uint16_t cluster_id) {
    g_asked_cluster = cluster_id;
    return def.model && std::strcmp(def.model, "SWV-ZF2") == 0;
}
}  // namespace zhc

// C10 (round 2026-12-07): the send path's tail (send_encoded) and a definition's polls (poll_rows_of, run_poll_row,
// poll_callback) against stand-ins for the radio, the wake queue, the read-back queue and the configure context.
#include <atomic>
#include "wake_queue.hpp"   // zhac_wake::Later (W6-H4)
static zhac_af_send_fn_t g_af_send = nullptr;
struct WakeHold { std::string key; std::size_t len; std::uint16_t profile; std::uint8_t src_ep, part; std::uint16_t gap;
                  std::uint32_t msg; };
static std::vector<WakeHold> g_holds;
static void wake_hold(uint64_t, const char* key, bool, uint8_t, uint16_t, const uint8_t*, size_t len, uint8_t,
                      uint16_t profile, uint8_t src_ep = 0, uint8_t part = 0, uint16_t gap_ms = 0, uint32_t msg = 0,
                      const zhc::Value* = nullptr) {
    g_holds.push_back({key, len, profile, src_ep, part, gap_ms, msg});
}
// W6-H4: a setting held for the device's next report, and a frame after its pause (the wake task's queues).
struct HeldPut { std::string qkey, key; std::uint8_t ep; };
static std::vector<HeldPut> g_held_puts;
static bool held_put(uint64_t, const char* qkey, const char* key, uint8_t ep, const zhc::Value&) {
    g_held_puts.push_back({qkey, key, ep});
    return true;
}
static std::vector<zhac_wake::Later> g_laters;
static bool g_later_room = true;
static bool later_push(const zhac_wake::Later& l) {
    if (g_later_room) g_laters.push_back(l);
    return g_later_room;
}
static int g_readbacks = 0;
static void readback_request(uint64_t, uint16_t, uint8_t, const zhc::TzReadBack&) { g_readbacks++; }
static std::uint16_t g_latched_nwk = 0;
static void latch_cfg_nwk(std::uint16_t, std::uint16_t nwk) { g_latched_nwk = nwk; }
static void configure_ctx(zhc::RuntimeContext& ctx, std::uint16_t idx, std::uint16_t nwk) {
    ctx.device_index = idx;
    ctx.device_nwk   = nwk;
    ctx.configure_sleep = [](std::uint16_t) {};   // as the real one: the poll callback must take it away
}
static zhc::TimerScheduler g_timer_scheduler{};   // hub_ctx hands it over; never called here

// W6-B fix round 3: the RPC task's queue, its done hook, and the wake queue's side of a Write Attributes Response.
#include <chrono>
#include <thread>
#include "tz_send.hpp"   // zhac_tz::Status, src/rpc_gate.hpp
static zhac_rpc::Worker<> g_rpc;
static int                g_rpc_task_storage;
static void*              g_rpc_task = &g_rpc_task_storage;   // the RPC task runs
static zhac_rpc_done_fn_t g_rpc_done = nullptr;
static int g_wake_rsps = 0;
static void wake_write_rsp(uint64_t, uint16_t, uint8_t, const uint8_t*, size_t) { g_wake_rsps++; }
static int g_settles = 0;   // the RPC task's pauses after a failed RPC (W6-B fix round 4, m-f)
static void rpc_settle() { g_settles++; }
#include "zhc/zcl/header.hpp"   // write_rsp_heard: parse_zcl_header
static void write_rsp_heard(uint64_t ieee, uint16_t cluster_id, const uint8_t* zcl, size_t zcl_len);

// The classifier behind zhac_adapter_support (src/zhc_adapter_fallback.cpp, tested in its own suite): here it only
// records whether the adapter found a registry definition.
#include "zhc_adapter_fallback.hpp"
static int  g_classify_calls = 0;
static bool g_classify_registry_def = false;
namespace zhc_fallback {
zhac_support_t classify(const ZapDevice&, bool registry_def, zhac_support_gap_t[], std::size_t* n_gaps) {
    g_classify_calls++;
    g_classify_registry_def = registry_def;
    *n_gaps = 0;
    return registry_def ? ZHAC_SUPPORT_DEFINITION : ZHAC_SUPPORT_NONE;
}
}  // namespace zhc_fallback

#include "adapter_glue.inc"

static int g_fail = 0;
static void expect(const char* what, bool ok) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_fail++;
}

constexpr std::uint64_t kPlug = 0x00158D0000000001ULL;
static const std::uint8_t kReadRsp[] = {0x18, 0x01, 0x01, 0x00, 0x00, 0x00, 0x20, 0x08};   // zclVersion 8

static void frame_from(uint64_t ieee) {
    zhac_adapter_try_decode(ieee, nullptr, nullptr, 0, 0x0000, 1, 200, kReadRsp, sizeof(kReadRsp));
}

// The radio, for the ping.
static int  g_sent = 0;
static bool nobody_answers(uint64_t, uint16_t, uint8_t, uint16_t, const uint8_t*, uint8_t, uint16_t) {
    g_sent++;
    return true;
}
static bool not_sent(uint64_t, uint16_t, uint8_t, uint16_t, const uint8_t*, uint8_t, uint16_t) {
    g_sent++;
    return false;   // the stack's buffers were full
}
// The answer is handled before the sending task books the ping (it was preempted in between).
static bool answers_at_once(uint64_t ieee, uint16_t, uint8_t, uint16_t, const uint8_t*, uint8_t, uint16_t) {
    g_sent++;
    frame_from(ieee);
    return true;
}

// The shadow bridge, for fire_shadow_updates.
struct ShadowCall { std::uint64_t ieee; std::string key; std::uint8_t kind; };
static std::vector<ShadowCall> g_shadow_calls;
static void shadow_bridge(uint64_t ieee, const char* key, uint8_t kind, int64_t, uint64_t, float, bool, const char*) {
    g_shadow_calls.push_back({ieee, key ? key : "", kind});
}

static std::uint64_t g_seen = 0;
static void seen(uint64_t ieee) { g_seen = ieee; }

// D2 fix round 1 (I2): the decode (Zigbee stack task) only updates RAM; the wake task's tick writes each changed
// device's blob once; a restart reads it back once.
static void kept_meter_pairs() {
    constexpr std::uint16_t kDev = 2;
    constexpr std::uint64_t kIeee = 0xAB00000000000002ULL;
    g_flash.clear();
    g_flash_writes = g_flash_reads = 0;
    // A first configure's four read answers on endpoint 1 (8 pair attributes), as the decoder hands them over.
    const std::uint16_t ids[] = {0x0605, 0x0604, 0x0603, 0x0602, 0x0601, 0x0600};
    const std::uint32_t vals[] = {10, 1, 1000, 1, 10, 1};
    for (int i = 0; i < 6; ++i) attr_save_bridge(kDev, 1, 0x0B04, ids[i], vals[i]);
    attr_save_bridge(kDev, 1, 0x0702, 0x0302, 1000);
    attr_save_bridge(kDev, 1, 0x0702, 0x0301, 1);
    std::uint32_t v = 0;
    expect("pairs: nothing written on the decode path", g_flash_writes == 0);
    expect("  but in use at once", attr_get_bridge(kDev, 1, 0x0B04, 0x0603, &v) && v == 1000);
    attr_flush();
    expect("  the tick writes the device's blob once", g_flash_writes == 1 && g_flash[kIeee].size() == 8 * 9);
    attr_flush();
    expect("  and nothing when nothing changed", g_flash_writes == 1);
    attr_save_bridge(kDev, 1, 0x0B04, 0x0605, 10);   // a re-read of the same value
    attr_flush();
    expect("  a value read again unchanged: no write", g_flash_writes == 1);

    // A new value, then a restart before the tick: what was written stays, the device's blob is read once.
    attr_save_bridge(kDev, 1, 0x0B04, 0x0605, 100);
    g_kept = zhac_attr::Kept<8, 64>{};
    g_flash_reads = 0;
    expect("restart: the written pairs come back",
           attr_get_bridge(kDev, 1, 0x0B04, 0x0605, &v) && v == 10 && attr_get_bridge(kDev, 1, 0x0702, 0x0302, &v) &&
               v == 1000);
    attr_get_bridge(kDev, 1, 0x0B04, 0x0603, &v);
    expect("  read from flash once per boot", g_flash_reads == 1);

    // Flash not readable: tried again at the next use, and the device's blob is not overwritten meanwhile.
    g_kept = zhac_attr::Kept<8, 64>{};
    g_flash_broken = true;
    g_flash_reads = 0;
    expect("unreadable flash: nothing restored", !attr_get_bridge(kDev, 1, 0x0B04, 0x0605, &v));
    attr_save_bridge(kDev, 2, 0x0B04, 0x0605, 10);
    attr_flush();
    expect("  the blob is not overwritten by what this boot saw", g_flash_writes == 1 && g_flash[kIeee].size() == 8 * 9);
    g_flash_broken = false;
    expect("  the next use reads it", attr_get_bridge(kDev, 1, 0x0B04, 0x0603, &v) && v == 1000 && g_flash_reads == 3);
    attr_flush();
    expect("  then both are written", g_flash_writes == 2 && g_flash[kIeee].size() == 9 * 9);

    // The configure walker asks for the endpoints that list a cluster (the meter rows' per-endpoint change).
    std::uint8_t eps[4] = {};
    g_node_endpoints = develco_endpoints;
    expect("endpoints of a cluster for the meter rows", attr_endpoints_bridge(kDev, 0x0402, eps, 4) == 2 && eps[0] == 35);
    g_node_endpoints = nullptr;
    expect("  unknown without descriptors", attr_endpoints_bridge(kDev, 0x0402, eps, 4) == -1);

    // N1: a write NVS refuses stays due and is tried again at the next tick.
    attr_save_bridge(kDev, 3, 0x0B04, 0x0605, 10);
    g_flash_fails = true;
    const int before = g_flash_writes;
    attr_flush();
    expect("refused write: tried once", g_flash_writes == before + 1 && g_flash[kIeee].size() == 9 * 9);
    g_flash_fails = false;
    attr_flush();
    expect("  and again at the next tick, then kept", g_flash_writes == before + 2 && g_flash[kIeee].size() == 10 * 9);
    attr_flush();
    expect("  then done", g_flash_writes == before + 2);

    // D2 M1 (W6-T2): one device whose write flash refuses does not hold the others back.
    attr_save_bridge(kDev, 1, 0x0B04, 0x0605, 20);   // device 2 (fails)
    attr_save_bridge(5, 1, 0x0B04, 0x0605, 30);      // device 5
    g_flash_fails_for = kIeee;
    const int before2 = g_flash_writes;
    attr_flush();
    expect("a refused device: the next one is still written in the same tick",
           g_flash_writes == before2 + 2 && g_flash.count(0xAB00000000000005ULL) == 1);
    g_flash_fails_for = 0;
    attr_flush();
    expect("  and the refused one at the next tick", g_flash_writes == before2 + 3);
    attr_flush();
    expect("  then done", g_flash_writes == before2 + 3);
    g_flash.erase(0xAB00000000000005ULL);
}

// N2: a meter whose pairs never reached flash (a restart before the tick, a refused write) reads them again once
// per boot, a minute after its first value lookup found none kept -- configure DONE is persisted and never re-runs.
static const std::uint8_t kPairAc[] = {0x05, 0x06, 0x04, 0x06};   // acPowerDivisor, acPowerMultiplier
static const std::uint8_t kPairSe[] = {0x01, 0x03, 0x02, 0x03};   // multiplier, divisor
static const std::uint8_t kOnOffStartUp[] = {0x03, 0x40};
static const zhc::ConfigStep kMeterSteps[] = {
    {zhc::ConfigStepOp::Read, 0, 0x0B04, 0, zhc::kStepFlagEveryEndpoint, kPairAc, sizeof(kPairAc), 0, 0},
    {zhc::ConfigStepOp::Read, 1, 0x0006, 0, 0, kOnOffStartUp, sizeof(kOnOffStartUp), 0, 0},   // not a pair
    {zhc::ConfigStepOp::Read, 5, 0x0702, 0, 0, kPairSe, sizeof(kPairSe), 0, 0},
};
static void meter_pairs_read_again() {
    constexpr std::uint16_t kDev = 4;
    zhc::PreparedDefinition meter{};
    meter.config_steps = kMeterSteps;
    meter.config_steps_count = sizeof(kMeterSteps) / sizeof(kMeterSteps[0]);
    g_reread_def = &meter;
    g_flash.clear();
    g_kept = zhac_attr::Kept<8, 64>{};
    g_reads_sent.clear();
    std::uint32_t v = 0;
    g_now = 1000;
    attr_get_bridge(kDev, 1, 0x0B04, 0x0605, &v);   // after a boot: the first meter frame, nothing kept
    g_now = 1000 + 30000;
    attr_flush();
    expect("pairs missing: not re-read before a minute", g_reads_sent.empty());
    g_now = 1000 + 60000;
    attr_flush();
    expect("  then re-read once: its pair Read steps, as configure sends them",
           g_reads_sent.size() == 2 && g_reads_sent[0].ep == 0 && g_reads_sent[0].cluster == 0x0B04 &&
               g_reads_sent[0].count == 2 && g_reads_sent[1].ep == 5 && g_reads_sent[1].cluster == 0x0702);
    g_now += 120000;
    attr_flush();
    expect("  once per boot", g_reads_sent.size() == 2);

    // A device whose configure stores its pairs within the minute (a join) is not read again.
    g_reads_sent.clear();
    g_now = 500000;
    attr_get_bridge(5, 1, 0x0B04, 0x0605, &v);
    attr_save_bridge(5, 1, 0x0B04, 0x0605, 10);
    g_now += 61000;
    attr_flush();
    expect("pairs kept meanwhile: no re-read", g_reads_sent.empty());

    // A definition with no pair reads (a pinned or plain meter) reads nothing.
    g_reread_def = nullptr;
    g_now = 900000;
    attr_get_bridge(6, 1, 0x0B04, 0x0605, &v);
    g_now += 61000;
    attr_flush();
    expect("no meter definition: nothing read", g_reads_sent.empty());
}

// N4: a scaled reportable change wider than the attribute (5 W x divisor 10000 = 50000 in an int16) is clamped
// to the type's largest change instead of wrapping negative.
static void report_change_clamped() {
    expect("int16 activePower 50000 -> 32767", clamp_report_change(0x29, 50000) == 32767);
    expect("uint16 rmsVoltage 5 x 20000 -> 65535", clamp_report_change(0x21, 100000) == 65535);
    expect("int8 powerFactor 1000 -> 127", clamp_report_change(0x28, 1000) == 127);
    expect("uint8 300 -> 255", clamp_report_change(0x20, 300) == 255);
    expect("int24 / uint24", clamp_report_change(0x2A, 0x1000000) == 0x7FFFFF && clamp_report_change(0x22, 0x1000000) == 0xFFFFFF);
    expect("in range: as is", clamp_report_change(0x29, 50) == 50 && clamp_report_change(0x21, 65535) == 65535);
    expect("uint48 energy fits", clamp_report_change(0x25, 360000) == 360000);
    expect("discrete types untouched", clamp_report_change(0x10, 1) == 1 && clamp_report_change(0x30, 7) == 7);
}

// A mains device, quiet long enough to be pinged; the clock at its ping.
static std::uint32_t pinged_with(zhac_configure_read_fn_t radio) {
    g_meter.forget(kPlug);
    g_meter.add(kPlug, 0x1234, 0, 0, 60u * 1000u, true, 1, kPingIntervalMs);
    g_now = kPingIntervalMs + zhac_meter::kPingJitterMs;
    g_cfg_read = radio;
    g_sent = 0;
    ping_quiet_device(g_now);
    return g_now;
}

// Long enough for an offline verdict: the ping's answer window, and an hour of silence.
static std::size_t offline_after_wait(std::uint32_t ping_at) {
    std::uint64_t out[4];
    return g_meter.take_offline(ping_at + zhac_meter::kActiveOfflineMs, out, 4);
}

// C9: a definition's reply leaves with its manufacturer code, direction, TSN and endpoint; a Device Announce
// reaches on_event with the send hooks and the announced address; the backend asks whether a definition answers
// a read itself.
static std::uint16_t g_event_idx = 0;
static zhc::EventId  g_event = zhc::EventId::FirstSeen;
static void announce_reply(std::uint16_t idx, zhc::EventId e, zhc::RuntimeContext& ctx) {
    g_event_idx = idx;
    g_event = e;
    const std::uint8_t body[] = {0x20};
    zhc::TimeAttrs t{};
    if (ctx.configure_cmd && ctx.wall_clock && ctx.wall_clock(t) == (time(nullptr) > zhac_time::kEpoch2000))
        ctx.configure_cmd(idx, 9, 0xFC00, 0x81, body, 1,
                          zhc::kStepFlagServerToClient | zhc::kStepFlagDisableDefaultResponse, 0x1078, 0);
}
static void reply_path() {
    g_cfg_cmd = platform_cmd;
    g_cmds.clear();
    const std::uint8_t body[] = {0x01, 0x02};
    expect("configure_cmd_bridge passes manufacturer code, direction and TSN",
           configure_cmd_bridge(2, 7, 0x000A, 0x01, body, 2, 0x39, 0x1078, 0x42) && g_cmds.size() == 1 &&
               g_cmds[0].ieee == 0xAB00000000000002ULL && g_cmds[0].nwk == 0x1000 && g_cmds[0].ep == 7 &&
               g_cmds[0].cluster == 0x000A && g_cmds[0].cmd == 0x01 && g_cmds[0].flags == 0x39 &&
               g_cmds[0].manu == 0x1078 && g_cmds[0].tsn == 0x42 && g_cmds[0].body.size() == 2);

    static zhc::PreparedDefinition thermostat{};
    thermostat.model = "SQ610RFNH";
    thermostat.on_event = announce_reply;
    g_def = &thermostat;
    g_cmds.clear();
    zhac_adapter_announced(0xAB00000000000003ULL, 0x4321, "SQ610RFNH", "Salus");
    expect("an announce reaches on_event (Announce) with the send hooks, to the announced address",
           g_event == zhc::EventId::Announce && g_event_idx == 3 && g_runtime_nwk == 0x4321 && g_cmds.size() == 1 &&
               g_cmds[0].ep == 9 && g_cmds[0].manu == 0x1078 &&
               g_cmds[0].flags == (zhc::kStepFlagServerToClient | zhc::kStepFlagDisableDefaultResponse));
    g_cmds.clear();
    g_event = zhc::EventId::FirstSeen;
    zhac_adapter_announced(0xAB00000000000003ULL, 0x4321, nullptr, nullptr);
    expect("an announce without identity does nothing", g_event == zhc::EventId::FirstSeen && g_cmds.empty());
    thermostat.on_event = nullptr;
    zhac_adapter_announced(0xAB00000000000003ULL, 0x4321, "SQ610RFNH", "Salus");
    expect("a definition without on_event: nothing", g_event == zhc::EventId::FirstSeen && g_cmds.empty());

    static zhc::PreparedDefinition valve{};
    valve.model = "SWV-ZF2";
    g_def = &valve;
    expect("answers_read asks the definition", zhac_adapter_answers_read(1, "SWV-ZF2", "SONOFF", 0x000A) &&
                                                  g_asked_cluster == 0x000A);
    g_clock_set = false;
    expect("answers_read: false while the hub clock is unset (the generic answer goes out)",
           !zhac_adapter_answers_read(1, "SWV-ZF2", "SONOFF", 0x000A));
    g_clock_set = true;
    g_def = &thermostat;
    expect("answers_read: a definition that does not answer", !zhac_adapter_answers_read(1, "SQ610RFNH", "", 0x000A));
    expect("answers_read: no identity", !zhac_adapter_answers_read(1, "", "", 0x000A));
    g_def = nullptr;
    g_cfg_cmd = nullptr;

    // M2: a retry the backend's filter caught reaches the definition for its replies, its keys not published again.
    const std::uint8_t sync[] = {0x1D, 0x78, 0x10, 0x31, 0x10};
    g_decoded = 0;
    zhac_adapter_replay(0xAB00000000000003ULL, "SQ610RFNH", "Salus", 0, 0xFC00, 9, 200, sync, sizeof(sync));
    expect("a retry is decoded again without publishing", g_decoded == 1 && !g_published);
    zhac_adapter_try_decode(0xAB00000000000003ULL, "SQ610RFNH", "Salus", 0, 0xFC00, 9, 200, sync, sizeof(sync));
    expect("a first frame is decoded and published", g_decoded == 2 && g_published);
}

// C10: a definition's poll rows (config steps flagged kStepFlagPoll), how a due one goes out.
struct PollRead { std::uint64_t ieee; std::uint16_t nwk; std::uint8_t ep; std::uint16_t cluster; std::uint8_t count;
                  std::uint16_t manu; };
static std::vector<PollRead> g_poll_reads;
static bool poll_radio(uint64_t ieee, uint16_t nwk, uint8_t ep, uint16_t cluster, const uint8_t*, uint8_t count,
                       uint16_t manu) {
    g_poll_reads.push_back({ieee, nwk, ep, cluster, count, manu});
    return true;
}
static int           g_cb_runs = 0;
static std::uint8_t  g_cb_ep   = 0;
static std::uint16_t g_cb_idx  = 0;
static bool          g_cb_sleep = true;
static bool zones_poll(std::uint16_t, std::uint8_t ep, zhc::RuntimeContext& ctx) {
    g_cb_runs++;
    g_cb_sleep = ctx.configure_sleep != nullptr;
    g_cb_ep  = ep;
    g_cb_idx = ctx.device_index;
    return true;
}
static const zhc::ConfigCallbackFn kPollCbs[] = {zones_poll};
static const std::uint8_t kOnOffAttr[] = {0x00, 0x00}, kRoomAttrs[] = {0x5F, 0x01, 0x60, 0x01}, kTempAttr[] = {0x00, 0x00};
static const zhc::ConfigStep kPollSteps[] = {
    {zhc::ConfigStepOp::Read, 1, 0x0006, 0, 0, kOnOffAttr, 2, 0, 0},                                    // configure only
    {zhc::ConfigStepOp::Read, 1, 0xFCC0, 0, zhac_meter::kStepFlagPoll, kRoomAttrs, 4, 60, 0x115F},      // every 60 s
    {zhc::ConfigStepOp::Callback, 2, 0, 0, zhac_meter::kStepFlagPoll, nullptr, 0, 300, 0},              // every 5 min
    {zhc::ConfigStepOp::Read, 0, 0x0402, 0, zhac_meter::kStepFlagPoll, kTempAttr, 2, 0, 0},             // default
    {zhc::ConfigStepOp::Cmd, 1, 0x0006, 1, zhac_meter::kStepFlagPoll, nullptr, 0, 60, 0},               // not a read
};
static void def_polls() {
    zhc::PreparedDefinition def{};
    def.config_steps           = kPollSteps;
    def.config_steps_count     = sizeof(kPollSteps) / sizeof(kPollSteps[0]);
    def.config_callbacks       = kPollCbs;
    def.config_callbacks_count = 1;
    zhac_meter::PollRow rows[zhac_meter::kPollRows] = {};
    const std::size_t n = poll_rows_of(def, rows);
    expect("poll rows: the flagged Read and Callback steps, each with its interval",
           n == 3 && rows[0].step == 1 && rows[0].every_s == 60 && rows[1].step == 2 && rows[1].every_s == 300 &&
               rows[2].step == 3 && rows[2].every_s == 0);
    static const zhc::ConfigStep kFive[] = {
        {zhc::ConfigStepOp::Read, 1, 0x0006, 0, zhac_meter::kStepFlagPoll, kOnOffAttr, 2, 60, 0},
        {zhc::ConfigStepOp::Read, 1, 0x0006, 0, zhac_meter::kStepFlagPoll, kOnOffAttr, 2, 60, 0},
        {zhc::ConfigStepOp::Read, 1, 0x0006, 0, zhac_meter::kStepFlagPoll, kOnOffAttr, 2, 60, 0},
        {zhc::ConfigStepOp::Read, 1, 0x0006, 0, zhac_meter::kStepFlagPoll, kOnOffAttr, 2, 60, 0},
        {zhc::ConfigStepOp::Read, 1, 0x0006, 0, zhac_meter::kStepFlagPoll, kOnOffAttr, 2, 60, 0},
    };
    zhc::PreparedDefinition five{};
    five.config_steps       = kFive;
    five.config_steps_count = 5;
    expect("  the first kPollRows of more (the rest logged)", poll_rows_of(five, rows) == zhac_meter::kPollRows);
    zhc::PreparedDefinition plain{};
    expect("  none for a definition without them", poll_rows_of(plain, rows) == 0);

    g_cfg_read = poll_radio;
    g_node_endpoints = develco_endpoints;
    g_poll_reads.clear();
    expect("a due Read row goes out through the read hook, with its endpoint and manufacturer code",
           run_poll_row(def, 1, kPlug, 0x1234) && g_poll_reads.size() == 1 && g_poll_reads[0].ieee == kPlug &&
               g_poll_reads[0].nwk == 0x1234 && g_poll_reads[0].ep == 1 && g_poll_reads[0].cluster == 0xFCC0 &&
               g_poll_reads[0].count == 2 && g_poll_reads[0].manu == 0x115F);
    expect("  endpoint 0: the first endpoint the node lists the cluster on",
           run_poll_row(def, 3, kPlug, 0x1234) && g_poll_reads.size() == 2 && g_poll_reads[1].ep == 35);
    g_announce_idx = 3;
    expect("a due Callback row runs the definition's callback with the configure context, on its endpoint",
           run_poll_row(def, 2, kPlug, 0x4321) && g_cb_runs == 1 && g_cb_ep == 2 && g_cb_idx == 3 &&
               g_latched_nwk == 0x4321);
    expect("  with no configure_sleep: a poll never stalls the wake task (review M2)", !g_cb_sleep);
    expect("  a row that is neither (or out of range) does nothing",
           !run_poll_row(def, 4, kPlug, 0x1234) && !run_poll_row(def, 9, kPlug, 0x1234) && g_poll_reads.size() == 2);
    g_node_endpoints = nullptr;
    g_cfg_read = nullptr;
}

// C10: a write the converter took without a frame keeps the value in the device's state only (z2m's state-only
// settings): nothing goes on air, nothing is held for a sleeper, nothing read back; a write with a frame goes out.
static int g_af_calls = 0;
static std::uint16_t g_af_profile = 0xFFFF;
static std::uint8_t g_af_src = 0xFF;
static uint8_t af_count(uint16_t, uint8_t, uint16_t, const uint8_t*, size_t, uint16_t profile, uint8_t src_ep) {
    g_af_calls++;
    g_af_profile = profile;
    g_af_src = src_ep;
    return 7;
}
static void state_only_write() {
    g_af_send = af_count;
    zhc::TzDispatchResult r{};
    r.ok = true;
    r.cluster_id = 0x0006;
    r.read_back.count = 1;
    std::uint8_t frame[64] = {};
    zhc::Value v{};
    v.type = zhc::ValueType::StringRef;
    v.str  = "contact";
    g_holds.clear();
    g_readbacks = 0;
    expect("a write with no frame: done, nothing sent, held or read back",
           send_encoded(kPlug, "sensor_mode", v, 0x1234, 1, r, frame, 0, 0, 1, false) && g_af_calls == 0 && g_holds.empty() &&
               g_readbacks == 0);
    r.frame_size = 3;
    frame[0] = 0x01;
    frame[2] = 0x01;
    expect("a write with a frame goes out, is held for a sleeper and read back",
           send_encoded(kPlug, "state", v, 0x1234, 1, r, frame, 0, 0, 1, false) && g_af_calls == 1 && g_holds.size() == 1 &&
               g_holds[0].len == 3 && g_readbacks == 1);
    // W6-T2: an extra frame (a Hue identify stop, a Tuya RGB-mode switch) goes out, best effort, nothing read back
    // after it; W6-H4: held for a sleeper as frame 1 of the same write, so a resend sends the whole write.
    expect("an extra frame goes out, is held as part 1 of its write, not read back",
           send_encoded(kPlug, "state", v, 0x1234, 1, r, frame, 1, 0, 1, false) && g_af_calls == 2 &&
               g_holds.size() == 2 && g_holds[1].part == 1 && g_holds[1].msg == 1 && g_readbacks == 1);
    // W6-B2 H3: the converter's APS profile (Shelly Gen4 RPC: 0xC001 on endpoint 239) goes with every frame of the
    // key; 0 = the radio's default (Home Automation).
    expect("  the default profile is 0 (Home Automation)", g_af_profile == 0 && g_holds[0].profile == 0);

    // W6-H4: the converter's source endpoint (EER53000: 11) goes to the radio and with the held copy.
    r.src_endpoint = 11;
    expect("the source endpoint goes with the frame and its held copy",
           send_encoded(kPlug, "keypad_lockout", v, 0x1234, 11, r, frame, 0, 0, 2, false) && g_af_src == 11 &&
               g_holds.back().src_ep == 11);
    r.src_endpoint = 0;
    // A setting held for the device's next report: kept with its queue key, nothing on air, nothing read back.
    zhc::TzDispatchResult q{};
    q.ok = true;
    q.cluster_id = 0x0201;
    q.queue_key = "setpoint";
    q.read_back.count = 1;
    const int calls = g_af_calls;
    const std::size_t holds = g_holds.size();
    const int reads = g_readbacks;
    g_held_puts.clear();
    expect("a queued setting is kept for the report: nothing sent, held or read back",
           send_encoded(kPlug, "zone_mode", v, 0x1234, 11, q, frame, 0, 0, 3, false) && g_af_calls == calls &&
               g_holds.size() == holds && g_readbacks == reads && g_held_puts.size() == 1 &&
               g_held_puts[0].qkey == "setpoint" && g_held_puts[0].key == "zone_mode" && g_held_puts[0].ep == 11);
    // On the report the setting goes once: sent, not held for a resend.
    expect("a held setting sent on its report is not held again",
           send_encoded(kPlug, "zone_mode", v, 0x1234, 11, r, frame, 0, 0, 4, true) && g_af_calls == calls + 1 &&
               g_holds.size() == holds && g_held_puts.size() == 1);
    // After a pause (Immax 07703L): the wake task's, nothing on air now.
    g_laters.clear();
    g_now = 5000;
    r.gap_ms = 500;
    expect("a frame after its pause waits for the wake task, with its time, part and source",
           send_encoded(kPlug, "system_mode", v, 0x1234, 1, r, frame, 1, 500, 5, false) && g_af_calls == calls + 1 &&
               g_laters.size() == 1 && g_laters[0].due_ms == 5500 && g_laters[0].part == 1 &&
               g_laters[0].gap_ms == 500 && g_laters[0].msg == 5 && g_laters[0].hold && g_laters[0].len == 3);
    g_later_room = false;
    expect("no room to wait: sent at once",
           send_encoded(kPlug, "system_mode", v, 0x1234, 1, r, frame, 1, 500, 5, false) && g_af_calls == calls + 2);
    g_later_room = true;
    r.gap_ms = 0;
    g_af_send = nullptr;
}

// W6-B fix round 3 (C-1 / I-1, m-b): an RPC key (Shelly Gen4: txCtl, then JSON chunks, profile 0xC001) is queued
// (rpc_push) and nothing goes on the caller's task; the RPC task (rpc_run) sends each frame and waits for the device's
// Write Attributes Response, which comes through the decode path (zhac_adapter_try_decode -> write_rsp_heard -> the
// gate) from the radio task; the RPC-done hook hears ok only when every frame was answered with success.
struct RpcDone { std::uint64_t ieee; std::string key; std::uint8_t kind; std::string text; bool ok; };
static std::vector<RpcDone> g_done;
static void rpc_done(uint64_t ieee, const zhac_set_item_t* it, bool ok) {
    g_done.push_back({ieee, it->key, it->kind, it->s ? it->s : "", ok});
}
enum class Device { Answers, RefusesSecond, Silent };
static Device g_device = Device::Answers;
static std::vector<std::vector<std::uint8_t>> g_rpc_frames;   // what went on air, in order
static std::vector<std::thread> g_radio_task;                  // the device's answers, as the radio task hands them over
static uint8_t rpc_radio(uint16_t, uint8_t ep, uint16_t cluster, const uint8_t* f, size_t n, uint16_t profile, uint8_t) {
    static std::uint8_t tsn = 0x60;
    const std::uint8_t t = ++tsn;
    g_rpc_frames.emplace_back(f, f + n);
    if (profile != 0xC001 || ep != 239) return 0;
    const bool refuse = g_device == Device::RefusesSecond && g_rpc_frames.size() == 2;
    if (g_device != Device::Silent) {
        g_radio_task.emplace_back([t, cluster, refuse] {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            // Shelly's manufacturer-specific Write Attributes Response: success, or one failed record.
            const std::uint8_t ok[] = {0x1C, 0x26, 0x12, t, 0x04, 0x00};
            const std::uint8_t no[] = {0x1C, 0x26, 0x12, t, 0x04, 0x86, 0x00, 0x00};
            zhac_adapter_try_decode(kPlug, nullptr, nullptr, 0, cluster, 239, 200, refuse ? no : ok,
                                    refuse ? sizeof(no) : sizeof(ok));
        });
    }
    return t;
}
static void join_radio() {
    for (auto& t : g_radio_task) t.join();
    g_radio_task.clear();
}
static zhac_set_item_t text_item(const char* key, const char* s) {
    zhac_set_item_t it{};
    it.key = key;
    it.kind = ZHAC_VAL_STR;
    it.s = s;
    return it;
}
static void rpc_task_rows() {
    zhac_rpc::Frames f{};
    f.cluster = 0xFC01;
    f.profile = 0xC001;
    f.ep = 239;
    f.n = 2;
    f.len[0] = 12;   // txCtl
    f.len[1] = 49;   // one 40-character chunk
    f.bytes[0][0] = 0x14; f.bytes[0][5] = 0xA0;
    f.bytes[1][0] = 0x14; f.bytes[1][5] = 0xA1;
    g_af_send = rpc_radio;
    g_rpc_done = rpc_done;
    g_rpc_frames.clear();
    g_done.clear();

    const char* const keys[] = {"switch_type_sw1", "switch_type_sw2", "power_on_behavior_l1", "power_on_behavior_l2"};
    bool queued = true;
    for (const char* k : keys) queued = rpc_push(kPlug, 0x1234, text_item(k, "momentary"), f) == zhac_tz::Status::Queued && queued;
    expect("RPC keys queued; nothing goes on the caller's task", queued && g_rpc_frames.empty());
    expect("  a fifth while four wait: busy, nothing queued",
           rpc_push(kPlug, 0x1234, text_item("switch_type_sw3", "toggle"), f) == zhac_tz::Status::Busy);

    // The RPC task's turn (this thread): the jobs in order, each frame answered through the decode path.
    zhac_rpc::Job j{};
    const int rsps0 = g_wake_rsps;
    g_rpc.pop(j);
    rpc_run(j);
    join_radio();
    expect("the first RPC: both frames, in order, with the profile, each answered through zhac_adapter_try_decode",
           g_rpc_frames.size() == 2 && g_rpc_frames[0][5] == 0xA0 && g_rpc_frames[0].size() == 12 &&
               g_rpc_frames[1][5] == 0xA1 && g_rpc_frames[1].size() == 49);
    expect("  done ok, with the caller's key and value (the mirror may follow)",
           g_done.size() == 1 && g_done[0].ok && g_done[0].key == "switch_type_sw1" && g_done[0].kind == ZHAC_VAL_STR &&
               g_done[0].text == "momentary" && g_done[0].ieee == kPlug);
    expect("  the answers reached the wake queue's side too", g_wake_rsps == rsps0 + 2);
    expect("  no settle pause after an RPC the device took", g_settles == 0);
    g_rpc.pop(j);
    expect("  the next job is the next key", std::string(j.key) == "switch_type_sw2");

    g_rpc_frames.clear();
    g_device = Device::RefusesSecond;
    rpc_run(j);
    join_radio();
    expect("a frame the device refuses: done, not ok; nothing after it",
           g_done.size() == 2 && !g_done[1].ok && g_rpc_frames.size() == 2);
    expect("  logged as a setting the device did not take", g_log.find("did not take the setting") != std::string::npos);
    expect("  then a settle pause before the next RPC (a late chunk lands before it, m-f)", g_settles == 1);

    g_rpc_frames.clear();
    g_device = Device::Silent;
    g_rpc.pop(j);
    rpc_run(j);
    expect("a device that never answers: done, not ok, after the first frame's wait",
           g_done.size() == 3 && !g_done[2].ok && g_rpc_frames.size() == 1 && g_done[2].key == "power_on_behavior_l1" &&
               g_settles == 2);
    g_device = Device::Answers;

    // m-b: only a global Write Attributes Response answers (a read response with the same TSN does not).
    zhac_rpc::gate().arm(kPlug, 0xFC01);
    const std::uint8_t read_rsp[] = {0x18, 0x77, 0x01, 0x00, 0x00, 0x00, 0x20, 0x01};
    zhac_adapter_try_decode(kPlug, nullptr, nullptr, 0, 0xFC01, 239, 200, read_rsp, sizeof(read_rsp));
    expect("a read response is no answer to an RPC frame", !zhac_rpc::gate().wait(0x77, 10));
    zhac_rpc::gate().arm(kPlug, 0xFC01);
    const std::uint8_t write_rsp[] = {0x18, 0x78, 0x04, 0x00};
    zhac_adapter_try_decode(kPlug, nullptr, nullptr, 0, 0xFC01, 239, 200, write_rsp, sizeof(write_rsp));
    expect("  a Write Attributes Response through zhac_adapter_try_decode is", zhac_rpc::gate().wait(0x78, 10));

    const char long_text[] = "a value much longer than any RPC word";
    expect("a text longer than a job keeps: failed, nothing queued",
           rpc_push(kPlug, 0x1234, text_item("switch_type_sw1", long_text), f) == zhac_tz::Status::Failed);
    g_rpc_task = nullptr;
    expect("no RPC task: failed", rpc_push(kPlug, 0x1234, text_item("switch_type_sw1", "toggle"), f) ==
                                      zhac_tz::Status::Failed);
    g_rpc_task = &g_rpc_task_storage;
    g_rpc.pop(j);   // the fourth job, left over
    g_af_send = nullptr;
    g_rpc_done = nullptr;
}

// W6-T7b5 review C1: a set on a secret key (a lock PIN, an admin code) logs "<hidden>" on the send line, never the
// digits; any other key shows its value.
static void secret_values_hidden() {
    g_af_send = af_count;
    zhc::TzDispatchResult r{};
    r.ok = true;
    r.cluster_id = 0x0101;
    r.frame_size = 3;
    std::uint8_t frame[64] = {0x01, 0x00, 0x01};
    zhc::Value v{};
    v.type = zhc::ValueType::StringRef;
    bool all = true;
    for (const char* key : {"pin_code", "action_code", "unlock_door", "unlock_door_with_timeout", "ephemeral_pin_code",
                            "admin_code", "last_added_user_code"}) {
        v.str = std::strcmp(key, "unlock_door_with_timeout") == 0 ? R"({"timeout":10,"pin_code":"482915"})"
              : std::strcmp(key, "ephemeral_pin_code") == 0       ? R"({"userid":1,"valid_times":3,"pincode":"482915"})"
                                                                  : "482915";
        g_log.clear();
        send_encoded(kPlug, key, v, 0x1234, 1, r, frame, 0, 0, 1, false);
        const bool ok = g_log.find("<hidden>") != std::string::npos && g_log.find("482915") == std::string::npos;
        if (!ok) std::printf("  %s: %s", key, g_log.c_str());
        all = all && ok;
    }
    expect("a secret key's value is <hidden> on the send log line, never the PIN", all);
    v.str = "482915";
    g_log.clear();
    send_encoded(kPlug, "power_on_behavior", v, 0x1234, 1, r, frame, 0, 0, 1, false);
    expect("another key's value is shown", g_log.find("482915") != std::string::npos);
    g_af_send = nullptr;
}

// Fix round 2 (review M3): the decode line of a frame that carries a secret (a Daewoo lock's admin_code, a keypad's
// action_code on endpoint l1) shows <hidden>, never the code; its other keys show their values.
static void secret_decode_hidden() {
    zhc::PreparedDefinition def{};
    def.vendor = "Daewoo";
    def.model  = "WKE502Z";
    zhc::DispatchResult res{};
    res.any_matched = true;
    zhc::Value code{};
    code.type = zhc::ValueType::StringRef;
    code.str  = "482915";
    zhc::Value bat{};
    bat.type = zhc::ValueType::Uint;
    bat.u    = 87;
    res.merged.put("admin_code", code);
    res.merged.put("action_code_l1", code);
    res.merged.put("battery", bat);
    const std::uint8_t zcl[3] = {0x09, 0x01, 0x02};
    g_log.clear();
    log_payload(kPlug, def, res, 0xEF00, nullptr, zcl, sizeof(zcl));
    expect("decode line: a secret key is <hidden>, never the code",
           g_log.find("admin_code=<hidden>") != std::string::npos &&
               g_log.find("action_code_l1=<hidden>") != std::string::npos && g_log.find("482915") == std::string::npos &&
               g_log.find("battery=87") != std::string::npos);
}

// C10 (W5-T2c review, Critical): every context the hub builds -- decode, replay, write, configure, announce, poll --
// comes from hub_ctx, which carries the wall clock (SWV-ZF2 rain_delay and plans are refused without it) and the
// kept state. The ctx_paths ctest checks that each RuntimeContext in zhc_adapter.cpp is filled by it.
static void hub_ctx_carries_the_clock() {
    zhc::RuntimeContext ctx{};
    g_state_text = [](uint64_t, const char*, char*, size_t) { return false; };
    hub_ctx(ctx, 5, 0x2222);
    expect("hub_ctx: wall clock, kept state, store, timers, slot and address",
           ctx.wall_clock == &wall_clock_bridge && ctx.state_text != nullptr && ctx.store != nullptr &&
               ctx.store_get != nullptr && ctx.timers == &g_timer_scheduler && ctx.now_ms != nullptr &&
               ctx.device_index == 5 && ctx.device_nwk == 0x2222);
    expect("hub_ctx: the library's warnings (keys a frame lost) reach the hub's log", ctx.log == &lib_log);
    g_state_text = nullptr;
}

// Task 40 review I1: the labels of the device list, the REST list and the Home Assistant card are those of the definition that decodes: the registry
// lookup with the device's kept Basic applicationVersion (what resolve_definition passes), not the version-less one. Without it a TLSR82xx 2 button
// remote (fingerprint: application version 0; likewise ZXB3-125, HOBEIAN ZG-101Z/D) read "Eglo 99106" next to its own exposes.
static void labels_use_the_application_version() {
    constexpr std::uint64_t kRemote = 0xAB00000000000007ULL, kUnread = 0xAB00000000000004ULL, kV1 = 0xAB00000000000000ULL;   // bridge_addr_for(7), (4), (0)
    g_lbl_remote.vendor = "Telink";
    g_lbl_remote.model  = "TLSR82xx_2btn_remote";
    g_lbl_eglo.vendor   = "Eglo";
    g_lbl_eglo.model    = "99106";
    const std::uint16_t saved_idx = g_announce_idx;
    char vendor[32], model[32];
    auto labels = [&](std::uint64_t ieee, std::uint16_t idx, const char* mid = "TLSR82xx", const char* manu = "TELINK") {
        g_announce_idx = idx;
        std::memset(vendor, 0, sizeof vendor);
        std::memset(model, 0, sizeof model);
        return zhac_adapter_resolve_labels(mid, manu, vendor, sizeof vendor, model, sizeof model, ieee);
    };
    attr_save_bridge(7, 0, 0x0000, 0x0001, 0);   // the interview kept applicationVersion 0 for one device ...
    attr_save_bridge(0, 0, 0x0000, 0x0001, 1);   // ... and 1 for another
    expect("labels: a TLSR82xx / TELINK device with applicationVersion 0 is Telink / TLSR82xx_2btn_remote",
           labels(kRemote, 7) && std::strcmp(vendor, "Telink") == 0 && std::strcmp(model, "TLSR82xx_2btn_remote") == 0);
    expect("  version 1 is not the remote: Eglo / 99106, the definition the dispatch uses for it",
           labels(kV1, 0) && std::strcmp(vendor, "Eglo") == 0 && std::strcmp(model, "99106") == 0);
    expect("  a device whose version was never kept is looked up without one, as before",
           labels(kUnread, 4) && std::strcmp(vendor, "Eglo") == 0 && std::strcmp(model, "99106") == 0);
    g_announce_idx = 7;
    vendor[0] = model[0] = 0;
    expect("  the call without a device (ieee 0: the six-argument callers) is looked up without a version, as before",
           zhac_adapter_resolve_labels("TLSR82xx", "TELINK", vendor, sizeof vendor, model, sizeof model) && std::strcmp(vendor, "Eglo") == 0 &&
               std::strcmp(model, "99106") == 0);
    std::memset(vendor, 'x', sizeof vendor);
    std::memset(model, 'y', sizeof model);
    expect("  no definition for the model: false, the buffers untouched",
           !zhac_adapter_resolve_labels("TS9999", "x", vendor, sizeof vendor, model, sizeof model, kRemote) && vendor[0] == 'x' && model[0] == 'y');
    g_announce_idx = saved_idx;
}

// R4: the support level asks for a registry definition the way the device page does for its exposes: with the device's
// kept Basic applicationVersion (D3). Model R4VER / TELINK resolves only at version 0.
static void support_uses_kept_app_version() {
    constexpr std::uint64_t kWithVersion = 0xAB00000000000007ULL, kNoVersion = 0xAB00000000000004ULL;   // bridge_addr_for(7), (4)
    const std::uint16_t saved_idx = g_announce_idx;
    attr_save_bridge(7, 0, 0x0000, 0x0001, 0);   // the interview kept applicationVersion 0 for slot 7, nothing for slot 4
    auto support = [&](std::uint64_t ieee, std::uint16_t idx, const char* model = "R4VER") {
        ZapDevice d{};
        d.ieee_addr = ieee;
        std::snprintf(d.model_id, sizeof d.model_id, "%s", model);
        std::snprintf(d.manufacturer_name, sizeof d.manufacturer_name, "TELINK");
        g_announce_idx = idx;
        g_classify_calls = 0;
        g_classify_registry_def = !g_classify_registry_def;   // so a call that never reaches classify shows
        zhac_support_gap_t gaps[ZHAC_SUPPORT_GAPS_MAX];
        std::size_t n = 99;
        const zhac_support_t level = zhac_adapter_support(&d, gaps, &n);
        return std::make_pair(level, n);
    };
    const auto kept = support(kWithVersion, 7);
    expect("support: a device whose kept applicationVersion is 0 finds the version-0 definition", g_classify_calls == 1 &&
           g_classify_registry_def && kept.first == ZHAC_SUPPORT_DEFINITION && kept.second == 0);
    support(kNoVersion, 4);
    expect("  a device with no kept version is looked up without one: no definition", g_classify_calls == 1 && !g_classify_registry_def);
    support(kWithVersion, 7, "");
    expect("  an empty model id reaches the classifier with no definition", g_classify_calls == 1 && !g_classify_registry_def);
    zhac_support_gap_t gaps[ZHAC_SUPPORT_GAPS_MAX];
    std::size_t n = 99;
    g_classify_calls = 0;
    expect("  a null device is unknown, no gap, and never reaches the classifier",
           zhac_adapter_support(nullptr, gaps, &n) == ZHAC_SUPPORT_UNKNOWN && n == 0 && g_classify_calls == 0);
    g_announce_idx = saved_idx;
}

int main() {
    g_seen_cb = seen;
    reply_path();
    def_polls();
    state_only_write();
    secret_values_hidden();
    rpc_task_rows();
    secret_decode_hidden();
    hub_ctx_carries_the_clock();
    kept_meter_pairs();
    meter_pairs_read_again();
    report_change_clamped();
    g_now = 0;

    // Review P3 #1: the bridge hands a report's keys to the shadow in one call at the report's end.
    g_shadow_update = shadow_bridge;
    zhc::DispatchResult r{};
    zhc::Value v{};
    v.type = zhc::ValueType::Uint;
    v.u = 230;
    r.merged.put("voltage", v);
    v.u = 115;
    r.merged.put("power", v);
    fire_shadow_updates(kPlug, r);
    expect("a report's keys go to the shadow bridge one per call, then the report's end",
           g_shadow_calls.size() == 3 && g_shadow_calls[0].key == "voltage" && g_shadow_calls[1].key == "power" &&
               g_shadow_calls[2].kind == ZHAC_SHADOW_KIND_REPORT_END && g_shadow_calls[2].ieee == kPlug);

    std::uint32_t at = pinged_with(nobody_answers);
    expect("a quiet mains device is pinged", g_sent == 1);
    expect("  and goes offline when nothing answers", offline_after_wait(at) == 1);

    // Review P3 #3: a device the hub has no definition for (or a fallback one after a reboot) still answers.
    at = pinged_with(nobody_answers);
    g_now += 1000;
    frame_from(kPlug);
    expect("a frame the definitions cannot decode is still an answer", offline_after_wait(at) == 0);

    at = pinged_with(nobody_answers);
    offline_after_wait(at);
    g_seen = 0;
    g_now = at + zhac_meter::kActiveOfflineMs + 1000;
    frame_from(kPlug);
    expect("  and brings an offline device back", g_seen == kPlug && !g_meter.offline(kPlug));

    // Review P3 #4: the ping is booked before it goes out, and a ping the radio did not send is the hub's miss.
    at = pinged_with(answers_at_once);
    expect("an answer handled before the ping is booked still counts", offline_after_wait(at) == 0);
    at = pinged_with(not_sent);
    expect("a ping the radio did not send does not count against the device", g_sent == 1 && offline_after_wait(at) == 0);

    // Research B1: a frame nobody took, not even after the hub looked the address up again, and no answer to the lookup.
    g_meter.forget(kPlug);
    g_meter.add(kPlug, 0x1234, 0, 0, 60u * 1000u, true, 1, kPingIntervalMs);
    g_now = 5000;
    zhac_adapter_unreachable(kPlug);
    std::uint64_t gone[4];
    expect("a device nothing reaches, not even its address lookup, counts as an unanswered ping",
           g_meter.take_offline(g_now, gone, 4) == 0);
    g_now = zhac_meter::kActiveOfflineMs;
    expect("  and is offline once it has been silent for the hour",
           g_meter.take_offline(g_now, gone, 4) == 1 && gone[0] == kPlug);

    // Owner 2026-11-27: a battery device, never pinged, is offline after 48 h of silence; its next frame is reported.
    g_meter.forget(kPlug);
    g_meter.add(kPlug, 0x1234, 0, 0, 60u * 1000u, false, 1, kPingIntervalMs);
    g_now = zhac_meter::kPassiveOfflineMs;
    expect("a battery device silent for 48 h is offline", g_meter.take_offline(g_now, gone, 4) == 1 && gone[0] == kPlug);
    g_seen = 0;
    g_now += 1000;
    frame_from(kPlug);
    expect("  and its next frame brings it back", g_seen == kPlug && !g_meter.offline(kPlug));

    // Review 2026-11-27: a Device Announce (a light switched back on at the wall), which never reaches the decoder.
    at = pinged_with(nobody_answers);
    offline_after_wait(at);
    g_seen = 0;
    zhac_adapter_heard(kPlug);
    expect("a Device Announce brings an offline device back", g_seen == kPlug && !g_meter.offline(kPlug));

    // Round 2026-12-07 C5: no supplement for Aqara/Xiaomi or Livolo (TI0001-switch-2gang's genOnOff is the protocol's,
    // not a state), so neither a bare `state` row, nor a genOnOff bind at configure, nor a write routed to one.
    expect("no supplement for an Aqara definition", no_supplement(&kAqara));
    expect("no supplement for a Livolo definition", no_supplement(&kLivolo2Gang));
    expect("  but one for the others", !no_supplement(&kOther));

    // Task 34: the definition's power source when the device reported none (z2m configureSetPowerSourceWhenUnknown), next to the
    // always-wins override (m.forcePowerSource): two bytes, looked up by model id and manufacturer.
    g_ps_plug.power_source_when_unknown = 0x01;
    g_ps_forced.power_source_override   = 0x01;
    expect("power source when unknown: TS011F / _TZ3000_okaz9tjs is mains",
           zhac_adapter_power_source_when_unknown("TS011F", "_TZ3000_okaz9tjs") == 0x01);
    expect("  and has no always-wins override", zhac_adapter_power_source_override("TS011F", "_TZ3000_okaz9tjs") == 0);
    expect("  a forced definition has no when-unknown value of its own", zhac_adapter_power_source_when_unknown("TS0012", nullptr) == 0 &&
           zhac_adapter_power_source_override("TS0012", nullptr) == 0x01);
    expect("  an unknown model gives 0", zhac_adapter_power_source_when_unknown("TS9999", "_TZ3000_okaz9tjs") == 0);
    expect("  no model gives 0", zhac_adapter_power_source_when_unknown(nullptr, nullptr) == 0 && zhac_adapter_power_source_when_unknown("", "x") == 0);
    g_ps_plug.power_source_when_unknown = 0x03;
    expect("  battery is 0x03", zhac_adapter_power_source_when_unknown("TS011F", "_TZ3000_okaz9tjs") == 0x03);

    // Task 20 carry: the frame a Tuya panel sends itself (manuSpecificTuya cmd 0x00, direction client to server) reaches the
    // converter only through a definition that accepts it. decode_for_def hands the library the definition's flag.
    {
        const std::uint8_t request[] = {0x01, 0x07, 0x00, 0x00, 0x01, 1, 0x01, 0, 1, 1};   // FC, TSN, cmd 0, seq, DP1 bool true
        const std::uint8_t downlink[] = {0x09, 0x07, 0x00, 0x00, 0x01, 1, 0x01, 0, 1, 1};  // the direction bit set: never a request
        zhc::InboundApsFrame raw{};
        raw.cluster_id = 0xEF00; raw.src_endpoint = 1; raw.dst_endpoint = 1;
        zhc::PreparedDefinition accepts{}, plain{};
        accepts.tuya_accepts_data_request = true;
        zhc::DecodedMessage m{};
        raw.data = std::span<const std::uint8_t>(request, sizeof request);
        expect("a definition that accepts a device-sent dataRequest reads cmd 0x00 as a Tuya DP frame",
               decode_for_def(accepts, raw, m) && m.family == zhc::FrameFamily::TuyaDp && m.command_id == 0x00);
        expect("  any other definition leaves it a plain ZCL command", decode_for_def(plain, raw, m) && m.family == zhc::FrameFamily::Zcl);
        raw.data = std::span<const std::uint8_t>(downlink, sizeof downlink);
        expect("  the direction bit set is never a request, flag or not", decode_for_def(accepts, raw, m) && m.family == zhc::FrameFamily::Zcl);
    }

    // Review 2026-12-08 I-2: the dataQuery at configure, where a definition binds manuSpecificTuya (as before) or
    // z2m queries at configure (tuyaBase queryOnConfigure, on endpoint 1; z2m binds no 0xEF00).
    static const zhc::BindingSpec kTuyaBind[] = {{1, 0x0006}, {2, 0xEF00}};
    zhc::PreparedDefinition bound{}, flagged{};
    bound.bindings       = kTuyaBind;
    bound.bindings_count = 2;
    flagged.tuya_query_on_configure = true;
    expect("dataQuery at configure: on the endpoint a definition binds 0xEF00 on", tuya_query_endpoint(bound) == 2);
    expect("  on endpoint 1 for a definition z2m queries at configure", tuya_query_endpoint(flagged) == 1);
    expect("  none for the others", tuya_query_endpoint(kOther) == 0);

    // Round 2026-12-07 C5 fix 1: a bind / report row with endpoint 0 goes to every endpoint the node lists the
    // cluster on as an input cluster (z2m getEndpointsWithCluster(device, cluster, "input")).
    std::vector<int> sent;
    auto send = [&](std::uint8_t ep) { sent.push_back(ep); return true; };
    g_node_endpoints = develco_endpoints;
    expect("a row with its own endpoint goes there", on_row_endpoints(kPlug, 3, 0x0402, send) && sent == std::vector<int>{3});
    sent.clear();
    expect("a row with endpoint 0 goes to every endpoint the node lists the cluster on",
           on_row_endpoints(kPlug, 0, 0x0402, send) && sent == std::vector<int>{35, 38});
    sent.clear();
    expect("  and fails when the node's known descriptors list it on none (as z2m)",
           !on_row_endpoints(kPlug, 0, 0x0400, send) && sent.empty());
    // Fix round 2: every endpoint is tried even after one fails (an optional row must reach the others); the row
    // still fails, so a mandatory one still stops configure.
    expect("  one that fails: the others are still tried, and the row fails",
           !on_row_endpoints(kPlug, 0, 0x0402, [&](std::uint8_t ep) { sent.push_back(ep); return ep != 35; }) &&
               sent == std::vector<int>{35, 38});
    sent.clear();
    // The interview never got the node's simple descriptors (a sleepy device's failed Simple_Desc): the row fails
    // and logs that the device needs a re-interview.
    expect("descriptors never read: the row fails", !on_row_endpoints(kAsleep, 0, 0x0402, send) && sent.empty());
    // Fix round 2: genBasic (0x0000) cannot be told from an empty cluster slot, so it would match every endpoint.
    g_lookups = 0;
    expect("an endpoint-0 row for cluster 0x0000 is refused before the lookup",
           !on_row_endpoints(kPlug, 0, 0x0000, send) && sent.empty() && g_lookups == 0);
    g_node_endpoints = nullptr;
    expect("  or when nothing can read the node's endpoints", !on_row_endpoints(kPlug, 0, 0x0402, send) && sent.empty());

    // Review 2026-12-08 M-1: a datapoint-map definition without an expose table keeps the rows its map yields when a
    // supplement fills in an unrelated cluster (genOnOff here); the supplement's rows follow.
    static const zhc::Expose kSuppRows[] = {{"state", zhc::ExposeType::Binary, zhc::Access::StateSet, nullptr, nullptr,
                                             nullptr, 0},
                                            {"temperature", zhc::ExposeType::Numeric, zhc::Access::State, "°C", nullptr,
                                             nullptr, 0}};
    zhc::PreparedDefinition dp_def{}, supp{};
    supp.exposes       = kSuppRows;
    supp.exposes_count = 2;
    g_def  = &dp_def;
    g_supp = &supp;
    char json[512];
    const std::string list(json, zhac_adapter_build_exposes_json(kPlug, "TS0601", "_TZE200_x", json, sizeof(json)));
    auto count = [&](const char* name) {
        std::size_t n = 0;
        for (std::size_t at = list.find(name); at != std::string::npos; at = list.find(name, at + 1)) n++;
        return n;
    };
    expect("DP rows stay next to a supplement", count("\"name\":\"state_l1\"") == 1);
    expect("  the supplement's own rows follow", count("\"name\":\"state\"") == 1);
    expect("  and a row both have is listed once", count("\"name\":\"temperature\"") == 1);
    char gangs[4][ATTR_KEY_MAX];
    const size_t ng = zhac_adapter_onoff_gangs(kPlug, "TS0601", "_TZE200_x", gangs, 4);
    expect("the gang list keeps the DP gang next to the supplement's",
           ng == 2 && std::strcmp(gangs[0], "state_l1") == 0 && std::strcmp(gangs[1], "state") == 0);

    // C8 review R5: the datapoint synthesis out of memory gives no list rather than the supplement's alone, which
    // Home Assistant would take as the device's whole (and clear every datapoint entity); the gang list says so.
    g_synth_no_memory = true;
    expect("datapoint synthesis out of memory: no exposes at all",
           zhac_adapter_build_exposes_json(kPlug, "TS0601", "_TZE200_x", json, sizeof(json)) == 0);
    expect("  and the gang list says it ran out of memory",
           zhac_adapter_onoff_gangs(kPlug, "TS0601", "_TZE200_x", gangs, 4) == ZHAC_ADAPTER_NO_MEMORY);
    g_synth_no_memory = false;

    // W6-T1 widened Expose::enum_count to 16 bits (FreePad-12K/20K: more than 255 action values). The list writes
    // every one of them; an 8-bit index would wrap at 256 and never end.
    static std::string many_names[300];
    static const char* many[300];
    for (int k = 0; k < 300; ++k) { many_names[k] = "v" + std::to_string(k); many[k] = many_names[k].c_str(); }
    static const zhc::Expose kMany[] = {{"action", zhc::ExposeType::Enum, zhc::Access::State, nullptr, nullptr, many, 300}};
    zhc::PreparedDefinition many_def{};
    many_def.exposes       = kMany;
    many_def.exposes_count = 1;
    g_def  = &many_def;
    g_supp = nullptr;
    static char big[4096];
    const std::string all(big, zhac_adapter_build_exposes_json(kPlug, "FreePad", "x", big, sizeof(big)));
    expect("an enum of 300 values: every value listed",
           all.find("\"v0\"") != std::string::npos && all.find("\"v299\"]") != std::string::npos);

    // W6-B2 H1: exposes_count is 16-bit (Danfoss Icon2: 276). 300 rows in the definition and 300 in a supplement (the
    // name check walks the definition's): every row listed once, no hang (an 8-bit index never ends past 255).
    static std::string row_names[300];
    static zhc::Expose rows[300], supp_rows[300];
    for (int k = 0; k < 300; ++k) {
        row_names[k] = "n" + std::to_string(k);
        rows[k] = {row_names[k].c_str(), zhc::ExposeType::Binary, zhc::Access::State, nullptr, nullptr, nullptr, 0};
        supp_rows[k] = rows[k];
    }
    supp_rows[299].name = "extra";
    zhc::PreparedDefinition wide{}, wide_supp{};
    wide.exposes = rows;           wide.exposes_count = 300;
    wide_supp.exposes = supp_rows; wide_supp.exposes_count = 300;
    g_def  = &wide;
    g_supp = &wide_supp;
    static char wide_json[32768];
    const std::string wl(wide_json, zhac_adapter_build_exposes_json(kPlug, "Icon2", "Danfoss", wide_json, sizeof(wide_json)));
    std::size_t rows_listed = 0;
    for (std::size_t at = wl.find("{\"name\""); at != std::string::npos; at = wl.find("{\"name\"", at + 1)) rows_listed++;
    expect("300 exposes (+ a supplement of 300): all 300 listed once, the supplement's new row too",
           rows_listed == 301 && wl.find("\"n299\"") != std::string::npos && wl.find("\"extra\"") != std::string::npos);

    // W6-B fix round 2 (review m-4): zhac_adapter_key_is_state walks a definition past 255 exposes.
    supp_rows[299].access = zhc::Access::Set;
    g_def = &wide_supp;
    expect("key_is_state: row 299 of 300 found (write-only: not a state)",
           !zhac_adapter_key_is_state(kPlug, "Icon2", "Danfoss", "extra") &&
               zhac_adapter_key_is_state(kPlug, "Icon2", "Danfoss", "n298"));

    // W6-B2 H2: fractional bounds (value_decimals) are written as z2m writes them: SR-ZG9095B floor_sensor_calibration
    // -2.5..2.5 step 0.1 (stored -25, 25, 1 with 1 decimal); SONOFF delayed_power_on_time 0.5..3599.5 step 0.5.
    static zhc::Expose frac[2] = {
        {"floor_sensor_calibration", zhc::ExposeType::Numeric, zhc::Access::StateSet, "°C", nullptr, nullptr, 0},
        {"delayed_power_on_time", zhc::ExposeType::Numeric, zhc::Access::StateSet, "s", nullptr, nullptr, 0}};
    frac[0].value_min = -25; frac[0].value_max = 25; frac[0].value_step = 1; frac[0].value_decimals = 1;
    frac[1].value_min = 5; frac[1].value_max = 35995; frac[1].value_step = 5; frac[1].value_decimals = 1;
    zhc::PreparedDefinition frac_def{};
    frac_def.exposes = frac;
    frac_def.exposes_count = 2;
    g_def  = &frac_def;
    g_supp = nullptr;
    const std::string fl(json, zhac_adapter_build_exposes_json(kPlug, "SR-ZG9095B", "Sunricher", json, sizeof(json)));
    expect("fractional bounds: -2.5..2.5 step 0.1",
           fl.find("\"value_min\":-2.5,\"value_max\":2.5,\"value_step\":0.1") != std::string::npos);
    expect("  0.5..3599.5 step 0.5",
           fl.find("\"value_min\":0.5,\"value_max\":3599.5,\"value_step\":0.5") != std::string::npos);

    // Tuya parity Task 65 follow-up: a String expose carries its description (z2m's help text for the schedule
    // text format), so the web UI can show it next to a plain text field; other types stay without it.
    static zhc::Expose txt[2] = {
        {"schedule_monday", zhc::ExposeType::String, zhc::Access::StateSet, nullptr, nullptr, nullptr, 0},
        {"temperature", zhc::ExposeType::Numeric, zhc::Access::State, "°C", nullptr, nullptr, 0}};
    txt[0].description = "Schedule for monday, example: \"06:00/20.0 11:30/21.0\"";
    txt[1].description = "Measured temperature value";
    zhc::PreparedDefinition txt_def{};
    txt_def.exposes = txt;
    txt_def.exposes_count = 2;
    g_def = &txt_def;
    const std::string tl(json, zhac_adapter_build_exposes_json(kPlug, "TS0601", "_TZE200_x", json, sizeof(json)));
    expect("String expose carries its description (quotes escaped)",
           tl.find("\"description\":\"Schedule for monday, example: \\\"06:00/20.0 11:30/21.0\\\"\"") != std::string::npos);
    expect("  a Numeric expose does not", tl.find("Measured temperature value") == std::string::npos);

    // Tuya parity Task 67: the type of a key's expose (a rule's on/off word stays text for an enum or a text key). The
    // definition's rows, then the datapoint rows (stand-in: temperature numeric, state_l1 binary), then the supplement's.
    static const zhc::Expose kTyped[] = {
        {"system_mode", zhc::ExposeType::Enum, zhc::Access::StateSet, nullptr, nullptr, nullptr, 0},
        {"child_lock", zhc::ExposeType::Binary, zhc::Access::StateSet, nullptr, nullptr, nullptr, 0},
        {"schedule_monday", zhc::ExposeType::String, zhc::Access::StateSet, nullptr, nullptr, nullptr, 0},
        {"calibration", zhc::ExposeType::Numeric, zhc::Access::StateSet, nullptr, nullptr, nullptr, 0}};
    static const zhc::Expose kSuppTyped[] = {
        {"power_on_behavior", zhc::ExposeType::Enum, zhc::Access::StateSet, nullptr, nullptr, nullptr, 0}};
    zhc::PreparedDefinition typed_def{}, bare_def{}, typed_supp{};
    typed_def.exposes       = kTyped;
    typed_def.exposes_count = 4;
    typed_supp.exposes       = kSuppTyped;
    typed_supp.exposes_count = 1;
    g_def  = &typed_def;
    g_supp = &typed_supp;
    expect("key_expose_type: the definition's rows by type",
           zhac_adapter_key_expose_type(kPlug, "TS0601", "_TZE200_x", "system_mode") == ZHAC_EXPOSE_ENUM &&
               zhac_adapter_key_expose_type(kPlug, "TS0601", "_TZE200_x", "child_lock") == ZHAC_EXPOSE_BINARY &&
               zhac_adapter_key_expose_type(kPlug, "TS0601", "_TZE200_x", "schedule_monday") == ZHAC_EXPOSE_STRING &&
               zhac_adapter_key_expose_type(kPlug, "TS0601", "_TZE200_x", "calibration") == ZHAC_EXPOSE_NUMERIC);
    expect("  the supplement's row too, a key it has none for: none",
           zhac_adapter_key_expose_type(kPlug, "TS0601", "_TZE200_x", "power_on_behavior") == ZHAC_EXPOSE_ENUM &&
               zhac_adapter_key_expose_type(kPlug, "TS0601", "_TZE200_x", "window_detection") == ZHAC_EXPOSE_NONE &&
               zhac_adapter_key_expose_type(kPlug, "TS0601", "_TZE200_x", nullptr) == ZHAC_EXPOSE_NONE);
    g_def = &bare_def;   // no expose table: the datapoint map's rows
    expect("  a datapoint-map definition: its synthesised rows, then the supplement's",
           zhac_adapter_key_expose_type(kPlug, "TS0601", "_TZE200_x", "state_l1") == ZHAC_EXPOSE_BINARY &&
               zhac_adapter_key_expose_type(kPlug, "TS0601", "_TZE200_x", "temperature") == ZHAC_EXPOSE_NUMERIC &&
               zhac_adapter_key_expose_type(kPlug, "TS0601", "_TZE200_x", "power_on_behavior") == ZHAC_EXPOSE_ENUM);
    g_synth_no_memory = true;
    expect("  the synthesis out of memory: no type for its rows (the caller keeps today's 1/0)",
           zhac_adapter_key_expose_type(kPlug, "TS0601", "_TZE200_x", "state_l1") == ZHAC_EXPOSE_NONE);
    g_synth_no_memory = false;
    g_def = nullptr;
    expect("  no definition: none", zhac_adapter_key_expose_type(kPlug, "TS0601", "_TZE200_x", "system_mode") == ZHAC_EXPOSE_NONE);

    // What Re-interview may forget (architecture review 2026-12-23, D5): a value kept from before that the device's
    // definition no longer gives it. A smoke detector's list omits what its datapoint map names (266 definitions do so),
    // other lists omit what a cluster's decoder adds, or name a two-channel sensor's value without its channel.
    auto known = [](const char* key) { return zhac_adapter_key_known(kPlug, "TS0601", "_TZE200_x", key); };
    static constexpr zhc::tuya::TuyaDpMapEntry kSmokeRows[] = {{1, "smoke", zhc::TuyaDpType::Bool, 1, nullptr, 0},
                                                               {15, "battery", zhc::TuyaDpType::Numeric, 1, nullptr, 0},
                                                               {20, nullptr, zhc::TuyaDpType::Raw, 1, nullptr, 0}};
    static constexpr zhc::tuya::TuyaDatapointMap kSmokeMap{kSmokeRows, 3};
    zhc::FzConverter dp{};
    dp.family      = zhc::FrameFamily::TuyaDp;
    dp.fn.tuya_fn  = &zhc::tuya::fz_tuya_datapoints;
    dp.user_config = &kSmokeMap;
    const zhc::FzConverter* const fz[] = {nullptr, &dp};
    static const zhc::EndpointLabel kChannels[] = {{"l1", 1}, {"l2", 2}};
    zhc::PreparedDefinition smoke_def = typed_def;
    smoke_def.from_zigbee        = fz;
    smoke_def.from_zigbee_count  = 2;
    smoke_def.endpoint_map       = kChannels;
    smoke_def.endpoint_map_count = 2;
    g_def  = &smoke_def;
    g_supp = &typed_supp;
    expect("key_known: the list's keys and the supplement's", known("system_mode") && known("power_on_behavior"));
    expect("  a key only the datapoint map names", known("smoke") && known("battery"));
    expect("  a listed or mapped key with a channel's label", known("calibration_l1") && known("smoke_l2"));
    expect("  a raw datapoint: the adapter drops it itself once the definition decodes it", known("dp_101"));
    expect("  a lamp's colour, what a sleeping sensor sends beside its list, the hub's own no-motion timer",
           known("color_xy") && known("tamper") && known("battery_low") && known("contact") && known("alarm_1") &&
               known("no_occupancy_since") && known("voltage") && known("tamper_l1"));
    expect("  what an Aqara sensor measures and a wall switch's rockers, which their lists leave out",
           known("temperature") && known("humidity") && known("pressure") && known("illuminance") && known("battery") &&
               known("state_left") && known("state_center") && known("state_right"));
    expect("  what the device's own writer reads back, though no list names it",
           known("alarm_settings_raw") && known("away_or_boost_mode") && known("detection_range_prefix"));
    expect("  not one the definition gave up", !known("state") && !known("alarm") && !known("window"));
    expect("  nor one that only looks like a listed one", !known("smok") && !known("smoke_l3") && !known("smoke_") && !known("_l1") &&
                                                              !known("system_mode_device") && !known("dp_1_l1"));
    zhc::PreparedDefinition map_def{};
    map_def.from_zigbee       = fz;
    map_def.from_zigbee_count = 2;
    g_def  = &map_def;
    g_supp = nullptr;
    expect("  a definition with a datapoint map and no list", known("smoke") && !known("state"));
    g_def = &bare_def;
    expect("  one with neither says nothing: every key stays", known("state") && known("anything"));
    g_def = nullptr;
    expect("  no definition: the same", known("state") && known("dp_7") && known(nullptr));
    g_def  = nullptr;
    g_supp = nullptr;

    labels_use_the_application_version();   // it keeps three device records of its own in the kept-pairs table
    support_uses_kept_app_version();         // last: slots 7 and 4, as labels_use_the_application_version above

    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "passed", g_fail);
    return g_fail;
}
