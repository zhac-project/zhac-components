// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "zhc_adapter.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <ctime>
#include <span>

#include "esp_attr.h"
#include "esp_heap_caps.h"   // zhac_adapter_exposes_json: PSRAM
#include "sdkconfig.h"      // CONFIG_ZHAC_METER_POLL_S
#include "esp_log.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "zap_common.h"   // ZAP_MAX_DEVICES — single source of device-count truth
#include "zcl_attribute.h" // zcl_attr_key_is_secret: values that are never logged
#include "zhac_task.h"    // zhac_task_create: PSRAM stacks where the target allows
#include "wake_queue.hpp" // send-when-awake policy for devices that sleep between polls
#include "meter_poll.hpp" // periodic meter reads for plugs that never report
#include "readback_queue.hpp" // attribute reads a converter asks for after its command
#include "def_memo.hpp"   // remembered registry lookups (model, manufacturer) -> def
#include "tuya_mcu.hpp"   // answers to a Tuya MCU's time / gateway-status requests
#include "time_attrs.hpp" // genTime attributes from the hub clock (ctx.wall_clock)
#include "onoff_gangs.hpp" // which exposes are switchable channels (device timers)
#include "tz_send.hpp"     // one set message through the converters (several keys, several frames)
#include "attr_store.hpp" // the meter multiplier / divisor pairs kept per device across a restart

#include "metrics/metrics_macros.h"

#include "zhc/runtime/attr_store.hpp"   // zhc::g_cluster_attr_store
#include "zhc/runtime/expose_range.hpp"
#include "zhc/runtime/poll.hpp"         // zhc::kStepFlagPoll: the library's side of the definition polls
#include <memory>

#include "definitions/lumi/_shared.hpp"
#include "definitions/tuya/_shared.hpp"   // exposes_from_dp_map
#include "definitions/_generic/_shared.hpp"   // color_hex_support, color_state, color_temp_to_send
#include "definitions/_generic/light.hpp"     // writes_generic_color_temp
#include "zhc/devices/lumi_registry.hpp"
#include "zhc/devices/efekta_registry.hpp"
#include "zhc/devices/adeo_registry.hpp"
#include "zhc/devices/develco_registry.hpp"
#include "zhc/devices/feibit_registry.hpp"
#include "zhc/devices/gledopto_registry.hpp"
#include "zhc/devices/hive_registry.hpp"
#include "zhc/devices/iluminize_registry.hpp"
#include "zhc/devices/legrand_registry.hpp"
#include "zhc/devices/muller_licht_registry.hpp"
#include "zhc/devices/nue_3a_registry.hpp"
#include "zhc/devices/orvibo_registry.hpp"
#include "zhc/devices/paulmann_registry.hpp"
#include "zhc/devices/robb_registry.hpp"
#include "zhc/devices/shinasystem_registry.hpp"
#include "zhc/devices/slacky_diy_registry.hpp"
#include "zhc/devices/third_reality_registry.hpp"
// Tier D registries.
#include "zhc/devices/yale_registry.hpp"
#include "zhc/devices/sengled_registry.hpp"
#include "zhc/devices/smartthings_registry.hpp"
#include "zhc/devices/yokis_registry.hpp"
#include "zhc/devices/zemismart_registry.hpp"
#include "zhc/devices/ewelink_registry.hpp"
#include "zhc/devices/candeo_registry.hpp"
#include "zhc/devices/sylvania_registry.hpp"
#include "zhc/devices/sinope_registry.hpp"
#include "zhc/devices/qa_registry.hpp"
#include "zhc/devices/lincukoo_registry.hpp"
#include "zhc/devices/bitron_registry.hpp"
#include "zhc/devices/aurora_lighting_registry.hpp"
#include "zhc/devices/immax_registry.hpp"
#include "zhc/devices/bosch_registry.hpp"
#include "zhc/devices/shelly_registry.hpp"
#include "zhc/devices/owon_registry.hpp"
#include "zhc/devices/adurosmart_registry.hpp"
#include "zhc/devices/tier_e_registries.hpp"
#include "zhc/devices/heiman_registry.hpp"
#include "zhc/devices/ikea_registry.hpp"
#include "zhc/devices/innr_registry.hpp"
#include "zhc/devices/ledvance_registry.hpp"
#include "zhc/devices/namron_registry.hpp"
#include "zhc/devices/osram_registry.hpp"
#include "zhc/devices/sunricher_registry.hpp"
#include "zhc/devices/moes_registry.hpp"
#include "zhc/devices/philips_registry.hpp"
#include "zhc/devices/saswell_registry.hpp"
#include "zhc/devices/schneider_registry.hpp"
#include "zhc/devices/sonoff_registry.hpp"
#include "zhc/devices/tuya_registry.hpp"
#include "zhc/runtime/definition.hpp"
#include "zhc/runtime/definition_runtime.hpp"
#include "zhc/runtime/dispatch.hpp"
#include "zhc/runtime/store.hpp"
#include "zhc/runtime/timer.hpp"
#include "zhc/types.hpp"
#include "zhc/cluster_names.hpp"
#include "zhc/zcl/decoder.hpp"
#include "zhc/zcl/foundation.hpp"
#include "zhc/zcl/header.hpp"

#include "zhc_adapter_fallback.hpp"
#include "zhc_adapter_internal.hpp"

static const char* TAG = "zhc_adapter";

// ── LOCK MODEL ────────────────────────────────────────────────────────
// (1) s_slots_mtx guards g_slots / g_slot_count (append + linear scan).
//     Holds are SHORT: no registry walk, no synth, no radio I/O, no
//     publish ever runs while it is held.
// (2) g_pool_mtx (in the fallback) guards the synth definition pool.
// (3) ORDER: s_slots_mtx → g_pool_mtx, NEVER nested. Slot resolution
//     releases s_slots_mtx BEFORE any synth/owns() takes g_pool_mtx.
//     Eviction runs the other way: it holds g_pool_mtx and touches
//     g_slots LOCKLESSLY via word-atomic pointer clears
//     (cached_def / cached_supplement = nullptr). Safe because
//     aligned-pointer stores are atomic on both 32-bit targets AND the
//     table is append-only (no slot ever moves under the lockless reader).
// (4) Per-slot cfg_nwk is latched by set_runtime_addr BEFORE the
//     synchronous try_decode / configure read that consumes it
//     (latch-before-read) — no cross-call addressing mutex.
// (5) g_timer_mux (portMUX spinlock, not a mutex) guards the timer slots.
// (6) g_def_memo_mtx guards the find_definition() memo. Leaf lock: held
//     only around the memo's own get/put, never across the registry walk.
// ──────────────────────────────────────────────────────────────────────

namespace {

// Wall-clock hook exposed to the library. Returns ms since boot.
std::uint32_t now_ms() {
    return static_cast<std::uint32_t>(esp_timer_get_time() / 1000ULL);
}

// Shared runtime state store — one DeviceRuntimeState per joined device,
// indexed by the per-IEEE slot index (see IeeeSlot below). Was pinned to
// 32 (P2-T13 finding): the network can hold up to ZAP_MAX_DEVICES (200),
// so device 33+ aliased onto slot index 0 and corrupted converter state
// (press/hold timers, Tuya action de-dup) shared across unrelated devices.
// Sized to the canonical ZAP_MAX_DEVICES so the slot index is always
// in-range and every device gets its own runtime state + def cache.
constexpr std::size_t kMaxDevices = ZAP_MAX_DEVICES;
// PSRAM-resident (EXT_RAM_BSS_ATTR): RuntimeStore<200> is ~11 KB and the
// store is only touched from warm task context (decode / configure /
// command), never from an ISR or DMA — so external RAM is safe and keeps
// the 200-entry bump off the tight internal DRAM budget (S3 dram0). The
// `= {}` initialiser is dropped (startup zeroes .ext_ram.bss), matching
// the g_merged convention.
EXT_RAM_BSS_ATTR zhc::RuntimeStore<kMaxDevices> g_store;

// ── ESP-IDF timer scheduler ──────────────────────────────────────────
// Fixed-capacity pool of one-shot esp_timer handles. Mirrors the host
// fake's interface so converters that depend on TimerScheduler run
// identically on host tests and on hardware.
constexpr std::size_t kMaxIdfTimers = 16;

struct IdfTimerSlot {
    esp_timer_handle_t handle;
    std::uint16_t      device_index;
    std::uint32_t      user_tag;
    zhc::TimerFiredFn  fn;
    void*              user_data;
    // Generation tag (P2-T13 finding, def 7): bumped on every (de)alloc
    // of the slot. A TimerId carries the generation it was minted at so a
    // late cancel of a slot that has since fired + been reused for a
    // different timer is rejected (ABA guard). The id is the low 16 bits
    // (slot index +1) packed with the generation in the high 16 bits.
    // The uint16_t generation wrap is benign: one-shot timer lifetimes are
    // far shorter than 2^16 reuses of a single slot, so an aliasing
    // collision across a full wrap is not reachable in practice.
    std::uint16_t      generation;
    bool               in_use;
};

IdfTimerSlot g_timer_slots[kMaxIdfTimers] = {};

// Timer slots are mutated from two contexts: the caller (decode /
// configure task) via idf_timer_schedule / idf_timer_cancel, and the
// esp_timer service task via idf_timer_fire_thunk. The `in_use` /
// `handle` / `generation` fields race between them — a portMUX critical
// section (not a mutex: fire_thunk runs in a high-prio service task and
// must not block) serialises the transitions. Matches the spinlock
// pattern used in znp_driver (znp_worker.cpp s_slot_mux).
portMUX_TYPE g_timer_mux = portMUX_INITIALIZER_UNLOCKED;

// Pack/unpack a TimerId from (slot index, generation). ids are 1-based on
// the slot so 0 stays reserved for kInvalidTimerId.
inline zhc::TimerId timer_id_pack(std::size_t i, std::uint16_t gen) {
    return static_cast<zhc::TimerId>(
        ((static_cast<std::uint32_t>(gen) << 16) |
         (static_cast<std::uint32_t>(i) + 1)));
}
inline std::size_t   timer_id_slot(zhc::TimerId id) {
    return static_cast<std::size_t>((static_cast<std::uint32_t>(id) & 0xFFFFu) - 1);
}
inline std::uint16_t timer_id_gen(zhc::TimerId id) {
    return static_cast<std::uint16_t>(static_cast<std::uint32_t>(id) >> 16);
}

void idf_timer_fire_thunk(void* arg) {
    auto* slot = static_cast<IdfTimerSlot*>(arg);
    if (!slot) return;
    // Snapshot the user callback args + release the slot under the mux so
    // a concurrent cancel can't double-delete the handle. The fn itself
    // runs OUTSIDE the critical section (it may re-enter the timer API).
    zhc::TimerFiredFn  fn        = nullptr;
    std::uint16_t      dev_index = 0;
    std::uint32_t      tag       = 0;
    void*              user      = nullptr;
    esp_timer_handle_t to_delete = nullptr;
    portENTER_CRITICAL(&g_timer_mux);
    if (slot->in_use) {
        fn        = slot->fn;
        dev_index = slot->device_index;
        tag       = slot->user_tag;
        user      = slot->user_data;
        to_delete = slot->handle;
        slot->handle = nullptr;
        slot->in_use = false;
        ++slot->generation;   // invalidate any outstanding TimerId for this slot
    }
    portEXIT_CRITICAL(&g_timer_mux);
    if (to_delete) esp_timer_delete(to_delete);
    if (fn) fn(dev_index, tag, user);
}

zhc::TimerId idf_timer_schedule(void*,
                                 std::uint32_t delay_ms,
                                 std::uint16_t device_index,
                                 std::uint32_t user_tag,
                                 zhc::TimerFiredFn fn,
                                 void* user_data) {
    for (std::size_t i = 0; i < kMaxIdfTimers; ++i) {
        std::uint16_t gen;
        portENTER_CRITICAL(&g_timer_mux);
        if (g_timer_slots[i].in_use) { portEXIT_CRITICAL(&g_timer_mux); continue; }
        auto& s = g_timer_slots[i];
        s.device_index = device_index;
        s.user_tag     = user_tag;
        s.fn           = fn;
        s.user_data    = user_data;
        s.handle       = nullptr;
        s.in_use       = true;
        gen            = s.generation;
        portEXIT_CRITICAL(&g_timer_mux);

        esp_timer_create_args_t args{};
        args.callback        = &idf_timer_fire_thunk;
        args.arg             = &g_timer_slots[i];
        args.dispatch_method = ESP_TIMER_TASK;
        args.name            = "zhc";
        esp_timer_handle_t h = nullptr;
        if (esp_timer_create(&args, &h) != ESP_OK) {
            portENTER_CRITICAL(&g_timer_mux);
            g_timer_slots[i].in_use = false;
            ++g_timer_slots[i].generation;
            portEXIT_CRITICAL(&g_timer_mux);
            return zhc::kInvalidTimerId;
        }
        // Publish the handle before arming so a fire/cancel sees it.
        portENTER_CRITICAL(&g_timer_mux);
        g_timer_slots[i].handle = h;
        portEXIT_CRITICAL(&g_timer_mux);
        if (esp_timer_start_once(h,
                                   static_cast<uint64_t>(delay_ms) * 1000ULL) != ESP_OK) {
            portENTER_CRITICAL(&g_timer_mux);
            g_timer_slots[i].handle = nullptr;
            g_timer_slots[i].in_use = false;
            ++g_timer_slots[i].generation;
            portEXIT_CRITICAL(&g_timer_mux);
            esp_timer_delete(h);
            return zhc::kInvalidTimerId;
        }
        return timer_id_pack(i, gen);
    }
    ESP_LOGW("zhc_adapter", "timer pool exhausted (cap=%zu)", kMaxIdfTimers);
    return zhc::kInvalidTimerId;
}

void idf_timer_cancel(void*, zhc::TimerId id) {
    if (id == zhc::kInvalidTimerId) return;
    const std::size_t i = timer_id_slot(id);
    if (i >= kMaxIdfTimers) return;
    const std::uint16_t want_gen = timer_id_gen(id);
    esp_timer_handle_t to_delete = nullptr;
    portENTER_CRITICAL(&g_timer_mux);
    auto& s = g_timer_slots[i];
    // ABA guard: reject the cancel if the slot has been reused since this
    // id was minted (fired + rescheduled for a different timer).
    if (s.in_use && s.generation == want_gen) {
        to_delete = s.handle;
        s.handle  = nullptr;
        s.in_use  = false;
        ++s.generation;
    }
    portEXIT_CRITICAL(&g_timer_mux);
    if (to_delete) {
        esp_timer_stop(to_delete);
        esp_timer_delete(to_delete);
    }
}

zhc::TimerScheduler g_timer_scheduler{
    .schedule = &idf_timer_schedule,
    .cancel   = &idf_timer_cancel,
    .impl     = nullptr,
};

// Device-index allocator keyed on IEEE. Small linear table; swap for
// a hashmap if the device count grows past a few dozen.
//
// `cached_def` piggy-backs on the same table — populated on the first
// `zhac_adapter_try_decode` for a given ieee and reused for every
// subsequent frame. Without it each frame walks the 5000+ merged
// registry through 3 strcmp passes. nwk_addr is not a safe key —
// rejoins rotate it — so we cache by ieee here in the existing slot.
//
// Concurrency (P2-T13 findings, defs 2/3/4): the table is APPEND-ONLY —
// a device's slot index, once assigned, is stable for the life of the
// process, which is what lets the configure_* bridges resolve their
// per-call address by `device_index` alone (ieee = the slot's key field;
// nwk = cfg_nwk below). Locking (s_slots_mtx, order vs g_pool_mtx, lockless
// eviction): see LOCK MODEL at top of file.
struct IeeeSlot {
    std::uint64_t                  ieee;
    std::uint16_t                  idx;
    // Per-call addressing (def 3+4). Latched by zhac_adapter_set_runtime_addr
    // (radio task, before try_decode) and by zhac_adapter_configure, keyed
    // on this slot's device_index. The configure_* bridges read THESE —
    // indexed by the library-supplied device_index — instead of a pair of
    // cross-call module globals, so a configure on one device and a decode
    // on another can run in parallel without clobbering each other's
    // destination address. nwk rotates on rejoin; ieee is the stable key.
    std::uint16_t                  cfg_nwk;
    const zhc::PreparedDefinition* cached_def;
    // Supplementary fallback def — populated when a registry match
    // exists but the device advertises additional clusters the
    // registry def doesn't bind (DIY fork of a known device). Null
    // when the primary def covers everything the fallback would have
    // emitted, or when the primary IS the fallback (pure synth path).
    const zhc::PreparedDefinition* cached_supplement;
};
// PSRAM-resident (EXT_RAM_BSS_ATTR): IeeeSlot is ~32 B; ZAP_MAX_DEVICES
// (200) entries ≈ 6.4 KB. Warm-path only (task context), never ISR — so
// external RAM is safe, matching g_merged / g_store. `= {}` dropped
// (.ext_ram.bss is zeroed at startup).
EXT_RAM_BSS_ATTR IeeeSlot g_slots[kMaxDevices];
std::size_t g_slot_count = 0;

// Returned by resolve_device_index when the (now ZAP_MAX_DEVICES-sized)
// table is genuinely full. NEVER alias to 0 — that is a real device's
// slot and aliasing corrupts its converter state (the bug this fixes).
constexpr std::uint16_t kInvalidDeviceIndex = 0xFFFF;

// Slot-table mutex (def 2). Created at static-init time (global ctor),
// matching the fallback pool's PoolMtxInit style — NOT lazily, so the
// very first radio frame already has a valid lock. See lock-order note
// on IeeeSlot above.
SemaphoreHandle_t s_slots_mtx = nullptr;
struct SlotsMtxInit { SlotsMtxInit() { s_slots_mtx = xSemaphoreCreateMutex(); } };
SlotsMtxInit s_slots_mtx_init;

struct SlotsLock {
    SlotsLock()  { if (s_slots_mtx) xSemaphoreTake(s_slots_mtx, portMAX_DELAY); }
    ~SlotsLock() { if (s_slots_mtx) xSemaphoreGive(s_slots_mtx); }
    SlotsLock(const SlotsLock&)            = delete;
    SlotsLock& operator=(const SlotsLock&) = delete;
};

// Caller must hold s_slots_mtx. Append-only scan.
IeeeSlot* find_slot_locked(std::uint64_t ieee) {
    for (std::size_t i = 0; i < g_slot_count; ++i) {
        if (g_slots[i].ieee == ieee) return &g_slots[i];
    }
    return nullptr;
}

// INVARIANT: APPEND-ONLY — never compact/recycle/reorder slots. Per-call
// addressing (cfg_nwk by device_index) AND lockless eviction both depend on
// a slot index being stable for process life. See LOCK MODEL (top of file).
//
// Returns the stable slot index for `ieee`, allocating on first sight.
// Returns kInvalidDeviceIndex iff the table is full (caller must treat
// that as "drop this device" — never index a real slot).
std::uint16_t resolve_device_index(std::uint64_t ieee) {
    SlotsLock lock;
    if (auto* s = find_slot_locked(ieee)) return s->idx;
    if (g_slot_count < kMaxDevices) {
        const auto idx = static_cast<std::uint16_t>(g_slot_count);
        g_slots[g_slot_count].ieee              = ieee;
        g_slots[g_slot_count].idx               = idx;
        g_slots[g_slot_count].cfg_nwk           = 0;
        g_slots[g_slot_count].cached_def        = nullptr;
        g_slots[g_slot_count].cached_supplement = nullptr;
        // The slot's runtime store (converters' scratch: Tuya units, a light's kept mode) starts empty for the
        // device it now belongs to (W3-T3 review M4; W6-T1 review M8: only when the slot goes to another IEEE, and a
        // slot never changes hands after this -- so a device re-interviewed or re-paired keeps its own bytes).
        // Under s_slots_mtx: the index is not visible to any decode before it returns.
        g_store.reset(idx);
        // INVARIANT: APPEND-ONLY — never compact/recycle/reorder slots. Per-call
        // addressing (cfg_nwk by device_index) AND lockless eviction both depend on
        // a slot index being stable for process life. See LOCK MODEL (top of file).
        ++g_slot_count;
        return idx;
    }
    static bool warned = false;
    if (!warned) {
        warned = true;
        ESP_LOGE(TAG, "slot table full (cap=%zu) — device 0x%016llx dropped; "
                       "bump kMaxDevices/ZAP_MAX_DEVICES if the network grew",
                  kMaxDevices, static_cast<unsigned long long>(ieee));
    }
    return kInvalidDeviceIndex;
}

// Negative-match sentinel for cached_def (def 5). A distinct, non-null,
// non-dereferenceable pointer meaning "we resolved this ieee and it
// matched NO definition" — so subsequent frames skip the 5500-def
// registry walk instead of re-walking + re-logging every frame. Kept
// separate from the cached_supplement==primary sentinel (def 8, which
// means "no SUPPLEMENT needed"). Invalidated on register_endpoint /
// fallback_clear / invalidate_def_cache exactly like a real cached_def,
// so a device that later DOES match (new cluster data → synth) is not
// masked. The address of a file-scope object is unique and never a valid
// PreparedDefinition*, so it can never collide with a registry/pool def.
char g_miss_sentinel_storage = 0;
const zhc::PreparedDefinition* const kMissSentinel =
    reinterpret_cast<const zhc::PreparedDefinition*>(&g_miss_sentinel_storage);

// Drop the cached def + supplement for one ieee (takes s_slots_mtx).
// Used by every invalidation hook (register_endpoint, fallback_clear,
// invalidate_def_cache). Clears the negative-miss sentinel too, so a
// device that newly matches is re-resolved on the next frame.
void clear_cached_defs_for(std::uint64_t ieee) {
    SlotsLock lock;
    if (auto* slot = find_slot_locked(ieee)) {
        slot->cached_def        = nullptr;
        slot->cached_supplement = nullptr;
    }
}

// Snapshot of a slot's cached state, taken under s_slots_mtx and copied
// out so callers never dereference g_slots without the lock. `present`
// is false when no slot exists for the ieee yet.
struct SlotSnapshot {
    bool                           present;
    std::uint16_t                  idx;
    std::uint16_t                  cfg_nwk;
    const zhc::PreparedDefinition* cached_def;
    const zhc::PreparedDefinition* cached_supplement;
};

SlotSnapshot snapshot_slot(std::uint64_t ieee) {
    SlotsLock lock;
    if (auto* s = find_slot_locked(ieee)) {
        return { true, s->idx, s->cfg_nwk, s->cached_def, s->cached_supplement };
    }
    return { false, kInvalidDeviceIndex, 0, nullptr, nullptr };
}

// Store the resolved def/supplement back into the slot (takes the lock).
void store_cached_defs(std::uint64_t ieee,
                       const zhc::PreparedDefinition* def,
                       const zhc::PreparedDefinition* supp) {
    SlotsLock lock;
    if (auto* s = find_slot_locked(ieee)) {
        s->cached_def        = def;
        s->cached_supplement = supp;
    }
}

// Merged registry view built from every vendor's kXxxRegistry[].
// Copied once at init; walking a single span is simpler than threading
// two spans through every call site.
// PSRAM-resident via EXT_RAM_BSS_ATTR (32 KB of pointers — the old
// comment claimed PSRAM but the array actually sat in internal .bss).
// Zero-initialised by startup like any .bss; no initialiser allowed.
// Walked on device resolve/diagnostics only — never ISR/per-byte hot.
// Sized generously — bump whenever the total nears the cap.
// Total ported defs ≈ 5500+ and growing. Cap must stay above the sum
// or the last-added vendors (tier_e → miboxer, aurora_lighting, …)
// are silently truncated and lookups mis-route to earlier stubs.
constexpr std::size_t kMaxRegistry = 8192;
EXT_RAM_BSS_ATTR const zhc::PreparedDefinition* g_merged[kMaxRegistry];
std::size_t g_merged_count = 0;
// Set once g_merged is complete. The P4 starts TaskHAP before
// zhac_adapter_init(), so a device.list can walk an empty or half-built
// registry; that result must not be remembered (g_def_memo below).
std::atomic<bool> g_merged_ready{false};

void merge_registries() {
    g_merged_count = 0;
    const auto add = [](const zhc::PreparedDefinition* const* src,
                        std::size_t n) {
        for (std::size_t i = 0; i < n && g_merged_count < kMaxRegistry; ++i) {
            g_merged[g_merged_count++] = src[i];
        }
    };
    add(zhc::devices::lumi::kLumiRegistry,
        zhc::devices::lumi::kLumiRegistryCount);
    add(zhc::devices::tuya::kTuyaRegistry,
        zhc::devices::tuya::kTuyaRegistryCount);
    add(zhc::devices::moes::kMoesRegistry,
        zhc::devices::moes::kMoesRegistryCount);
    add(zhc::devices::philips::kPhilipsRegistry,
        zhc::devices::philips::kPhilipsRegistryCount);
    add(zhc::devices::sonoff::kSonoffRegistry,
        zhc::devices::sonoff::kSonoffRegistryCount);
    add(zhc::devices::heiman::kHeimanRegistry,
        zhc::devices::heiman::kHeimanRegistryCount);
    add(zhc::devices::saswell::kSaswellRegistry,
        zhc::devices::saswell::kSaswellRegistryCount);
    add(zhc::devices::efekta::kEfektaRegistry,
        zhc::devices::efekta::kEfektaRegistryCount);
    add(zhc::devices::schneider::kSchneiderRegistry,
        zhc::devices::schneider::kSchneiderRegistryCount);
    add(zhc::devices::ikea::kIkeaRegistry,
        zhc::devices::ikea::kIkeaRegistryCount);
    add(zhc::devices::innr::kInnrRegistry,
        zhc::devices::innr::kInnrRegistryCount);
    add(zhc::devices::gledopto::kGledoptoRegistry,
        zhc::devices::gledopto::kGledoptoRegistryCount);
    add(zhc::devices::sunricher::kSunricherRegistry,
        zhc::devices::sunricher::kSunricherRegistryCount);
    add(zhc::devices::namron::kNamronRegistry,
        zhc::devices::namron::kNamronRegistryCount);
    add(zhc::devices::ledvance::kLedvanceRegistry,
        zhc::devices::ledvance::kLedvanceRegistryCount);
    add(zhc::devices::osram::kOsramRegistry,
        zhc::devices::osram::kOsramRegistryCount);
    add(zhc::devices::adeo::kAdeoRegistry,
        zhc::devices::adeo::kAdeoRegistryCount);
    add(zhc::devices::legrand::kLegrandRegistry,
        zhc::devices::legrand::kLegrandRegistryCount);
    add(zhc::devices::shinasystem::kShinasystemRegistry,
        zhc::devices::shinasystem::kShinasystemRegistryCount);
    add(zhc::devices::third_reality::kThirdRealityRegistry,
        zhc::devices::third_reality::kThirdRealityRegistryCount);
    add(zhc::devices::robb::kRobbRegistry,
        zhc::devices::robb::kRobbRegistryCount);
    add(zhc::devices::paulmann::kPaulmannRegistry,
        zhc::devices::paulmann::kPaulmannRegistryCount);
    add(zhc::devices::orvibo::kOrviboRegistry,
        zhc::devices::orvibo::kOrviboRegistryCount);
    add(zhc::devices::slacky_diy::kSlackyDiyRegistry,
        zhc::devices::slacky_diy::kSlackyDiyRegistryCount);
    add(zhc::devices::nue_3a::kNue3aRegistry,
        zhc::devices::nue_3a::kNue3aRegistryCount);
    add(zhc::devices::muller_licht::kMullerLichtRegistry,
        zhc::devices::muller_licht::kMullerLichtRegistryCount);
    add(zhc::devices::develco::kDevelcoRegistry,
        zhc::devices::develco::kDevelcoRegistryCount);
    add(zhc::devices::iluminize::kIluminizeRegistry,
        zhc::devices::iluminize::kIluminizeRegistryCount);
    add(zhc::devices::hive::kHiveRegistry,
        zhc::devices::hive::kHiveRegistryCount);
    add(zhc::devices::feibit::kFeibitRegistry,
        zhc::devices::feibit::kFeibitRegistryCount);
    add(zhc::devices::yale::kYaleRegistry,
        zhc::devices::yale::kYaleRegistryCount);
    add(zhc::devices::sengled::kSengledRegistry,
        zhc::devices::sengled::kSengledRegistryCount);
    add(zhc::devices::smartthings::kSmartthingsRegistry,
        zhc::devices::smartthings::kSmartthingsRegistryCount);
    add(zhc::devices::yokis::kYokisRegistry,
        zhc::devices::yokis::kYokisRegistryCount);
    add(zhc::devices::zemismart::kZemismartRegistry,
        zhc::devices::zemismart::kZemismartRegistryCount);
    add(zhc::devices::ewelink::kEwelinkRegistry,
        zhc::devices::ewelink::kEwelinkRegistryCount);
    add(zhc::devices::candeo::kCandeoRegistry,
        zhc::devices::candeo::kCandeoRegistryCount);
    add(zhc::devices::sylvania::kSylvaniaRegistry,
        zhc::devices::sylvania::kSylvaniaRegistryCount);
    add(zhc::devices::sinope::kSinopeRegistry,
        zhc::devices::sinope::kSinopeRegistryCount);
    add(zhc::devices::qa::kQaRegistry,
        zhc::devices::qa::kQaRegistryCount);
    add(zhc::devices::lincukoo::kLincukooRegistry,
        zhc::devices::lincukoo::kLincukooRegistryCount);
    add(zhc::devices::bitron::kBitronRegistry,
        zhc::devices::bitron::kBitronRegistryCount);
    add(zhc::devices::aurora_lighting::kAuroraLightingRegistry,
        zhc::devices::aurora_lighting::kAuroraLightingRegistryCount);
    add(zhc::devices::immax::kImmaxRegistry,
        zhc::devices::immax::kImmaxRegistryCount);
    add(zhc::devices::bosch::kBoschRegistry,
        zhc::devices::bosch::kBoschRegistryCount);
    add(zhc::devices::shelly::kShellyRegistry,
        zhc::devices::shelly::kShellyRegistryCount);
    add(zhc::devices::owon::kOwonRegistry,
        zhc::devices::owon::kOwonRegistryCount);
    add(zhc::devices::adurosmart::kAdurosmartRegistry,
        zhc::devices::adurosmart::kAdurosmartRegistryCount);
    // Tier E — 323 long-tail vendors iterated via aggregator.
    for (std::size_t i = 0;
         i < zhc::devices::tier_e::kTierERegistriesCount; ++i) {
        const auto& e = zhc::devices::tier_e::kTierERegistries[i];
        add(e.reg, e.count);
    }
    g_merged_ready.store(true, std::memory_order_release);
}

// find_definition() results, remembered (policy in src/def_memo.hpp):
// device.list, Home Assistant discovery and the device page resolve every
// device on every call, and each cold lookup walks all of g_merged. PSRAM like
// g_merged: task context only, never an ISR. g_def_memo_mtx is a leaf lock,
// nothing else is called while it is held.
EXT_RAM_BSS_ATTR zhac_def_memo::Memo<const zhc::PreparedDefinition*> g_def_memo;
SemaphoreHandle_t g_def_memo_mtx = xSemaphoreCreateMutex();

// `app_version`: the device's Basic applicationVersion, -1 when not known (z2m fingerprints may name it: HOBEIAN
// ZG-101Z is TS004F / _TZ3000_abrsvsou at 145, ZG-101ZD otherwise; W6-B2 H6).
const zhc::PreparedDefinition* find_definition(const char* model_id,
                                                 const char* manu_name, int app_version = -1) {
    const bool memo = g_def_memo_mtx && g_merged_ready.load(std::memory_order_acquire);
    const zhc::PreparedDefinition* def = nullptr;
    if (memo) {
        xSemaphoreTake(g_def_memo_mtx, portMAX_DELAY);
        const bool hit = g_def_memo.get(model_id, manu_name, &def, app_version);
        xSemaphoreGive(g_def_memo_mtx);
        if (hit) return def;
    }
    // The walk runs unlocked: one cold lookup must not stall the others' hits.
    std::span<const zhc::PreparedDefinition* const> view(
        g_merged, g_merged_count);
    def = zhc::find_definition(model_id, manu_name, view, {}, app_version);
    if (memo) {
        xSemaphoreTake(g_def_memo_mtx, portMAX_DELAY);
        g_def_memo.put(model_id, manu_name, def, app_version);
        xSemaphoreGive(g_def_memo_mtx);
    }
    return def;
}

int app_version_of(std::uint64_t ieee);   // the kept Basic applicationVersion (below), -1 for none

// Registry first, cluster-based fallback second. `ieee == 0` → registry
// only (used by callers that don't have a device record).
const zhc::PreparedDefinition* resolve_definition(std::uint64_t ieee,
                                                    const char* model_id,
                                                    const char* manu_name) {
    if (const auto* def = find_definition(model_id, manu_name, ieee ? app_version_of(ieee) : -1)) return def;
    if (ieee == 0) return nullptr;
    return zhc_fallback::synth_definition(ieee, model_id, manu_name, nullptr);
}

// Registry definitions that never get a supplement, whatever clusters the
// device advertises.
//  * Aqara/Xiaomi. Their definitions decode what the devices send and bind
//    only where z2m does, mostly nothing; a fill-in would bind and set up
//    reporting z2m leaves alone (a sleeping sensor never answers) and decode
//    OnOff or illuminance a second time, on the generic scale.
//  * Livolo. The devices speak their own protocol over the standard
//    clusters: state frames on genPowerCfg, the keep-alive toggle and the
//    channel prelude on genOnOff / genLevelCtrl (z2m livolo.ts). A generic
//    decoder misreads them, and TI0001-switch-2gang names its gangs
//    state_left / state_right with no endpoint map (both on endpoint 6), so
//    the supplement's own rule cannot see it covers genOnOff.
bool no_supplement(const zhc::PreparedDefinition* primary) {
    for (std::size_t i = 0; i < zhc::devices::lumi::kLumiRegistryCount; ++i)
        if (zhc::devices::lumi::kLumiRegistry[i] == primary) return true;
    for (std::size_t i = 0; i < zhc::devices::livolo::kLivoloRegistryCount; ++i)
        if (zhc::devices::livolo::kLivoloRegistry[i] == primary) return true;
    return false;
}

// Build a supplementary fallback def for the clusters `primary` does not
// handle (zhc_fallback::synth_definition: binds, decodes or exposes).
// Returns nullptr if the primary already covers everything the
// fallback would emit, or if no cluster data was registered for this
// ieee. The returned pointer is owned by the fallback pool.
//
// Only emits when `primary` came from the registry. A primary that is
// itself a fallback synth is already the full view of the device's
// clusters — there's nothing left to add.
//
// Caching: uses slot->cached_supplement as a two-state cache.
//   nullptr          → not yet computed (initial state, or invalidated)
//   == primary       → computed, synth returned nullptr (negative sentinel;
//                      primary covers everything, no supplement needed)
//   anything else    → computed, valid supplement pointer
// The sentinel (primary) is safe because the supplement pointer would
// never legitimately equal the primary (they come from different pools).
const zhc::PreparedDefinition* resolve_supplement(std::uint64_t ieee,
                                                    const char* model_id,
                                                    const char* manu_name,
                                                    const zhc::PreparedDefinition* primary) {
    if (ieee == 0 || !primary) return nullptr;
    if (find_definition(model_id, manu_name) == nullptr) return nullptr;
    if (no_supplement(primary)) return nullptr;

    // Check per-slot cache before running synth. The snapshot reads the
    // cached_supplement state under s_slots_mtx and copies it out — synth
    // (which takes g_pool_mtx) NEVER runs while we hold the slot lock, so
    // the two mutexes are sequential, never nested.
    const SlotSnapshot snap = snapshot_slot(ieee);
    if (snap.present) {
        if (snap.cached_supplement == primary) {
            // Negative sentinel: previously computed, no supplement needed.
            return nullptr;
        }
        if (snap.cached_supplement != nullptr) {
            // Positive cache hit.
            return snap.cached_supplement;
        }
        // Cache miss — compute (slot lock released), then store result.
        const zhc::PreparedDefinition* result =
            zhc_fallback::synth_definition(ieee, model_id, manu_name, primary);
        // Store sentinel (primary) for negative result, real pointer for positive.
        const zhc::PreparedDefinition* to_store = result ? result : primary;
        // Race (b) closure, same shape as the decode-miss path: synth ran
        // without this caller holding the pool mutex, so the pool entry
        // backing `result` may have been evicted / repurposed between
        // resolve and the store above — and the invalidation walk may
        // have run BEFORE the store landed, missing it. Store first,
        // then re-validate ownership under the pool lock; on failure
        // drop the cached copy so no stale pool pointer persists. The
        // negative sentinel (registry `primary`) is not pool storage and
        // always passes owns(). The local `result` still serves this one
        // call — same one-generation A/B-buffer argument as decode-miss.
        if (!zhc_fallback::owns(ieee, to_store)) {
            to_store = nullptr;
        }
        // Re-find the slot under the lock to store (it can't have moved —
        // append-only — but another invalidation may have cleared it; the
        // store is idempotent either way).
        {
            SlotsLock lock;
            if (auto* slot = find_slot_locked(ieee)) {
                slot->cached_supplement = to_store;
            }
        }
        return result;
    }

    // No slot yet — compute without caching (slot created on next try_decode).
    return zhc_fallback::synth_definition(ieee, model_id, manu_name, primary);
}

// Cluster id → canonical z2m name. Table lives in
// `zhc/cluster_names.hpp` — shared with the host fixture runner so both
// sides cannot silently drift (see Mi-Cube rotate regression).
using zhc::cluster_id_to_name;

// One-line summary of a Value for observational logging.
void format_value(char* out, std::size_t cap, const zhc::Value& v) {
    switch (v.type) {
        case zhc::ValueType::Bool:
            std::snprintf(out, cap, "%s", v.b ? "true" : "false");
            break;
        case zhc::ValueType::Uint:
            std::snprintf(out, cap, "%llu",
                          static_cast<unsigned long long>(v.u));
            break;
        case zhc::ValueType::Int:
            std::snprintf(out, cap, "%lld",
                          static_cast<long long>(v.i));
            break;
        case zhc::ValueType::Float:
            std::snprintf(out, cap, "%.3f", static_cast<double>(v.f));
            break;
        case zhc::ValueType::StringRef:
            std::snprintf(out, cap, "\"%s\"", v.str ? v.str : "");
            break;
        case zhc::ValueType::BytesRef:
            std::snprintf(out, cap, "<%zu bytes>", v.bytes.size());
            break;
        case zhc::ValueType::ObjectRef:
            std::snprintf(out, cap, "<object>");
            break;
        default:
            std::snprintf(out, cap, "?");
            break;
    }
}

void log_payload(std::uint64_t ieee,
                  const zhc::PreparedDefinition& def,
                  const zhc::DispatchResult& result,
                  std::uint16_t cluster_id,
                  const zhc::DecodedMessage* msg,
                  const std::uint8_t* zcl,
                  std::size_t zcl_len) {
    char prefix[80];
    std::snprintf(prefix, sizeof(prefix),
                   "[zhc-lib] 0x%016llx %s/%s",
                   static_cast<unsigned long long>(ieee),
                   def.vendor ? def.vendor : "?",
                   def.model  ? def.model  : "?");
    if (!result.any_matched) {
        // Show why the frame didn't match: cluster, family, command/attr,
        // first 16 bytes of raw ZCL. Lets ports be debugged without a
        // sniffer trace. Not for IAS ACE (0x0501), whose arm and bypass
        // commands carry the PIN typed on the keypad, nor for a door lock's
        // operation and programming event notifications (0x0101, 0x20/0x21),
        // which carry the PIN used (review ZR-06).
        char hex[3 * 16 + 1] = {0};
        const bool hide = cluster_id == 0x0501 ||
                          (cluster_id == 0x0101 && msg && (msg->command_id == 0x20 || msg->command_id == 0x21));
        const std::size_t n = hide ? 0 : (zcl_len < 16 ? zcl_len : 16);
        for (std::size_t i = 0; i < n; ++i) {
            std::snprintf(hex + i * 3, 4, "%02x ", zcl[i]);
        }
        if (hide) std::snprintf(hex, sizeof(hex), "<hidden>");
        const char* family_name = "?";
        if (msg) {
            switch (msg->family) {
                case zhc::FrameFamily::Zcl:    family_name = "Zcl"; break;
                case zhc::FrameFamily::TuyaDp: family_name = "TuyaDp"; break;
            }
        }
        // Benign protocol housekeeping carries no device state — demote to
        // debug so it doesn't read like a device-coverage gap:
        //   * any ZCL Default Response (global cmd 0x0B, any cluster)
        //   * Tuya 0xEF00 MCU management — 0x10/0x11 version, 0x24 sync-time,
        //     0x25 gateway-connection-status
        bool protocol_noise = false;
        if (msg) {
            const auto cmd = msg->command_id;
            const bool cluster_specific =
                zcl_len >= 1 && (zcl[0] & 0x03) == 0x01;
            // Global responses to our own requests: default response (0x0B),
            // write-attributes response (0x04), configure-reporting response
            // (0x07), and a Basic read response nothing decodes (the answer
            // to an availability ping or the interview's reads). Never device
            // state; logging them as "(no match)" sent owners hunting for a
            // decoder that does not need to exist.
            if (!cluster_specific && (cmd == 0x0B || cmd == 0x04 || cmd == 0x07)) {
                protocol_noise = true;
            } else if (cluster_id == 0x0000 && !cluster_specific && cmd == 0x01) {
                protocol_noise = true;
            } else if (cluster_id == 0xEF00 && cluster_specific &&
                       (cmd == 0x10 || cmd == 0x11 ||
                        cmd == 0x24 || cmd == 0x25)) {
                protocol_noise = true;
            }
        }
        if (protocol_noise) {
            ESP_LOGD(TAG, "%s  (protocol frame, no state) cluster=0x%04x cmd=0x%02x",
                     prefix, cluster_id, msg ? msg->command_id : 0);
        } else {
            ESP_LOGI(TAG, "%s  (no match) cluster=0x%04x(%s) family=%s type=%u cmd=0x%02x zcl[%zu]=%s%s",
                     prefix, cluster_id,
                     msg && msg->cluster ? msg->cluster : "?",
                     family_name,
                     msg ? static_cast<unsigned>(msg->type) : 0,
                     msg ? msg->command_id : 0,
                     zcl_len, hex, !hide && zcl_len > 16 ? "…" : "");
        }
        return;
    }
    if (result.merged.count == 0) {
        // Matched but produced nothing -- say which frame, or it is undebuggable.
        ESP_LOGI(TAG, "%s  matched, 0 keys (cluster=0x%04x cmd=0x%02x len=%zu)",
                 prefix, cluster_id, msg ? msg->command_id : 0, zcl_len);
        return;
    }
    // One line per frame with the keys inline, like z2m's publish log (research 2026-11-18 A13): the console is a
    // blocking 115200-baud UART written from TaskZigbee, and a line per key cost ~30 bytes of header each.
    char line[192];
    line[0] = '\0';
    std::size_t at = 0;
    for (std::uint8_t i = 0; i < result.merged.count && at < sizeof(line); ++i) {
        const auto& kv = result.merged.items[i];
        char buf[48];
        if (zcl_attr_key_is_secret(kv.key)) std::snprintf(buf, sizeof(buf), "<hidden>");   // a keypad PIN (ZR-06)
        else format_value(buf, sizeof(buf), kv.value);
        const int w = std::snprintf(line + at, sizeof(line) - at, "%s%s=%s", i ? " " : "", kv.key ? kv.key : "?", buf);
        at = w < 0 ? sizeof(line) : at + static_cast<std::size_t>(w);
    }
    ESP_LOGI(TAG, "%s  matched, %u keys: %s%s", prefix, static_cast<unsigned>(result.merged.count), line,
             at >= sizeof(line) ? "…" : "");
}

zhac_shadow_update_fn_t g_shadow_update = nullptr;

void fire_shadow_updates(std::uint64_t ieee,
                          const zhc::DispatchResult& result) {
    if (!g_shadow_update) return;
    for (std::uint8_t i = 0; i < result.merged.count; ++i) {
        const auto& kv = result.merged.items[i];
        if (!kv.key) continue;
        const auto& v = kv.value;
        const std::uint8_t kind = static_cast<std::uint8_t>(v.type);
        g_shadow_update(
            ieee, kv.key, kind,
            v.type == zhc::ValueType::Int   ? v.i : 0,
            v.type == zhc::ValueType::Uint  ? v.u : 0,
            v.type == zhc::ValueType::Float ? v.f : 0.0f,
            v.type == zhc::ValueType::Bool  ? v.b : false,
            v.type == zhc::ValueType::StringRef ? v.str : nullptr);
    }
    // The keys above are one report: the bridge hands them to the shadow in one call (review 2026-11-19 P3 #1).
    g_shadow_update(ieee, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);
}

// While a Tuya datapoint is unmapped, dispatch surfaces it as a raw `dp_<id>`
// key, and the shadow keeps that value across reboots. Once the definition
// decodes the datapoint, the raw row would sit on the States tab forever:
// ask the shadow to forget it. Skipped when this very frame still surfaced
// the datapoint raw (a map entry that abstained on the payload).
void drop_stale_raw_dps(std::uint64_t ieee, const zhc::PreparedDefinition& def,
                        std::span<const zhc::TuyaDpRecord> dps,
                        const zhc::DispatchResult& result) {
    if (!g_shadow_update) return;
    for (const auto& rec : dps) {
        char key[8];
        std::snprintf(key, sizeof(key), "dp_%u", static_cast<unsigned>(rec.dp_id));
        if (result.merged.find(key)) continue;
        if (!zhc::tuya::definition_decodes_dp(def, rec.dp_id)) continue;
        g_shadow_update(ieee, key, ZHAC_SHADOW_KIND_REMOVE, 0, 0, 0.0f, false, nullptr);
    }
}

}  // namespace

extern "C" void zhac_adapter_register_shadow(zhac_shadow_update_fn_t fn) {
    g_shadow_update = fn;
}

namespace {
// Send-when-awake (defined with the send path below): hold a frame for a
// device that sleeps between polls; note that a device just transmitted.
void wake_hold(uint64_t ieee, const char* key, bool query, uint8_t ep,
               uint16_t cluster, const uint8_t* bytes, size_t len, uint8_t sent_tsn, uint16_t profile,
               uint8_t src_ep = 0, uint8_t part = 0, uint16_t gap_ms = 0, uint32_t msg = 0,
               const zhc::Value* value = nullptr);
void wake_seen(uint64_t ieee, uint16_t nwk, const zhc::DispatchResult* result);
void wake_write_rsp(uint64_t ieee, uint16_t cluster, uint8_t tsn, const uint8_t* rec, size_t n);
void write_rsp_heard(uint64_t ieee, uint16_t cluster_id, const uint8_t* zcl, size_t zcl_len);
// Meter polling (defined with the send path below): stop polling a device;
// note that a device was heard, so it needs no availability ping yet.
void meter_forget(uint64_t ieee);
void ping_heard(uint64_t ieee);

zhac_configure_bind_fn_t   g_cfg_bind   = nullptr;
zhac_configure_bind_to_fn_t g_cfg_bind_to = nullptr;
zhac_configure_report_fn_t g_cfg_report = nullptr;
zhac_configure_cmd_fn_t    g_cfg_cmd    = nullptr;
zhac_configure_read_fn_t   g_cfg_read   = nullptr;
zhac_configure_write_fn_t  g_cfg_write  = nullptr;
zhac_configure_sleep_fn_t  g_cfg_sleep  = nullptr;
zhac_state_text_fn_t       g_state_text = nullptr;
zhac_node_endpoints_fn_t   g_node_endpoints = nullptr;

// Per-call addressing (P2-T13, defs 3+4). The zhc library's bridge
// function-pointer types carry (device_index, ep, cluster, ...) but NOT
// the device IEEE/NWK, so each bridge resolves its OWN address from
// g_slots[idx] (ieee + cfg_nwk) keyed on device_index — no shared address
// globals, no cross-call mutex. This read is a SHORT s_slots_mtx scan, NOT
// the old cross-call g_cfg_addr_mtx that the radio RX path (try_decode)
// blocked on across multi-second configure Wait/bind/report round-trips
// (the frame-intake stall + deadlock this fix removes). See LOCK MODEL
// (top of file).
struct BridgeAddr { std::uint64_t ieee; std::uint16_t nwk; bool ok; };
BridgeAddr bridge_addr_for(std::uint16_t idx) {
    SlotsLock lock;
    if (idx < g_slot_count) {
        return { g_slots[idx].ieee, g_slots[idx].cfg_nwk, true };
    }
    return { 0, 0, false };
}

// A definition's bind / report row on its own endpoint goes there. A row with
// endpoint 0 goes to every endpoint the node lists the cluster on as an input
// cluster, in turn (z2m binds and reports on each endpoint
// getEndpointsWithCluster(device, cluster, "input") finds; Develco sensors
// carry theirs on vendor endpoints). The row fails, as z2m's configure throws,
// when the node's known descriptors list the cluster nowhere, or when one
// endpoint fails; the others are still tried, since the bridge cannot tell an
// optional row (whose failure configure skips) from a mandatory one. When the
// interview never got the descriptors (a sleepy device's failed Simple_Desc)
// the row fails and says so: the device needs a re-interview. genBasic
// (0x0000) is refused: the pool cannot tell it from an empty cluster slot.
template <class Send> bool on_row_endpoints(std::uint64_t ieee, std::uint8_t ep, std::uint16_t cluster, Send send) {
    if (ep != 0) return send(ep);
    if (cluster == 0x0000) {
        ESP_LOGW(TAG, "[configure] 0x%016llx endpoint-0 row for cluster 0x0000 refused: genBasic matches every endpoint",
                 static_cast<unsigned long long>(ieee));
        return false;
    }
    std::uint8_t eps[8];
    const int n = g_node_endpoints ? g_node_endpoints(ieee, cluster, eps, sizeof(eps)) : -1;
    if (n < 0) {
        ESP_LOGW(TAG, "[configure] 0x%016llx cluster 0x%04x: endpoint-0 row, but the node's simple descriptors "
                      "are not known; re-interview the device",
                 static_cast<unsigned long long>(ieee), cluster);
        return false;
    }
    if (n == 0) {
        ESP_LOGW(TAG, "[configure] 0x%016llx cluster 0x%04x: endpoint-0 row, but no endpoint lists the cluster",
                 static_cast<unsigned long long>(ieee), cluster);
        return false;
    }
    bool ok = true;
    for (int i = 0; i < n && i < static_cast<int>(sizeof(eps)); ++i) ok = send(eps[i]) && ok;
    return ok;
}

bool configure_bind_to_bridge(std::uint16_t idx, std::uint8_t ep, std::uint16_t cluster, std::uint8_t dst) {
    const auto a = bridge_addr_for(idx);
    return g_cfg_bind_to && a.ok &&
           on_row_endpoints(a.ieee, ep, cluster, [&](std::uint8_t e) { return g_cfg_bind_to(a.ieee, e, cluster, dst); });
}

bool configure_bind_bridge(std::uint16_t idx, std::uint8_t ep,
                            std::uint16_t cluster) {
    const auto a = bridge_addr_for(idx);
    return g_cfg_bind && a.ok &&
           on_row_endpoints(a.ieee, ep, cluster,
                            [&](std::uint8_t e) { return g_cfg_bind(a.ieee, e, cluster); });
}

// A reportable change is sent in the attribute's own width: one past its largest value would wrap (a meter row's
// 5 W x acPowerDivisor 10000 = 50000 is negative as an int16; z2m's herdsman refuses it and the configure fails).
// Clamped to the largest change the type holds -- a threshold no reading crosses less often than z2m intended.
std::uint32_t clamp_report_change(std::uint8_t type, std::uint32_t change) {
    std::uint32_t max = 0xFFFFFFFFu;
    switch (type) {
        case 0x20: max = 0xFF; break;         // uint8
        case 0x21: max = 0xFFFF; break;       // uint16
        case 0x22: max = 0xFFFFFF; break;     // uint24
        case 0x28: max = 0x7F; break;         // int8
        case 0x29: max = 0x7FFF; break;       // int16
        case 0x2A: max = 0x7FFFFF; break;     // int24
        case 0x2B: max = 0x7FFFFFFF; break;   // int32
        default: break;                       // wider integers hold any uint32; others carry no change
    }
    return change > max ? max : change;
}

bool configure_report_bridge(std::uint16_t idx, std::uint8_t ep,
                              std::uint16_t cluster, std::uint16_t attr,
                              std::uint8_t type, std::uint16_t mn,
                              std::uint16_t mx, std::uint32_t change,
                              std::uint16_t manu_code) {
    change = clamp_report_change(type, change);
    const auto a = bridge_addr_for(idx);
    return g_cfg_report && a.ok &&
           on_row_endpoints(a.ieee, ep, cluster, [&](std::uint8_t e) {
               return g_cfg_report(a.ieee, e, cluster, attr, type, mn, mx, change, manu_code);
           });
}

// The adapter passes `flags` through unchanged: the C API's bit is the library's (W6-H4 fix 3).
static_assert(ZHAC_CMD_FLAG_SRC_EP11 == zhc::kStepFlagSrcEndpoint11, "send-from-endpoint-11 bit: C API = library");
bool configure_cmd_bridge(std::uint16_t idx, std::uint8_t ep,
                           std::uint16_t cluster, std::uint8_t cmd,
                           const std::uint8_t* payload,
                           std::uint8_t payload_len,
                           std::uint8_t flags, std::uint16_t manu, std::uint8_t tsn) {
    const auto a = bridge_addr_for(idx);
    return (g_cfg_cmd && a.ok)
        ? g_cfg_cmd(a.ieee, a.nwk, ep, cluster, cmd, payload,
                     payload_len, flags, manu, tsn)
        : false;
}

// ctx.wall_clock: the genTime attributes from the hub's clock and time zone (time_attrs.hpp); false until NTP set
// the clock.
// SNTP has set the hub clock (before it, time() counts from 1970 plus the uptime).
bool hub_clock_set() { return time(nullptr) > zhac_time::kEpoch2000; }

bool wall_clock_bridge(zhc::TimeAttrs& out) {
    const std::time_t now = time(nullptr);
    out = zhac_time::time_attrs(now);
    return now > zhac_time::kEpoch2000;
}

// Endpoint 0 (a Read step with kStepFlagEveryEndpoint: a meter's multiplier / divisor) goes to every endpoint
// that lists the cluster, as a bind / report row with endpoint 0.
bool configure_read_bridge(std::uint16_t idx, std::uint8_t ep,
                            std::uint16_t cluster,
                            const std::uint8_t* attr_ids_le,
                            std::uint8_t attr_count,
                            std::uint16_t manu_code) {
    const auto a = bridge_addr_for(idx);
    return g_cfg_read && a.ok &&
           on_row_endpoints(a.ieee, ep, cluster, [&](std::uint8_t e) {
               return g_cfg_read(a.ieee, a.nwk, e, cluster, attr_ids_le, attr_count, manu_code);
           });
}

bool configure_write_bridge(std::uint16_t idx, std::uint8_t ep,
                             std::uint16_t cluster, std::uint16_t attr,
                             std::uint8_t type, const std::uint8_t* value,
                             std::size_t len, std::uint16_t manu_code) {
    // The zhc library's ConfigureWriteFn carries the value length as
    // std::size_t, but a single ZCL attribute value is at most a few
    // bytes (the widest standard type is an 8-byte IEEE address / u64).
    // The bridge fn-ptr + radio transport take a uint8_t length, so clamp
    // here — guard against a malformed >255 spec rather than truncating
    // silently into a corrupt frame.
    if (len > 0xFF) return false;
    const auto a = bridge_addr_for(idx);
    return (g_cfg_write && a.ok)
        ? g_cfg_write(a.ieee, a.nwk, ep, cluster, attr, type, value,
                       static_cast<std::uint8_t>(len), manu_code)
        : false;
}

void configure_sleep_bridge(std::uint16_t wait_ms) {
    if (g_cfg_sleep) g_cfg_sleep(wait_ms);
}

// The text the platform kept for a key, for a converter that needs it: a setting
// the decoder needs while the device has not reported it since boot (security
// review 2026-11-03 F-04), and the brightness and state a light's encoder
// starts a fade from (the send path, on the caller's task). The platform reads
// only the shadow's leaf lock, which nothing that holds it calls out of.
bool state_text_bridge(std::uint16_t idx, const char* key, char* out, std::size_t cap) {
    const auto a = bridge_addr_for(idx);
    return g_state_text && a.ok && g_state_text(a.ieee, key, out, cap);
}

// What every context the hub builds carries -- decode, replay, write, configure, announce, a definition's poll --
// so no path misses one (W5-T2c review: the write path had no wall clock, and every time-dependent write, SWV-ZF2
// rain_delay and plans, was refused): the clock, the device's runtime store and timers, its slot and address, the
// kept state, the hub's wall clock (genTime attributes; false until NTP set it), and a log for the library's own
// warnings (a frame whose keys did not all fit, W6-T1: loud, not silent). Host test ctx_paths checks
// that each RuntimeContext in this file is filled here.
void lib_log(const char* line) { ESP_LOGW(TAG, "%s", line); }

void hub_ctx(zhc::RuntimeContext& ctx, std::uint16_t idx, std::uint16_t nwk) {
    ctx.now_ms       = &now_ms;
    ctx.log          = &lib_log;   // the library's own warnings: keys a frame lost (cap 32), keys left unsuffixed
    ctx.store        = &g_store;
    ctx.store_get    = &zhc::RuntimeStore<kMaxDevices>::get;
    ctx.timers       = &g_timer_scheduler;
    ctx.device_index = idx;
    ctx.device_nwk   = nwk;
    ctx.state_text   = g_state_text ? &state_text_bridge : nullptr;
    ctx.wall_clock   = &wall_clock_bridge;
}

// The context a configure walk (and a definition's poll callback) runs with: the platform's configure hooks, by
// device slot. The bridges address the device through its slot's cfg_nwk (latch_cfg_nwk first).
void configure_ctx(zhc::RuntimeContext& ctx, std::uint16_t idx, std::uint16_t nwk) {
    hub_ctx(ctx, idx, nwk);
    ctx.configure_bind   = g_cfg_bind   ? &configure_bind_bridge   : nullptr;
    ctx.configure_bind_to = g_cfg_bind_to ? &configure_bind_to_bridge : nullptr;
    ctx.configure_report = g_cfg_report ? &configure_report_bridge : nullptr;
    ctx.configure_cmd    = g_cfg_cmd    ? &configure_cmd_bridge    : nullptr;
    ctx.configure_read   = g_cfg_read   ? &configure_read_bridge   : nullptr;
    ctx.configure_write  = g_cfg_write  ? &configure_write_bridge  : nullptr;
    ctx.configure_sleep  = g_cfg_sleep  ? &configure_sleep_bridge  : nullptr;
}

// Latch this device's NWK into its own slot so the configure_* bridges resolve the right destination by
// device_index. No cross-call globals, no addr mutex -- a parallel configure/decode on a DIFFERENT device touches a
// different slot and cannot clobber this one. (def 3+4)
void latch_cfg_nwk(std::uint16_t idx, std::uint16_t nwk) {
    SlotsLock lock;
    if (idx < g_slot_count) g_slots[idx].cfg_nwk = nwk;
}

// ── Kept attribute values: a meter's multiplier / divisor (zhc::g_cluster_attr_store) ──
// The meter decoders keep every pair a device answers or reports and scale each reading by it, as z2m does from
// its database. The table holds them per device slot in RAM (attr_store.hpp Kept); the platform keeps each device's
// as a blob in flash (zhac_adapter_register_attr_blob). The decode path (the Zigbee stack task) only reads flash,
// once per device per boot; a changed device is written once, by the wake task's tick (attr_flush), so the radio
// task never waits on a flash write (D2 fix round 1, I2).
// kPerDevice (64) records for every device slot, 12 B each: 200 x 64 x 12 = 150 KB in PSRAM (W6-B3: the shared 1,024
// records filled with ~25 multi-endpoint meters; now no device takes another's room).
constexpr std::size_t kAttrBlobMax = zhac_attr::kPerDevice * zhac_attr::kRecBytes;   // one device's records
zhac_attr_blob_load_fn_t g_attr_load = nullptr;
zhac_attr_blob_save_fn_t g_attr_save = nullptr;
EXT_RAM_BSS_ATTR zhac_attr::Kept<kMaxDevices, zhac_attr::kPerDevice> g_kept;
EXT_RAM_BSS_ATTR std::uint8_t g_attr_blob[kAttrBlobMax];         // read back, under the lock (decode path)
EXT_RAM_BSS_ATTR std::uint8_t g_attr_flush_blob[kAttrBlobMax];   // written out, by the wake task only
SemaphoreHandle_t g_attr_mtx = xSemaphoreCreateMutex();

struct AttrLock {
    const bool ok;
    AttrLock() : ok(g_attr_mtx && xSemaphoreTake(g_attr_mtx, portMAX_DELAY) == pdTRUE) {}
    ~AttrLock() { if (ok) xSemaphoreGive(g_attr_mtx); }
};

std::uint32_t wake_now_ms();   // the wake task's clock (below)
// A meter whose pairs never reached flash (a restart before the tick, a refused write) reads them again this long
// after its first lookup found none: its configure is done and persisted, it does not run again (fix round 2, N2).
constexpr std::uint32_t kAttrRereadMs = 60u * 1000u;

// Under the lock: the device's kept values into the table, once per boot (again after flash could not be read).
void attr_load_locked(std::uint16_t idx, std::uint64_t ieee) {
    if (!g_kept.needs_load(idx)) return;
    const int n = g_attr_load ? g_attr_load(ieee, g_attr_blob, sizeof(g_attr_blob)) : 0;
    g_kept.loaded(idx, n >= 0, g_attr_blob, n > 0 ? std::min(static_cast<std::size_t>(n), sizeof(g_attr_blob)) : 0);
    // No meter pair kept (none at all, or only the applicationVersion record): read them again after the delay.
    if (n >= 0 && !g_kept.has(idx)) g_kept.note_missing(idx, wake_now_ms(), kAttrRereadMs);
}

bool attr_get_bridge(std::uint16_t idx, std::uint8_t ep, std::uint16_t cluster, std::uint16_t attr,
                     std::uint32_t* value) {
    const auto a = bridge_addr_for(idx);
    if (!a.ok) return false;
    AttrLock l;
    if (!l.ok) return false;
    attr_load_locked(idx, a.ieee);
    return g_kept.get(idx, ep, cluster, attr, value);
}

// RAM only: a change marks the device for the wake task's next tick.
void attr_save_bridge(std::uint16_t idx, std::uint8_t ep, std::uint16_t cluster, std::uint16_t attr,
                      std::uint32_t value) {
    const auto a = bridge_addr_for(idx);
    if (!a.ok) return;
    AttrLock l;
    if (!l.ok) return;
    attr_load_locked(idx, a.ieee);
    g_kept.put(idx, ep, cluster, attr, value);
}

// The device's Basic applicationVersion, kept with its meter pairs (genBasic 0x0001 on endpoint 0, the same blob in
// flash, so it outlives a restart), for definition matching (W6-B2 H6). -1 when the interview never read one.
int app_version_of(std::uint64_t ieee) {
    const std::uint16_t idx = resolve_device_index(ieee);
    if (idx == kInvalidDeviceIndex) return -1;
    std::uint32_t v = 0;
    return attr_get_bridge(idx, 0, 0x0000, 0x0001, &v) && v <= 255 ? static_cast<int>(v) : -1;
}

// The endpoints that list a cluster, for the configure walker's meter rows (one per endpoint, its own pair).
int attr_endpoints_bridge(std::uint16_t idx, std::uint16_t cluster, std::uint8_t* out, std::size_t cap) {
    const auto a = bridge_addr_for(idx);
    return a.ok && g_node_endpoints ? g_node_endpoints(a.ieee, cluster, out, cap) : -1;
}

// A configure Read of a meter's multiplier / divisor (haElectricalMeasurement 0x0200-0x0205, 0x0400-0x0401,
// 0x0600-0x0605; seMetering 0x0301-0x0302): what the hub reads again for a meter that has none kept.
bool is_pair_read(const zhc::ConfigStep& s) {
    if (s.op != zhc::ConfigStepOp::Read || !s.payload || s.payload_len < 2) return false;
    for (std::uint8_t i = 0; i + 1 < s.payload_len; i += 2) {
        const auto a = static_cast<std::uint16_t>(s.payload[i] | s.payload[i + 1] << 8);
        const bool pair = s.cluster_id == 0x0B04 ? (a >= 0x0200 && a <= 0x0205) || a == 0x0400 || a == 0x0401 ||
                                                       (a >= 0x0600 && a <= 0x0605)
                                                 : s.cluster_id == 0x0702 && (a == 0x0301 || a == 0x0302);
        if (!pair) return false;
    }
    return true;
}

// The device's definition when it is a registry one (static: never freed); null for none, the negative-match
// sentinel or a fallback-built one (an eviction may free those at any time; they read no pairs). Matched by
// pointer against the registry, never dereferenced before -- once per meter per boot, off the decode path.
const zhc::PreparedDefinition* registry_def_of(std::uint16_t idx) {
    const zhc::PreparedDefinition* def = nullptr;
    {
        SlotsLock lock;
        if (idx >= g_slot_count) return nullptr;
        def = g_slots[idx].cached_def;
    }
    if (!def || !g_merged_ready.load()) return nullptr;
    for (std::size_t i = 0; i < g_merged_count; ++i)
        if (g_merged[i] == def) return def;
    return nullptr;
}

// On the wake task's tick: one blob write per changed or removed device, outside the lock; a refused one is tried
// again at the next tick (fix round 2, N1). Then, one device a tick, the pair reads of a meter that has none kept.
void attr_flush() {
    bool full = false;
    // A device whose write flash refuses is due again at the next tick, after the others had theirs (D2 M1: it
    // no longer holds them back); one warning per tick for all of them, at most every ten minutes.
    std::uint16_t failed[8];
    std::size_t nfailed = 0;
    for (;;) {
        std::uint16_t idx = 0;
        std::size_t len = 0;
        {
            AttrLock l;
            if (!l.ok) return;
            full = g_kept.take_full() || full;
            if (!g_kept.take_dirty(&idx, g_attr_flush_blob, sizeof(g_attr_flush_blob), &len)) break;
        }
        const auto a = bridge_addr_for(idx);
        if (!a.ok || !g_attr_save) continue;
        if (!g_attr_save(a.ieee, g_attr_flush_blob, len)) {
            failed[nfailed++] = idx;
            if (nfailed == sizeof(failed) / sizeof(failed[0])) break;   // flash refuses them all: the rest waits too
            continue;
        }
        ESP_LOGI(TAG, "[attr] 0x%016llx: meter multiplier / divisor %s (%u values)",
                 static_cast<unsigned long long>(a.ieee), len ? "kept" : "dropped",
                 static_cast<unsigned>(len / zhac_attr::kRecBytes));
    }
    if (nfailed) {
        {
            AttrLock l;
            for (std::size_t i = 0; l.ok && i < nfailed; ++i) g_kept.mark_dirty(failed[i]);
        }
        static std::uint32_t s_warned_ms = 0;
        static bool          s_warned = false;
        if (!s_warned || wake_now_ms() - s_warned_ms >= 10u * 60u * 1000u) {
            s_warned = true;
            s_warned_ms = wake_now_ms();
            ESP_LOGW(TAG, "[attr] %u device(s): meter multiplier / divisor not written -- again at the next tick",
                     static_cast<unsigned>(nfailed));
        }
    }
    if (full) ESP_LOGW(TAG, "[attr] a meter keeps %u multiplier / divisor values at most: one not kept",
                       static_cast<unsigned>(zhac_attr::kPerDevice));

    // The next device due whose definition reads a pair: every device's blob is loaded once now (its
    // applicationVersion, W6-B2 H6), so most due ones are no meter -- passed over in the same tick, up to 32, rather
    // than one tick each ahead of the real meters (W6-B fix round 2, review m-2).
    std::uint16_t idx = 0;
    const zhc::PreparedDefinition* def = nullptr;
    for (int k = 0; k < 32 && !def; ++k) {
        bool due = false;
        {
            AttrLock l;
            due = l.ok && g_kept.take_reread(wake_now_ms(), &idx);
        }
        if (!due) break;
        const zhc::PreparedDefinition* d = registry_def_of(idx);
        for (std::uint8_t i = 0; d && d->config_steps && i < d->config_steps_count && !def; ++i)
            if (is_pair_read(d->config_steps[i])) def = d;
    }
    for (std::uint8_t i = 0; def && def->config_steps && i < def->config_steps_count; ++i) {
        const zhc::ConfigStep& s = def->config_steps[i];
        if (!is_pair_read(s)) continue;
        // As the configure walker sends it: endpoint 0 with kStepFlagEveryEndpoint = every endpoint with the cluster.
        const std::uint8_t ep = s.endpoint ? s.endpoint : ((s.flags & zhc::kStepFlagEveryEndpoint) ? 0 : 1);
        const bool sent = configure_read_bridge(idx, ep, s.cluster_id, s.payload,
                                                static_cast<std::uint8_t>(s.payload_len / 2), s.manu_code);
        // D2 M2: what happened to the one read of this boot (not read again if it did not leave).
        ESP_LOGI(TAG, "[attr] device %u: no meter multiplier / divisor kept -- %s (cluster 0x%04x)",
                 static_cast<unsigned>(idx), sent ? "read again" : "the read did not go out, none this boot",
                 static_cast<unsigned>(s.cluster_id));
    }
}

// A removed device's kept values go with it: from RAM now, from flash at the next tick (or now, when the device
// was not seen this boot; on the caller's task, device_cmd).
void attr_forget(std::uint64_t ieee) {
    std::uint16_t idx = kInvalidDeviceIndex;
    {
        SlotsLock lock;
        if (auto* s = find_slot_locked(ieee)) idx = s->idx;
    }
    if (idx < kMaxDevices) {
        AttrLock l;
        if (l.ok) g_kept.forget(idx);
        return;
    }
    if (g_attr_save) g_attr_save(ieee, nullptr, 0);
}

// One frame through the library's decoder, with what the matched definition lets it read: a manuSpecificTuya
// commandDataRequest the DEVICE sends (0xEF00 cmd 0x00, direction client to server; the M9Pro panel's own
// converter) is a Tuya DP frame only for a definition with `tuya_accepts_data_request`; for every other one
// command 0x00 stays a plain ZCL command (Task 20 / z2m fzLocal.TS0601_smart_thermostat_command).
bool decode_for_def(const zhc::PreparedDefinition& def, const zhc::InboundApsFrame& raw, zhc::DecodedMessage& msg) {
    return zhc::decode_frame(raw, {}, msg, def.tuya_accepts_data_request);
}

// Where the Tuya MCU dataQuery goes at configure, 0 for none: the endpoint a
// definition binds manuSpecificTuya on (endpoint 0 there means 1), else
// endpoint 1 when z2m queries the device at configure (tuyaBase
// queryOnConfigure, `tuya_query_on_configure`). z2m binds no 0xEF00, so the
// bind alone missed most of those (review 2026-12-08 I-2).
std::uint8_t tuya_query_endpoint(const zhc::PreparedDefinition& def) {
    for (std::uint8_t i = 0; i < def.bindings_count; ++i)
        if (def.bindings[i].cluster_id == 0xEF00) return def.bindings[i].endpoint ? def.bindings[i].endpoint : 1;
    return def.tuya_query_on_configure ? 1 : 0;
}
}  // namespace

extern "C" void zhac_adapter_register_state_text(zhac_state_text_fn_t fn) {
    g_state_text = fn;
}

extern "C" void zhac_adapter_register_attr_blob(zhac_attr_blob_load_fn_t load, zhac_attr_blob_save_fn_t save) {
    g_attr_load = load;
    g_attr_save = save;
    zhc::g_cluster_attr_store = zhc::ClusterAttrStore{&attr_get_bridge, &attr_save_bridge, &attr_endpoints_bridge};
}

extern "C" void zhac_adapter_register_node_refill(zhac_node_refill_fn_t fn) { zhc_fallback::set_refill(fn); }

extern "C" void zhac_adapter_register_node_endpoints(zhac_node_endpoints_fn_t fn) {
    g_node_endpoints = fn;
}

extern "C" void zhac_adapter_register_configure(
        zhac_configure_bind_fn_t   bind_fn,
        zhac_configure_report_fn_t report_fn) {
    g_cfg_bind   = bind_fn;
    g_cfg_report = report_fn;
}

extern "C" void zhac_adapter_register_configure_bind_to(zhac_configure_bind_to_fn_t bind_to) {
    g_cfg_bind_to = bind_to;
}

extern "C" void zhac_adapter_register_configure_ex(
        zhac_configure_cmd_fn_t   cmd_fn,
        zhac_configure_read_fn_t  read_fn,
        zhac_configure_sleep_fn_t sleep_fn) {
    g_cfg_cmd   = cmd_fn;
    g_cfg_read  = read_fn;
    g_cfg_sleep = sleep_fn;
}

extern "C" void zhac_adapter_register_configure_write(
        zhac_configure_write_fn_t write_fn) {
    g_cfg_write = write_fn;
}

extern "C" bool zhac_adapter_configure(uint64_t ieee, uint16_t nwk,
                                        const char* model_id,
                                        const char* manu_name) {
    const zhc::PreparedDefinition* def =
        resolve_definition(ieee, model_id, manu_name);
    if (!def) return false;
    const zhc::PreparedDefinition* supp =
        resolve_supplement(ieee, model_id, manu_name, def);

    const std::uint16_t idx = resolve_device_index(ieee);
    if (idx == kInvalidDeviceIndex) {
        ESP_LOGE(TAG, "[configure] no slot for ieee=0x%016llx (table full)",
                  static_cast<unsigned long long>(ieee));
        return false;
    }
    latch_cfg_nwk(idx, nwk);
    zhc::RuntimeContext ctx{};
    configure_ctx(ctx, idx, nwk);

    bool ok = zhc::run_configure(*def, ctx);
    if (supp) {
        const bool supp_ok = zhc::run_configure(*supp, ctx);
        ESP_LOGI(TAG, "[configure] supplement ieee=0x%016llx %s",
                  static_cast<unsigned long long>(ieee),
                  supp_ok ? "ok" : "partial");
        ok = ok || supp_ok;
    }

    // Tuya MCU bootstrap. z2m's tuya.modernExtend.tuyaBase fires
    // dataQuery (cluster 0xEF00, cmd 0x03, empty payload) on configure
    // and on device-announce so the device dumps all DPs. Without it,
    // many sleepy sensors (ZTH05 etc.) join, sit silent, and never
    // report. Which devices, on which endpoint: tuya_query_endpoint.
    if (g_cfg_cmd) {
        const std::uint8_t tuya_ep = tuya_query_endpoint(*def);
        if (tuya_ep) {
            (void)g_cfg_cmd(ieee, nwk, tuya_ep, 0xEF00,
                             0x03, nullptr, 0, 0, 0, 0);
            ESP_LOGI(TAG, "[configure] Tuya DATA_QUERY sent ieee=0x%016llx ep=%u",
                      static_cast<unsigned long long>(ieee), tuya_ep);
            // A battery valve answering the bind may doze off before it polls
            // for this query; ask again when it next transmits.
            wake_hold(ieee, "#query", true, tuya_ep, 0xEF00, nullptr, 0, 0, 0);
        }
    }

    return ok;
}

extern "C" void zhac_adapter_init(void) {
    merge_registries();
    ESP_LOGI(TAG,
             "zhc_adapter init — max_devices=%zu registry=%zu "
             "(see docs/PARITY_COVERAGE.md for per-vendor counts)",
             kMaxDevices, g_merged_count);

    // One-shot sanity: count how many def entries claim model "TS1002"
    // and print each so we can spot registry-order issues without
    // needing a host test.
    std::size_t ts1002_hits = 0;
    for (std::size_t i = 0; i < g_merged_count; ++i) {
        const zhc::PreparedDefinition* d = g_merged[i];
        if (!d || !d->zigbee_models) continue;
        for (std::uint8_t j = 0; j < d->zigbee_models_count; ++j) {
            if (d->zigbee_models[j] &&
                std::strcmp(d->zigbee_models[j], "TS1002") == 0) {
                ESP_LOGI(TAG, "  TS1002 def #%zu: %s/%s mfg_cnt=%u",
                         i,
                         d->vendor ? d->vendor : "?",
                         d->model  ? d->model  : "?",
                         d->manufacturer_names_count);
                ++ts1002_hits;
                break;
            }
        }
    }
    ESP_LOGI(TAG, "  TS1002 total matches in merged registry: %zu",
             ts1002_hits);
}

extern "C" bool zhac_adapter_has_def(uint64_t ieee,
                                      const char* model_id,
                                      const char* manufacturer_name) {
    if (!model_id || !model_id[0]) return false;
    if (find_definition(model_id, manufacturer_name) != nullptr) return true;
    if (ieee == 0) return false;
    return zhc_fallback::synth_definition(ieee, model_id, manufacturer_name)
            != nullptr;
}

// The device's support level and its static gaps (R4, D3): "a registry definition resolves" is the lookup the device
// page's exposes use (the kept applicationVersion included); everything else is zhc_fallback::classify's.
extern "C" zhac_support_t zhac_adapter_support(const ZapDevice* dev, zhac_support_gap_t gaps[ZHAC_SUPPORT_GAPS_MAX],
                                               size_t* n_gaps) {
    if (!n_gaps) return ZHAC_SUPPORT_UNKNOWN;
    if (!dev || !gaps) {
        *n_gaps = 0;
        return ZHAC_SUPPORT_UNKNOWN;
    }
    const bool registry_def = dev->model_id[0] != '\0' &&
        find_definition(dev->model_id, dev->manufacturer_name, app_version_of(dev->ieee_addr)) != nullptr;
    return zhc_fallback::classify(*dev, registry_def, gaps, n_gaps);
}

extern "C" uint8_t zhac_adapter_power_source_override(const char* model_id,
                                                       const char* manufacturer_name) {
    if (!model_id || !model_id[0]) return 0;
    const zhc::PreparedDefinition* def =
        find_definition(model_id, manufacturer_name);
    return def ? def->power_source_override : 0;
}

extern "C" uint8_t zhac_adapter_power_source_when_unknown(const char* model_id,
                                                          const char* manufacturer_name) {
    if (!model_id || !model_id[0]) return 0;
    const zhc::PreparedDefinition* def =
        find_definition(model_id, manufacturer_name);
    return def ? static_cast<uint8_t>(def->power_source_when_unknown) : 0;
}

extern "C" uint16_t zhac_adapter_occupancy_timeout_default(const char* model_id,
                                                            const char* manufacturer_name) {
    if (!model_id || !model_id[0]) return 0;
    const zhc::PreparedDefinition* def = find_definition(model_id, manufacturer_name);
    return def ? def->occupancy_timeout : 0;
}

extern "C" uint16_t zhac_adapter_vibration_timeout_default(const char* model_id,
                                                            const char* manufacturer_name) {
    if (!model_id || !model_id[0]) return 0;
    const zhc::PreparedDefinition* def = find_definition(model_id, manufacturer_name);
    return def ? def->vibration_timeout : 0;
}

extern "C" uint16_t zhac_adapter_running_reset_default(const char* model_id, const char* manufacturer_name) {
    if (!model_id || !model_id[0]) return 0;
    const zhc::PreparedDefinition* def = find_definition(model_id, manufacturer_name);
    std::uint16_t s = 0;
    for (std::uint8_t i = 0; def && i < def->from_zigbee_count; ++i)
        if (def->from_zigbee[i] && def->from_zigbee[i]->running_reset_s > s) s = def->from_zigbee[i]->running_reset_s;
    return s;
}

extern "C" void zhac_adapter_register_endpoint(uint64_t ieee,
                                                uint8_t  endpoint,
                                                uint16_t profile_id,
                                                uint16_t device_id,
                                                const uint16_t* in_clusters,
                                                size_t   n_in_clusters,
                                                const uint16_t* out_clusters,
                                                size_t   n_out_clusters) {
    zhc_fallback::register_endpoint(ieee, endpoint, profile_id, device_id,
                                     in_clusters, n_in_clusters,
                                     out_clusters, n_out_clusters);
    // New cluster data could promote a device from UNMATCHED to MATCHED
    // via synth; drop any cached def (including the negative-miss
    // sentinel) so the next try_decode re-runs resolution. Also drop the
    // supplement cache because the added clusters may change what the
    // supplement emits. This is the epoch-invariant pairing the fallback
    // header documents (rebuild trigger ⇔ cached_def invalidation).
    clear_cached_defs_for(ieee);
}

namespace { void held_forget(std::uint64_t ieee); }   // with the wake queue below

extern "C" void zhac_adapter_fallback_clear(uint64_t ieee) {
    held_forget(ieee);   // its settings waiting for a report (W6-H4 review M2)
    zhc_fallback::clear(ieee);
    clear_cached_defs_for(ieee);
    meter_forget(ieee);
    attr_forget(ieee);   // device removed (device_cmd): its meter pairs too
}

extern "C" int zhac_adapter_app_version(uint64_t ieee) { return ieee ? app_version_of(ieee) : -1; }

extern "C" void zhac_adapter_set_app_version(uint64_t ieee, int app_version) {
    if (!ieee || app_version < 0 || app_version > 255) return;
    const std::uint16_t idx = resolve_device_index(ieee);
    if (idx == kInvalidDeviceIndex) return;
    if (app_version_of(ieee) == app_version) return;
    attr_save_bridge(idx, 0, 0x0000, 0x0001, static_cast<std::uint32_t>(app_version));
    clear_cached_defs_for(ieee);   // the version may pick another definition
}

extern "C" void zhac_adapter_invalidate_def_cache(uint64_t ieee) {
    clear_cached_defs_for(ieee);
    meter_forget(ieee);   // identity may have changed: look the def up again
    // The synthesized fallback def is rebuilt on demand from cluster
    // data still cached in zhc_adapter_fallback; no extra clear needed
    // here unless the caller also wants the cluster data gone (use
    // zhac_adapter_fallback_clear for that).
}

namespace zhc_adapter_internal {

// Called by the fallback pool (which holds its own pool mutex) right
// before a victim slot's built-def storage is repurposed for a
// different device (LRU eviction) or dropped (clear). Walks every
// IeeeSlot and clears cached pointers that land inside the victim's
// storage range — without this, the evicted device's frames would
// silently keep decoding through storage that, after the next rebuild,
// describes the NEW device (cross-device state corruption).
//
// This walk runs UNDER g_pool_mtx and deliberately does NOT take
// s_slots_mtx — the lockless eviction path described in LOCK MODEL (top of
// file): append-only table + word-atomic pointer clears make it safe, and
// taking s_slots_mtx here would invert the lock order. Two residual races,
// both handled:
// (a) BENIGN — a decode on another core re-reads a pointer we are
// about to clear and dispatches one last frame against the still-
// intact OLD bytes, bounded by the fallback's A/B buffer keeping the
// victim's published half byte-stable for one more generation.
// (b) NOT benign if left open — a decode that resolved the victim's def
// just before the eviction took the pool mutex could re-cache it just
// after this walk. Such a stale entry would survive the repurposed
// slot's FIRST rebuild (which writes the other half), but the slot's
// SECOND rebuild rewrites the very bytes it points at — the old device's
// frames would then decode through the NEW device's def. The decode-miss
// path therefore re-validates every cache fill against the pool under its
// mutex (zhc_fallback::owns) and drops the fill if the slot no longer
// belongs to that ieee, closing (b).
void invalidate_cached_defs_in(const void* begin, const void* end) {
    const auto lo = reinterpret_cast<std::uintptr_t>(begin);
    const auto hi = reinterpret_cast<std::uintptr_t>(end);
    for (std::size_t i = 0; i < g_slot_count; ++i) {
        auto& s = g_slots[i];
        const auto d = reinterpret_cast<std::uintptr_t>(s.cached_def);
        if (d >= lo && d < hi) s.cached_def = nullptr;
        const auto p = reinterpret_cast<std::uintptr_t>(s.cached_supplement);
        if (p >= lo && p < hi) s.cached_supplement = nullptr;
    }
}

}  // namespace zhc_adapter_internal

extern "C" bool zhac_adapter_resolve_labels(const char* model_id,
                                              const char* manufacturer_name,
                                              char* vendor_out, size_t vendor_cap,
                                              char* model_out,  size_t model_cap,
                                              uint64_t ieee) {
    if (!model_id || !model_id[0]) return false;
    // The definition the device decodes with: resolve_definition's registry lookup, with the kept applicationVersion
    // (-1 for no device or none kept), never the cluster-based fallback (a fallback has no friendly labels).
    const zhc::PreparedDefinition* def =
        find_definition(model_id, manufacturer_name, ieee ? app_version_of(ieee) : -1);
    if (!def) return false;
    if (vendor_out && vendor_cap > 0) {
        const char* v = def->vendor ? def->vendor : "";
        std::strncpy(vendor_out, v, vendor_cap - 1);
        vendor_out[vendor_cap - 1] = '\0';
    }
    if (model_out && model_cap > 0) {
        const char* m = def->model ? def->model : "";
        std::strncpy(model_out, m, model_cap - 1);
        model_out[model_cap - 1] = '\0';
    }
    return true;
}

// Serialize the matching device's `exposes` as a compact JSON array.
// Returns bytes written (excluding NUL) or 0 on miss / buffer
// overflow. Used by `hap_json_encode_device_info` to surface
// `exposes` on the wire so the UI can drive read-only / writable /
// enum classification from the library, not a hardcoded allowlist.
static zhac_local_exposes_fn s_local_exposes = nullptr;
extern "C" void zhac_adapter_set_local_exposes_fn(zhac_local_exposes_fn fn) { s_local_exposes = fn; }

// The definition's Tuya datapoint map, or null.
static const zhc::tuya::TuyaDatapointMap* dp_map_of(const zhc::PreparedDefinition* def) {
    for (std::uint8_t i = 0; def && i < def->from_zigbee_count; i++) {
        const zhc::FzConverter* fz = def->from_zigbee[i];
        if (fz && fz->family == zhc::FrameFamily::TuyaDp && fz->user_config &&
            fz->fn.tuya_fn == &zhc::tuya::fz_tuya_datapoints)
            return static_cast<const zhc::tuya::TuyaDatapointMap*>(fz->user_config);
    }
    return nullptr;
}

// A Tuya datapoint-map definition without an expose table: derive one from the map. The names point into
// `labels`, so keep both buffers while reading `out`. 0 = no map; ZHAC_ADAPTER_NO_MEMORY = no memory for the two
// blocks: then a caller gives no list rather than one without the map's rows (C8 review R5).
static std::size_t synth_tuya_exposes(const zhc::PreparedDefinition* def, std::unique_ptr<zhc::Expose[]>& out,
                                      std::unique_ptr<const char*[]>& labels) {
    const zhc::tuya::TuyaDatapointMap* map = dp_map_of(def);
    if (!map) return 0;
    constexpr std::size_t kMaxSynth = 64, kMaxLabels = 192;
    out.reset(new (std::nothrow) zhc::Expose[kMaxSynth]);
    labels.reset(new (std::nothrow) const char*[kMaxLabels]);
    if (!out || !labels) {
        ESP_LOGW(TAG, "%s / %s: no memory for the datapoint exposes", def->model ? def->model : "?",
                 def->vendor ? def->vendor : "?");
        return ZHAC_ADAPTER_NO_MEMORY;
    }
    return zhc::tuya::exposes_from_dp_map(*map, out.get(), kMaxSynth, labels.get(), kMaxLabels);
}

extern "C" size_t zhac_adapter_build_exposes_json(uint64_t ieee,
                                                    const char* model_id,
                                                    const char* manufacturer_name,
                                                    char* buf, size_t cap) {
    if (!buf || cap < 3) return 0;
    if (s_local_exposes && ieee)
        if (const size_t n = s_local_exposes(ieee, buf, cap)) return n;
    const zhc::PreparedDefinition* def =
        resolve_definition(ieee, model_id, manufacturer_name);
    const zhc::PreparedDefinition* supp =
        resolve_supplement(ieee, model_id, manufacturer_name, def);
    const bool have_primary    = def  && def->exposes  && def->exposes_count > 0;
    const bool have_supplement = supp && supp->exposes && supp->exposes_count > 0;
    // Generated Tuya definitions ship a datapoint map and no expose table;
    // derive one so the web UI and Home Assistant see the device — also when
    // a supplement fills in a cluster next to it (review 2026-12-08 M-1).
    std::unique_ptr<zhc::Expose[]> synth;
    std::unique_ptr<const char*[]> synth_labels;
    std::size_t synth_n = 0;
    if (!have_primary) {
        synth_n = synth_tuya_exposes(def, synth, synth_labels);
        if (synth_n == ZHAC_ADAPTER_NO_MEMORY) return 0;   // none rather than the supplement's alone
        if (!synth_n && !have_supplement) {
            // Still emit a valid empty array so the UI has a consistent
            // shape (`[]`) instead of `undefined`.
            if (cap < 3) return 0;
            buf[0] = '['; buf[1] = ']'; buf[2] = '\0';
            return 2;
        }
    }
    auto type_str = [](zhc::ExposeType t) -> const char* {
        switch (t) {
            case zhc::ExposeType::Numeric: return "numeric";
            case zhc::ExposeType::Enum:    return "enum";
            case zhc::ExposeType::Binary:  return "binary";
            case zhc::ExposeType::String:  return "text";
        }
        return "?";
    };
    // z2m access bitmask: bit0=STATE (publishes), bit1=SET (writable),
    // bit2=GET (explicit read). Mirror the three Access enum cases:
    auto access_bits = [](zhc::Access a) -> unsigned {
        switch (a) {
            case zhc::Access::State:    return 0b001;
            case zhc::Access::Set:      return 0b010;
            case zhc::Access::StateSet: return 0b011;
        }
        return 0;
    };
    size_t pos = 0;
    auto write = [&](const char* s) {
        while (*s && pos + 1 < cap) buf[pos++] = *s++;
    };
    auto write_quoted = [&](const char* s) {
        if (pos + 1 >= cap) return;
        buf[pos++] = '"';
        for (const char* p = s; *p && pos + 2 < cap; p++) {
            unsigned char c = (unsigned char)*p;
            if (c == '"' || c == '\\') { if (pos + 3 >= cap) break; buf[pos++] = '\\'; buf[pos++] = (char)c; }
            else if (c < 0x20)          { /* drop control chars */ }
            else                         { buf[pos++] = (char)c; }
        }
        if (pos + 1 < cap) buf[pos++] = '"';
    };
    auto write_num = [&](unsigned n) {
        char tmp[8];
        int w = snprintf(tmp, sizeof(tmp), "%u", n);
        if (w > 0) write(tmp);
    };
    auto write_int = [&](std::int32_t n) {   // signed — numeric bounds may be negative
        char tmp[12];
        int w = snprintf(tmp, sizeof(tmp), "%d", static_cast<int>(n));
        if (w > 0) write(tmp);
    };
    // A bound or step stored in units of 10^-d (Expose::value_decimals, W6-H H2) as z2m writes the number:
    // -25 with 1 -> -2.5, 35995 -> 3599.5, 1 -> 0.1, 100 -> 10. Integer digits only, no float rounding.
    auto write_scaled = [&](std::int32_t n, std::uint8_t d) {
        if (d == 0 || d > 9) { write_int(n); return; }
        const std::int64_t v = n;
        const std::uint64_t m = static_cast<std::uint64_t>(v < 0 ? -v : v);
        std::uint64_t p = 1;
        for (std::uint8_t k = 0; k < d; ++k) p *= 10;
        std::uint64_t frac = m % p;
        unsigned digits = d;
        while (frac && frac % 10 == 0) { frac /= 10; --digits; }
        char tmp[32];
        int w = frac ? snprintf(tmp, sizeof(tmp), "%s%llu.%0*llu", v < 0 ? "-" : "", static_cast<unsigned long long>(m / p),
                                static_cast<int>(digits), static_cast<unsigned long long>(frac))
                     : snprintf(tmp, sizeof(tmp), "%s%llu", v < 0 && m / p ? "-" : "", static_cast<unsigned long long>(m / p));
        if (w > 0) write(tmp);
    };

    auto category_str = [](zhc::ExposeCategory c) -> const char* {
        switch (c) {
            case zhc::ExposeCategory::State:      return nullptr;   // default, omit
            case zhc::ExposeCategory::Config:     return "config";
            case zhc::ExposeCategory::Diagnostic: return "diagnostic";
        }
        return nullptr;
    };

    size_t emitted = 0;
    auto emit_one = [&](const zhc::Expose& e) {
        if (emitted++) write(",");
        write("{\"name\":");
        write_quoted(e.name ? e.name : "");
        write(",\"type\":");
        write_quoted(type_str(e.type));
        write(",\"access\":");
        write_num(access_bits(e.access));
        if (e.unit && e.unit[0]) {
            write(",\"unit\":");
            write_quoted(e.unit);
        }
        if (const char* cat = category_str(e.category)) {
            write(",\"category\":");
            write_quoted(cat);
        }
        // z2m's help text, only on String exposes (schedule / free-text keys): the web UI shows it beside a
        // plain text field. ponytail: other types keep the JSON short; widen if the UI ever wants all of them.
        if (e.type == zhc::ExposeType::String && e.description && e.description[0]) {
            write(",\"description\":");
            write_quoted(e.description);
        }
        if (e.enum_values && e.enum_count > 0) {
            write(",\"values\":[");
            for (std::size_t j = 0; j < e.enum_count; j++) {   // 16-bit count (W6-T1): an 8-bit index never ends
                if (j) write(",");
                write_quoted(e.enum_values[j] ? e.enum_values[j] : "");
            }
            write("]");
        }
        // Numeric bounds (UI slider scaling). Prefer the def's explicit bounds; else fill the
        // standard attrs (brightness/color_temp/position/…) from the central range table so a
        // slider scales correctly without per-def edits. Emitted as z2m's value_min/value_max.
        if (e.type == zhc::ExposeType::Numeric) {
            std::int32_t lo = e.value_min, hi = e.value_max, st = e.value_step;
            std::uint8_t dec = e.value_decimals;   // the name table's defaults are whole numbers
            if (hi <= lo) { zhc::default_numeric_range(e.name, lo, hi, st); dec = 0; }
            if (hi > lo) {
                write(",\"value_min\":"); write_scaled(lo, dec);
                write(",\"value_max\":"); write_scaled(hi, dec);
                if (st > 0) { write(",\"value_step\":"); write_scaled(st, dec); }
            }
        }
        write("}");
    };
    auto already_emitted_name = [&](const char* name,
                                     const zhc::PreparedDefinition* earlier) -> bool {
        if (!earlier || !earlier->exposes || !name) return false;
        for (std::size_t i = 0; i < earlier->exposes_count; i++) {
            const char* n = earlier->exposes[i].name;
            if (n && std::strcmp(n, name) == 0) return true;
        }
        return false;
    };

    write("[");
    if (have_primary) {
        for (std::size_t i = 0; i < def->exposes_count; i++) {
            emit_one(def->exposes[i]);
        }
    }
    for (std::size_t i = 0; i < synth_n; i++) emit_one(synth[i]);
    auto synthesized = [&](const char* name) {
        for (std::size_t i = 0; name && i < synth_n; i++)
            if (synth[i].name && std::strcmp(synth[i].name, name) == 0) return true;
        return false;
    };
    if (have_supplement) {
        // Drop names already emitted by the primary def (or its datapoint
        // map) so the UI doesn't show duplicate "state"/"battery"/etc. rows
        // when a DIY fork extends a registry-matched device.
        for (std::size_t i = 0; i < supp->exposes_count; i++) {
            const auto& e = supp->exposes[i];
            if (already_emitted_name(e.name, def) || synthesized(e.name)) continue;
            emit_one(e);
        }
    }
    // Colour lights publish `color_hex` (kFzColor) and take it (kTzColor);
    // the UIs' colour pickers key on this row. Definitions never list it.
    if (def && !already_emitted_name("color_hex", def) &&
        !already_emitted_name("color_hex", supp)) {
        const zhc::generic::ColorHexSupport hex = zhc::generic::color_hex_support(*def);
        if (hex.read) {
            if (emitted++) write(",");
            write("{\"name\":\"color_hex\",\"type\":\"color\",\"access\":");
            write_num(hex.write ? 0b011u : 0b001u);
            write("}");
        }
    }
    write("]");
    if (pos + 1 >= cap) return 0;   // truncated
    buf[pos] = '\0';
    return pos;
}

// Written into a PSRAM buffer at the safety limit, then shrunk to the list: one pass, and the hub-local devices'
// writers (zhac_local_exposes_fn) need no size query. ponytail: a transient 64 KB PSRAM block per call; a size
// query first (buf = nullptr) if that ever shows in the heap.
extern "C" char* zhac_adapter_exposes_json(uint64_t ieee, const char* model_id, const char* manufacturer_name,
                                           size_t* len) {
    char* buf = static_cast<char*>(heap_caps_malloc(ZHAC_EXPOSES_JSON_MAX, MALLOC_CAP_SPIRAM));
    const size_t n = buf ? zhac_adapter_build_exposes_json(ieee, model_id, manufacturer_name, buf, ZHAC_EXPOSES_JSON_MAX)
                         : 0;
    if (len) *len = n;
    if (!n) {
        if (buf) ESP_LOGW(TAG, "%s / %s: exposes not given (past %u B, or no memory)", model_id ? model_id : "?",
                          manufacturer_name ? manufacturer_name : "?", ZHAC_EXPOSES_JSON_MAX);
        else     ESP_LOGW(TAG, "%s / %s: no memory for the exposes", model_id ? model_id : "?",
                          manufacturer_name ? manufacturer_name : "?");
        heap_caps_free(buf);
        return nullptr;
    }
    // Shrinking stays in place; should it not, the whole block is still a valid answer.
    if (char* fit = static_cast<char*>(heap_caps_realloc(buf, n + 1, MALLOC_CAP_SPIRAM))) buf = fit;
    return buf;
}

// The on/off gangs of a device (onoff_gangs.hpp): the same definition, supplement and Tuya datapoint
// synthesis as the exposes above, so the keys here are rows of that list. Hub I/O and the other local
// devices have no definition and no gangs (their outputs are pins, not state_*).
extern "C" size_t zhac_adapter_onoff_gangs(uint64_t ieee, const char* model_id, const char* manufacturer_name,
                                           char (*out)[ATTR_KEY_MAX], size_t max) {
    if (!out || !max) return 0;
    const zhc::PreparedDefinition* def = resolve_definition(ieee, model_id, manufacturer_name);
    if (!def) return 0;
    const zhc::PreparedDefinition* supp = resolve_supplement(ieee, model_id, manufacturer_name, def);
    const bool have_primary    = def->exposes && def->exposes_count > 0;
    const bool have_supplement = supp && supp->exposes && supp->exposes_count > 0;
    std::unique_ptr<zhc::Expose[]> synth;
    std::unique_ptr<const char*[]> synth_labels;
    const std::size_t synth_n = have_primary ? 0 : synth_tuya_exposes(def, synth, synth_labels);
    if (synth_n == ZHAC_ADAPTER_NO_MEMORY) return ZHAC_ADAPTER_NO_MEMORY;
    // The labels route a command to its endpoint (zhac_adapter_send_*), whichever list the row came from.
    const zhc::EndpointLabel* labels = def->endpoint_map;
    const std::size_t label_n = labels ? def->endpoint_map_count : 0;
    std::size_t n = 0;
    if (have_primary)
        n = zhac_gangs::append_onoff_gangs(def->exposes, def->exposes_count, labels, label_n, out, n, max);
    n = zhac_gangs::append_onoff_gangs(synth.get(), synth_n, labels, label_n, out, n, max);
    if (have_supplement)
        n = zhac_gangs::append_onoff_gangs(supp->exposes, supp->exposes_count, labels, label_n, out, n, max);
    return n;
}

// Last unsolicited mcuSyncTime per forceTimeUpdates device (tuya_mcu.hpp). Touched only from decode_frame, which
// runs on the one Zigbee rx task (zigbee_mgr), so it needs no lock.
static tuya_mcu::TimePushGate g_time_push;

// The decode path's stack (W6-T1 review I3: 32 keys per frame put ~640 B more on it). The high-water mark of each task
// that decodes (TaskZigbee on the wired backend, the wake task's replays), logged when it drops 64 B below that task's
// last line, so a console shows how close the deepest frame came. Sampled every 32nd frame: the look walks the unused
// stack (fix round 1, review M7). ponytail: 4 tasks tracked, a fifth decoding task is not logged.
static void note_decode_stack() {
    static std::atomic<std::uint32_t> s_frames{0};
    if ((s_frames.fetch_add(1) & 31u) != 0) return;
    struct Seen { TaskHandle_t task; unsigned logged; };
    static Seen s_seen[4] = {};
    const TaskHandle_t me = xTaskGetCurrentTaskHandle();
    Seen* e = nullptr;
    for (Seen& x : s_seen) if (x.task == me || (!e && !x.task)) { e = &x; if (x.task == me) break; }
    if (!e) return;
    if (!e->task) { e->task = me; e->logged = ~0u; }
    const unsigned free_b = static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t));
    if (free_b + 64 > e->logged) return;
    e->logged = free_b;
    ESP_LOGI(TAG, "[stack] %s: %u B of stack never used (decode path, lowest so far)", pcTaskGetName(nullptr), free_b);
}

static bool decode_frame(uint64_t ieee,
                         const char* model_id,
                         const char* manufacturer_name,
                         uint16_t group_id,
                         uint16_t cluster_id,
                         uint8_t src_endpoint,
                         uint8_t linkquality,
                         const uint8_t* zcl,
                         size_t zcl_len,
                         bool publish = true) {
    _METRIC_TIMER_SCOPE(METRIC_ZHC_DECODE);
    _METRIC_COUNTER_INC(METRIC_ZB_RX_FRAMES_TOTAL, 1);
    note_decode_stack();   // the deepest earlier frame, as the watermark keeps it (every 32nd frame)

    // Fast path: per-ieee def cache (snapshotted under s_slots_mtx so the
    // radio task never dereferences g_slots without the lock). Fills on
    // first frame per device from find_definition (which walks 5500+
    // entries); subsequent frames dereference the cached pointer directly.
    // See `zhac_adapter_invalidate_def_cache` for the eviction path.
    SlotSnapshot snap = snapshot_slot(ieee);
    const zhc::PreparedDefinition* def  = snap.present ? snap.cached_def : nullptr;
    const zhc::PreparedDefinition* supp = snap.present ? snap.cached_supplement : nullptr;

    // Negative-miss cache (def 5): a device we resolved and that matched
    // NOTHING is tagged with kMissSentinel so its frames don't re-walk the
    // 5500-def registry (and re-log) every time. Cleared on register_
    // endpoint / fallback_clear / invalidate_def_cache, so a device that
    // later gains cluster data and matches via synth is NOT masked.
    if (def == kMissSentinel) {
        _METRIC_COUNTER_INC(METRIC_ADAPTER_CACHE_HIT, 1);
        _METRIC_COUNTER_INC(METRIC_ZHC_UNHANDLED_TOTAL, 1);
        return false;
    }

    if (def) {
        _METRIC_COUNTER_INC(METRIC_ADAPTER_CACHE_HIT, 1);
    } else {
        _METRIC_COUNTER_INC(METRIC_ADAPTER_CACHE_MISS, 1);
        def  = resolve_definition(ieee, model_id, manufacturer_name);
        supp = resolve_supplement(ieee, model_id, manufacturer_name, def);
        // Demoted to DEBUG (def 5): this fired at INFO on EVERY frame of an
        // unmatched device on the radio task. With the miss cache below it
        // now logs at most once per device until invalidation, and the
        // routine resolve detail is debug-level.
        ESP_LOGD(TAG,
                 "[zhc-lib] def resolve ieee=0x%016llx model='%s' mfg='%s' "
                 "-> %s/%s%s (reg=%zu, cached)",
                 static_cast<unsigned long long>(ieee),
                 model_id        ? model_id        : "(null)",
                 manufacturer_name ? manufacturer_name : "(null)",
                 def && def->vendor ? def->vendor : "-",
                 def && def->model  ? def->model  : "-",
                 supp ? " +fallback" : "",
                 g_merged_count);
        if (!snap.present) {
            (void)resolve_device_index(ieee);
            snap = snapshot_slot(ieee);
        }
        if (snap.present && def) {
            store_cached_defs(ieee, def, supp);
            // Race (b) closure (see invalidate_cached_defs_in): the
            // resolve above ran without the fallback pool mutex, so a
            // pool-backed def may belong to a slot that was evicted /
            // cleared / repurposed between resolve and the stores —
            // and the invalidation walk may have run BEFORE the stores
            // landed, missing them. Store first, then re-validate
            // ownership under the pool mutex: either the walk saw the
            // entries and cleared them, or owns() sees the slot moved
            // on and we drop the fill here. Either way no stale pool
            // pointer persists. MISS path only — the cached-hit fast
            // path above never takes the pool lock. The local def/supp
            // still dispatch this one frame below, against bytes the
            // A/B buffer keeps frozen for one generation (same shape
            // as benign race (a)).
            if (!zhc_fallback::owns(ieee, def) ||
                !zhc_fallback::owns(ieee, supp)) {
                store_cached_defs(ieee, nullptr, nullptr);
            }
        } else if (snap.present && !def) {
            // Resolved, no match → tag the slot so we don't re-walk every
            // frame. kMissSentinel is never dereferenced (guard above).
            store_cached_defs(ieee, kMissSentinel, nullptr);
        }
    }

    if (!def) {
        _METRIC_COUNTER_INC(METRIC_ZHC_UNHANDLED_TOTAL, 1);
        return false;           // device not yet ported — skip silently
    }
    // Slot-table overflow (def 1): we have a def but no slot (table full at
    // ZAP_MAX_DEVICES). FAIL the decode rather than dispatch with an
    // invalid device_index — never alias onto slot 0 and corrupt another
    // device's converter state. resolve_device_index already logged once.
    if (!snap.present || snap.idx == kInvalidDeviceIndex) {
        _METRIC_COUNTER_INC(METRIC_ZHC_UNHANDLED_TOTAL, 1);
        return false;
    }
    if (!zcl || zcl_len == 0) return false;

    zhc::InboundApsFrame raw{};
    raw.cluster_id   = cluster_id;
    raw.src_addr     = 0;
    raw.group_id     = group_id;     // 0 for unicasts; non-0 for groupcasts
    raw.src_endpoint = src_endpoint;
    raw.dst_endpoint = 1;
    raw.linkquality  = linkquality;
    raw.data         = std::span<const std::uint8_t>(zcl, zcl_len);

    zhc::DecodedMessage msg{};
    if (!decode_for_def(*def, raw, msg)) {
        ESP_LOGW(TAG, "[zhc-lib] 0x%016llx decode_frame failed cluster=0x%04x",
                 static_cast<unsigned long long>(ieee), cluster_id);
        return false;
    }
    // CODEX M-01: keep the decoder's classification as the single source of
    // truth. decode_frame() already set msg.cluster via the manufacturer-aware
    // cluster_name(id, mfg_code, mfg_specific). The previous
    // `msg.cluster = cluster_id_to_name(cluster_id)` overwrote it with the
    // id-only label — erasing manufacturer-specific resolution and mislabelling
    // colliding ids so the wrong converter (or none) claimed the frame.

    // If this is a Tuya DP-stream frame, parse the on-wire record list
    // so the definition's TuyaDp-family converters see real DPs.
    zhc::TuyaDpRecord dp_scratch[16];
    std::size_t dp_count = 0;
    std::span<const zhc::TuyaDpRecord> dp_span{};
    if (msg.family == zhc::FrameFamily::TuyaDp) {
        zhc::ZclHeader hdr{}; std::size_t hlen = 0;
        if (zhc::parse_zcl_header(raw.data, hdr, hlen) &&
            raw.data.size() >= hlen + 2) {
            const auto body = raw.data.subspan(hlen + 2);  // skip seq
            zhc::parse_tuya_dp_stream(body,
                std::span<zhc::TuyaDpRecord>(dp_scratch,
                    sizeof(dp_scratch) / sizeof(dp_scratch[0])),
                dp_count);
            dp_span = std::span<const zhc::TuyaDpRecord>(dp_scratch, dp_count);
        }
    }

    zhc::RuntimeContext ctx{};
    hub_ctx(ctx, snap.idx, snap.cfg_nwk);
    // Per-call addressing (def 3+4) — NO mutex on the RX path. Some fz
    // converters (Zosung IR runtime, Tuya MCU sync-time) emit ZCL commands
    // back to the device while handling an inbound frame, via the reused
    // configure_* hooks (a generic "send a ZCL frame" interface). Those
    // bridges resolve the destination from g_slots[device_index] — the
    // slot this very frame's ieee owns — so there is NOTHING shared with a
    // parallel configure to protect. ctx.device_nwk (used directly by the
    // Tuya kick below + the library's Callback op) comes from the same
    // slot, latched by zhac_adapter_set_runtime_addr before this call.
    // This removes the old g_cfg_addr_mtx that the RX task blocked on
    // portMAX_DELAY across multi-second configure Wait steps (the stall +
    // deadlock this fix targets).
    ctx.configure_bind   = g_cfg_bind   ? &configure_bind_bridge   : nullptr;
    ctx.configure_bind_to = g_cfg_bind_to ? &configure_bind_to_bridge : nullptr;
    ctx.configure_report = g_cfg_report ? &configure_report_bridge : nullptr;
    ctx.configure_cmd    = g_cfg_cmd    ? &configure_cmd_bridge    : nullptr;
    ctx.configure_read   = g_cfg_read   ? &configure_read_bridge   : nullptr;
    ctx.configure_write  = g_cfg_write  ? &configure_write_bridge  : nullptr;

    auto result = zhc::dispatch_from_zigbee(msg, dp_span, *def, raw, ctx);

    // If the primary (registry) def didn't claim the frame but we've
    // built a supplementary fallback for extra clusters (e.g. a DIY
    // fork that added temp/humidity to a vanilla range extender), try
    // the fallback def against the same frame. Keeps the registry
    // match authoritative while covering z2m-unknown clusters.
    if (!result.any_matched && supp && publish) {
        result = zhc::dispatch_from_zigbee(msg, dp_span, *supp, raw, ctx);
        if (result.any_matched) {
            log_payload(ieee, *supp, result, cluster_id, &msg, zcl, zcl_len);
            fire_shadow_updates(ieee, result);
            wake_seen(ieee, ctx.device_nwk, &result);
            return true;
        }
    }

    // Tuya MCU requests (cluster 0xEF00), answered as z2m's tuyaBase does
    // (tuya_mcu.hpp): the time (cmd 0x24), which TRVs run their weekly
    // schedule on and LCD sensors display, and the gateway connection status
    // (cmd 0x25), which an LCD sensor shows as "connection lost" while it goes
    // unanswered. The epoch comes from the def, or from z2m's timeStart
    // fingerprints for the generated defs that never carried it. A device z2m
    // marks forceTimeUpdates (bad clock) is also pushed the time unasked, with
    // any other frame it sends, at most once an hour.
    if (cluster_id == 0xEF00 && g_cfg_cmd) {
        const bool sync_req = msg.command_id == 0x24;
        const std::time_t wall = time(nullptr);
        const std::uint32_t uptime_ms = now_ms();
        const std::uint8_t ts = sync_req ? zhc::tuya::time_start(*def, manufacturer_name, model_id) : 0;
        // Only the devices z2m flags forceTimeUpdates use a gate slot; the other Tuya devices (every TRV and LCD
        // sensor asking for the time) must not crowd them out of the 16.
        const bool forced_dev = zhc::tuya::force_time_updates(*def, manufacturer_name, model_id);
        auto send_mcu = [&](std::uint8_t cmd, const std::uint8_t* body, std::size_t len, std::uint8_t epoch,
                            const char* how) {
            const bool sent = g_cfg_cmd(ieee, ctx.device_nwk, src_endpoint, 0xEF00, cmd, body,
                                        static_cast<std::uint8_t>(len),
                                        zhc::kStepFlagDisableDefaultResponse, 0, 0);
            auto be32 = [body](int i) {
                return static_cast<unsigned long>(body[i]) << 24 | body[i + 1] << 16 | body[i + 2] << 8 | body[i + 3];
            };
            if (cmd == 0x24) {
                ESP_LOGI(TAG, "[zhc-lib] mcuSyncTime%s ieee=0x%016llx epoch=%s utc=%lu local=%lu%s", how,
                         static_cast<unsigned long long>(ieee), epoch == 2 ? "2000" : "1970",
                         be32(2), be32(6), sent ? "" : " SEND FAILED");
            } else {
                ESP_LOGI(TAG, "[zhc-lib] mcuGatewayConnectionStatus ieee=0x%016llx: connected%s",
                         static_cast<unsigned long long>(ieee), sent ? "" : " SEND FAILED");
            }
        };
        std::uint8_t p[10];
        std::size_t n = 0;
        const std::uint8_t cmd = tuya_mcu::reply(zcl, zcl_len, ts, wall, p, n);
        if (cmd) {
            send_mcu(cmd, p, n, ts, "");
            // The answer is this hour's time: no forced push right behind it.
            if (cmd == 0x24 && forced_dev) (void)g_time_push.take(ieee, uptime_ms);
        } else if (sync_req && ts) {
            ESP_LOGW(TAG, "[zhc-lib] mcuSyncTime ieee=0x%016llx: clock not synced, not answered",
                     static_cast<unsigned long long>(ieee));
        }
        if (!sync_req && forced_dev) {
            const std::uint8_t fts = zhc::tuya::time_start(*def, manufacturer_name, model_id);
            std::uint8_t fp[10];
            if (tuya_mcu::forced_push_due(g_time_push, ieee, fts, wall, uptime_ms)) {
                const std::size_t fn = tuya_mcu::sync_frame(fts, wall, fp);
                if (fn) send_mcu(0x24, fp, fn, fts, " (forced)");
            }
        }
    }

    // Tuya MCU bootstrap kick: when an unmatched mcuVersionResponse
    // arrives (cluster 0xEF00 cmd 0x11), z2m's tuya.modernExtend
    // `respondToMcuVersionResponse` answers with a dataQuery so the
    // device transitions out of handshake into active DP reporting.
    // Without this many sleepy Tuya sensors (ZTH05 etc.) join, send
    // their version banner, and then go silent forever.
    if (!result.any_matched && cluster_id == 0xEF00 &&
        msg.family == zhc::FrameFamily::Zcl &&
        msg.command_id == 0x11 && g_cfg_cmd) {
        (void)g_cfg_cmd(ieee, ctx.device_nwk, 1, 0xEF00, 0x03, nullptr, 0, 0, 0, 0);
        ESP_LOGI(TAG, "[zhc-lib] mcuVersionResp seen ieee=0x%016llx — sent dataQuery",
                 static_cast<unsigned long long>(ieee));
    }

    // A retry's replay (zhac_adapter_replay): its replies went out above; its state was published the first time.
    if (!publish) return result.any_matched;
    log_payload(ieee, *def, result, cluster_id, &msg, zcl, zcl_len);
    if (result.any_matched) {
        fire_shadow_updates(ieee, result);
        drop_stale_raw_dps(ieee, *def, dp_span, result);
    }
    // The device just transmitted, so it is awake: resend what it missed
    // (dropping what this frame reported a new value for, i.e. what it has applied).
    wake_seen(ieee, ctx.device_nwk, &result);
    return result.any_matched;
}

// Every frame from the device answers the availability ping, also one no definition decodes: a device without a
// definition, or one decoded by the fallback, which the interview restores only after a reboot (review 2026-11-19
// P3 #3). Heard first, so DEVICE_SEEN goes out before the frame's state.
extern "C" bool zhac_adapter_try_decode(uint64_t ieee, const char* model_id, const char* manufacturer_name,
                                         uint16_t group_id, uint16_t cluster_id, uint8_t src_endpoint,
                                         uint8_t linkquality, const uint8_t* zcl, size_t zcl_len) {
    ping_heard(ieee);
    write_rsp_heard(ieee, cluster_id, zcl, zcl_len);
    return decode_frame(ieee, model_id, manufacturer_name, group_id, cluster_id, src_endpoint, linkquality, zcl,
                        zcl_len);
}

extern "C" void zhac_adapter_replay(uint64_t ieee, const char* model_id, const char* manufacturer_name,
                                    uint16_t group_id, uint16_t cluster_id, uint8_t src_endpoint, uint8_t linkquality,
                                    const uint8_t* zcl, size_t zcl_len) {
    (void)decode_frame(ieee, model_id, manufacturer_name, group_id, cluster_id, src_endpoint, linkquality, zcl,
                       zcl_len, /*publish=*/false);
}

extern "C" size_t zhac_adapter_gen_time_read_rsp(const uint8_t* zcl, size_t len, uint8_t* out, size_t cap) {
    const zhc::TimeAttrs t = zhac_time::time_attrs(time(nullptr));
    return zhac_time::gen_time_read_rsp(zcl, len, hub_clock_set() ? &t : nullptr, out, cap);
}

// ── Send path ────────────────────────────────────────────────────────

namespace {
zhac_af_send_fn_t g_af_send = nullptr;

// ── Send when awake ──────────────────────────────────────────────────
// Policy in src/wake_queue.hpp. The queue sits in PSRAM where there is some.
// A small task does the resends: a backend's send may wait for its delivery
// confirmation (up to 2 s on the ZNP path), and the frame callbacks that
// notice a device is awake must not stall on it.
zhac_is_sleepy_fn_t g_is_sleepy = nullptr;
EXT_RAM_BSS_ATTR zhac_wake::Queue g_wake;
static_assert(zhac_wake::kFrameMax >= zhac_tz::kFrameMax, "a main frame the adapter encodes is held whole");
// W6-H4: the settings a definition holds for the device's next report (EER53000), and the frames that go after a pause
// (Immax 07703L). Both under g_wake_mtx, sent by the wake task.
EXT_RAM_BSS_ATTR zhac_wake::HeldQueue  g_held;
EXT_RAM_BSS_ATTR zhac_wake::LaterQueue g_later;
SemaphoreHandle_t g_wake_mtx  = nullptr;
TaskHandle_t      g_wake_task = nullptr;
// The wake task runs the deepest send path (held settings, resends, frames after a pause): send_items -> dispatch ->
// the radio hook. -fstack-usage (P4, -Os) adds up to ~3.5 KB of frames before the radio library and the log line;
// with those the 6 KB it had left ~1 KB, so it has 8 KB (PSRAM where the board allows; W6-H4 review M1). The sent
// line of each held setting logs what was never used.
constexpr std::uint32_t kWakeStack = 8 * 1024;

// A removed device's settings waiting for its report go with it (W6-H4 review M2).
void held_forget(std::uint64_t ieee) {
    if (!g_wake_mtx) return;
    std::size_t n = 0;
    if (xSemaphoreTake(g_wake_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        n = g_held.drop(ieee);
        xSemaphoreGive(g_wake_mtx);
    }
    if (n) ESP_LOGI(TAG, "[queue] 0x%016llx removed: %u waiting settings dropped", static_cast<unsigned long long>(ieee),
                    static_cast<unsigned>(n));
}

std::uint32_t wake_now_ms() {
    return static_cast<std::uint32_t>(esp_timer_get_time() / 1000);
}

// The wake queue's mark of a value, as the shadow keeps it (zhc_shadow_update_cb).
std::uint32_t mark_of(const zhc::Value& v) {
    switch (v.type) {
        case zhc::ValueType::Bool:  return zhac_wake::number_mark(v.b);
        case zhc::ValueType::Uint:  return zhac_wake::number_mark(static_cast<std::int32_t>(v.u));
        case zhc::ValueType::Int:   return zhac_wake::number_mark(static_cast<std::int32_t>(v.i));
        case zhc::ValueType::Float: return zhac_wake::number_mark(std::lround(v.f * 100.0f) / 100.0);
        case zhc::ValueType::StringRef:
            if (v.str) return zhac_wake::text_mark(v.str + (v.str[0] == kZclJsonMark));
            break;
        default: break;
    }
    return zhac_wake::kNewValue;   // a value the shadow does not keep
}

// `sent_tsn`: the TSN the radio hook numbered the first copy with (0: it did not go out), so the device's
// Write Attributes Response, which echoes it, finds this entry (Queue::on_write_rsp).
// `part` / `gap_ms` / `msg`: the frame's index in its write, the pause before it, the write (W6-H4: every frame of a
// write is held, and resent in order with its pause). `value`: the written value, for a write whose old value the
// shadow still shows (the caller mirrors the new one after the send); null for a query and a frame after a pause.
void wake_hold(uint64_t ieee, const char* key, bool query, uint8_t ep,
               uint16_t cluster, const uint8_t* bytes, size_t len, uint8_t sent_tsn, uint16_t profile,
               uint8_t src_ep, uint8_t part, uint16_t gap_ms, uint32_t msg, const zhc::Value* value) {
    if (!g_is_sleepy || !g_wake_mtx || !g_wake_task) return;
    if (!query && !zhac_wake::holdable(cluster, bytes, len)) return;
    if (!g_is_sleepy(ieee)) return;
    bool held = false;
    EXT_RAM_BSS_ATTR static char shown[ZHAC_TEXT_MAX];   // both under g_wake_mtx, off the caller's stack
    EXT_RAM_BSS_ATTR static zhac_wake::Frame gone;
    if (xSemaphoreTake(g_wake_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        const bool known = value && g_state_text && g_state_text(ieee, key, shown, sizeof(shown));
        const std::uint32_t wanted = value ? mark_of(*value) : 0;
        std::uint32_t before = known ? zhac_wake::text_mark(shown) : 0;
        // Switching on, a boolean or in words: any report ends it (wake_queue.hpp).
        if (before == zhac_wake::number_mark(0) && wanted == zhac_wake::number_mark(1) &&
            (value->type == zhc::ValueType::Bool || std::isalpha(static_cast<unsigned char>(shown[0])) ||
             (value->type == zhc::ValueType::StringRef && std::isalpha(static_cast<unsigned char>(value->str[0])))))
            before = 0;
        gone.used = false;
        held = g_wake.hold(ieee, key, query, ep, cluster, bytes, len, wake_now_ms(), sent_tsn, profile, src_ep, part,
                           gap_ms, msg, before, wanted, &gone);
        if (gone.used)
            ESP_LOGW(TAG, "[wake] %u frames wait for sleeping devices already -- dropped 0x%016llx %s to keep 0x%016llx %s",
                     unsigned(zhac_wake::kSlots), static_cast<unsigned long long>(gone.ieee), gone.key,
                     static_cast<unsigned long long>(ieee), key);
        xSemaphoreGive(g_wake_mtx);
    }
    if (held) {
        ESP_LOGI(TAG, "[wake] 0x%016llx sleeps between polls -- %s held for its next wake-up",
                 static_cast<unsigned long long>(ieee), key);
    }
}

void wake_seen(uint64_t ieee, uint16_t nwk, const zhc::DispatchResult* result) {
    if (!g_wake_mtx || !g_wake_task) return;
    if (xSemaphoreTake(g_wake_mtx, pdMS_TO_TICKS(50)) != pdTRUE) return;
    const std::size_t due = g_wake.on_wake(ieee, nwk, wake_now_ms(), [result](const char* k) -> std::uint32_t {
        const zhc::Value* v = result ? result->merged.find(k) : nullptr;
        if (!v) return 0;
        // A boolean false ends a write of ON, whatever type the ON had (wake_queue.hpp).
        return v->type == zhc::ValueType::Bool && !v->b ? zhac_wake::kNewValue : mark_of(*v);
    });
    // The definition says the device listens now (EER53000's thermostat report): its held settings go (W6-H4).
    const std::size_t held = result && result->flush_queue ? g_held.flush(ieee, nwk) : 0;
    xSemaphoreGive(g_wake_mtx);
    if (due || held) xTaskNotifyGive(g_wake_task);
}

// A setting the definition holds for the device's next report (TzDispatchResult::queue_key): kept with its key and
// value, the same queue key replacing the older one in its place. False when it cannot be kept.
bool held_put(uint64_t ieee, const char* qkey, const char* key, uint8_t ep, const zhc::Value& v) {
    if (!g_wake_mtx || !g_wake_task || !qkey || !key) return false;
    zhac_wake::Held h{};
    h.ieee = ieee;
    h.ep = ep;
    if (std::strlen(qkey) > zhac_wake::kQueueKeyMax || std::strlen(key) > zhac_wake::kKeyMax) return false;
    std::strcpy(h.qkey, qkey);
    std::strcpy(h.key, key);
    switch (v.type) {
        case zhc::ValueType::Bool:  h.kind = ZHAC_VAL_BOOL;  h.b = v.b; break;
        case zhc::ValueType::Uint:  h.kind = ZHAC_VAL_UINT;  h.u = v.u; break;
        case zhc::ValueType::Int:   h.kind = ZHAC_VAL_INT;   h.i = v.i; break;
        case zhc::ValueType::Float: h.kind = ZHAC_VAL_FLOAT; h.f = v.f; break;
        case zhc::ValueType::StringRef:
            if (!v.str || std::strlen(v.str) > zhac_wake::kTextMax) return false;
            h.kind = ZHAC_VAL_STR;
            std::strcpy(h.text, v.str);
            break;
        default: return false;
    }
    bool kept = false, pushed_out = false;
    static zhac_wake::Held gone;   // under g_wake_mtx; static: ~190 B off the caller's stack
    if (xSemaphoreTake(g_wake_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        kept = g_held.put(h, &pushed_out, &gone);
        if (pushed_out)
            ESP_LOGW(TAG, "[queue] %u settings wait already -- dropped 0x%016llx %s (%s) to keep 0x%016llx %s",
                     unsigned(zhac_wake::kHeldSlots), static_cast<unsigned long long>(gone.ieee), gone.qkey, gone.key,
                     static_cast<unsigned long long>(h.ieee), h.qkey);
        xSemaphoreGive(g_wake_mtx);
    }
    return kept;
}

// A frame that goes after a pause (TzDispatchResult::gap_ms): kept with its time for the wake task. False when the
// queue is full (the caller sends it at once).
bool later_push(const zhac_wake::Later& l) {
    if (!g_wake_mtx || !g_wake_task) return false;
    bool kept = false;
    if (xSemaphoreTake(g_wake_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        kept = g_later.push(l);
        xSemaphoreGive(g_wake_mtx);
    }
    if (kept) xTaskNotifyGive(g_wake_task);   // the wake task re-plans its sleep for the new due time
    return kept;
}

// The frames whose pause ran out (wake task), sent and, for a sleeper, held as any frame of their write.
void later_drain() {
    zhac_wake::Later l{};
    for (;;) {
        bool got = false;
        if (xSemaphoreTake(g_wake_mtx, portMAX_DELAY) == pdTRUE) {
            got = g_later.take_due(wake_now_ms(), l);
            xSemaphoreGive(g_wake_mtx);
        }
        if (!got) return;
        const uint8_t tsn = g_af_send ? g_af_send(l.nwk, l.ep, l.cluster, l.bytes, l.len, l.profile, l.src_ep) : 0;
        if (l.hold) wake_hold(l.ieee, l.key, false, l.ep, l.cluster, l.bytes, l.len, tsn, l.profile, l.src_ep, l.part,
                              l.gap_ms, l.msg);
        ESP_LOGI(TAG, "[zhc-send] 0x%016llx %s: frame %u after its pause%s", static_cast<unsigned long long>(l.ieee),
                 l.key, static_cast<unsigned>(l.part), tsn ? "" : " -- send failed");
    }
}

// A global Write Attributes Response from the device (decode_frame): the held write sent with this TSN is
// answered and leaves the queue, whatever the status (a device that refused it will not take a resend). `rec` is the
// payload after the ZCL header: a lone 0x00 when every write succeeded, else one {status, attribute id} record
// (3 bytes) for each that did not. The payload is read only within `n`: a cut-off one logs the records it holds.
void wake_write_rsp(uint64_t ieee, uint16_t cluster, uint8_t tsn, const uint8_t* rec, size_t n) {
    const auto id = static_cast<unsigned long long>(ieee);
    if (g_wake_mtx && g_wake_task && xSemaphoreTake(g_wake_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        const bool dropped = g_wake.on_write_rsp(ieee, cluster, tsn);
        xSemaphoreGive(g_wake_mtx);
        if (dropped) ESP_LOGI(TAG, "[wake] 0x%016llx answered cl=0x%04x, dropped", id, cluster);
    }
    if (n == 1 && rec[0] == 0x00) return;                       // all succeeded
    size_t i = 0;
    for (; i + 3 <= n; i += 3) {
        ESP_LOGW(TAG, "[wake] 0x%016llx write rsp cl=0x%04x tsn=%u: status 0x%02x attr 0x%04x", id, cluster,
                 static_cast<unsigned>(tsn), static_cast<unsigned>(rec[i]),
                 static_cast<unsigned>(rec[i + 1] | (rec[i + 2] << 8)));
    }
    if (n == 0 || i < n) {
        ESP_LOGW(TAG, "[wake] 0x%016llx write rsp cl=0x%04x tsn=%u: status record cut off (%u of 3 bytes)", id, cluster,
                 static_cast<unsigned>(tsn), static_cast<unsigned>(n - i));
    }
}

// Every frame from a device, before its decode (zhac_adapter_try_decode): a global Write Attributes Response (0x04)
// answers the RPC frame the RPC task waits for (W6-B fix rounds 2 and 3), and the held write with its sequence
// number, which leaves the wake queue now, so the decode's wake_seen(), run for this very frame, does not send it
// again. Whatever the definition: the answer counts even while the device's definition is not resolved.
void write_rsp_heard(uint64_t ieee, uint16_t cluster_id, const uint8_t* zcl, size_t zcl_len) {
    zhc::ZclHeader wh{}; std::size_t wl = 0;
    if (!zcl || !zhc::parse_zcl_header(std::span<const std::uint8_t>(zcl, zcl_len), wh, wl) ||
        (wh.frame_control & 0x03) != 0x00 || wh.command_id != 0x04)
        return;
    const uint8_t* const rec = zcl + wl;
    const size_t n = zcl_len - wl;
    zhac_rpc::gate().answered(ieee, cluster_id, wh.transaction_sequence, n == 1 && rec[0] == 0x00);
    wake_write_rsp(ieee, cluster_id, wh.transaction_sequence, rec, n);
}

// ── Read-back after a command ────────────────────────────────────────
// Policy in src/readback_queue.hpp. A converter can ask (TzDispatchResult::read_back) for attributes to be read a
// moment after its command: a light that moved, stepped or faded reports nothing when it stops. The queue is
// guarded by g_wake_mtx and drained on the wake task, through the read hook the meter poll uses -- never from a
// timer callback, as the read may block on the radio. Internal RAM: 8 small entries.
static_assert(ZHAC_TRANSITION_UNSET == zhc::kTransitionUnset, "the C API's unset value is the library's");
zhac_readback::Queue g_readback;

void readback_request(uint64_t ieee, uint16_t nwk, uint8_t ep, const zhc::TzReadBack& rb) {
    if (!rb.count || !g_cfg_read || !g_wake_mtx || !g_wake_task) return;
    const std::uint32_t due = wake_now_ms() + rb.delay_ms;
    bool dropped = false;
    if (xSemaphoreTake(g_wake_mtx, pdMS_TO_TICKS(100)) != pdTRUE) return;
    for (std::uint8_t i = 0; i < rb.count && i < 2; ++i) {
        dropped = g_readback.add(ieee, nwk, ep, rb.cluster[i], rb.attr[i], due, rb.manu_code) ==
                      zhac_readback::Add::DroppedOldest || dropped;
    }
    xSemaphoreGive(g_wake_mtx);
    if (dropped) ESP_LOGD(TAG, "[readback] queue full -- dropped the oldest request");
    xTaskNotifyGive(g_wake_task);   // the wake task re-plans its sleep for the new due time
}

// One read frame per entry that is due: one cluster, all its attributes.
void readback_drain() {
    zhac_readback::Entry e{};
    for (;;) {
        bool got = false;
        if (xSemaphoreTake(g_wake_mtx, portMAX_DELAY) == pdTRUE) {
            got = g_readback.take_due(wake_now_ms(), e);
            xSemaphoreGive(g_wake_mtx);
        }
        if (!got) return;
        std::uint8_t ids[2 * zhac_readback::kMaxAttrs];
        for (std::uint8_t i = 0; i < e.count; ++i) {
            ids[2 * i]     = static_cast<std::uint8_t>(e.attrs[i] & 0xFF);
            ids[2 * i + 1] = static_cast<std::uint8_t>(e.attrs[i] >> 8);
        }
        const bool sent = g_cfg_read && g_cfg_read(e.ieee, e.nwk, e.ep, e.cluster, ids, e.count, e.manu);
        ESP_LOGD(TAG, "[readback] 0x%016llx ep %u cl=0x%04x mfr=0x%04x: %u attr(s)%s",
                 static_cast<unsigned long long>(e.ieee), static_cast<unsigned>(e.ep),
                 static_cast<unsigned>(e.cluster), static_cast<unsigned>(e.manu), static_cast<unsigned>(e.count),
                 sent ? "" : " -- read not sent");
    }
}

// ── Meter polling and availability pings ─────────────────────────────
// Policy in src/meter_poll.hpp. Runs on the wake task (one tick per
// kTickMs): the reads go out through the configure read hook, the same
// transport configure steps use, and their responses decode like reports.
static_assert(zhac_meter::kElectrical == zhc::kMeterPollElectrical &&
              zhac_meter::kMetering == zhc::kMeterPollMetering,
              "meter_poll.hpp bits must match the library's kMeterPoll*");
static_assert(zhac_meter::kSlots == kMaxDevices, "one meter slot per pool device");

#ifndef CONFIG_ZHAC_METER_POLL_S
#define CONFIG_ZHAC_METER_POLL_S 60
#endif
constexpr std::uint32_t kMeterIntervalMs = CONFIG_ZHAC_METER_POLL_S * 1000u;
#ifndef CONFIG_ZHAC_PING_S
#define CONFIG_ZHAC_PING_S 600
#endif
constexpr std::uint32_t kPingIntervalMs = CONFIG_ZHAC_PING_S * 1000u;

zhac_poll_device_fn_t g_poll_source = nullptr;
EXT_RAM_BSS_ATTR zhac_meter::Scheduler g_meter;
SemaphoreHandle_t g_meter_mtx = nullptr;

struct MeterLock {
    const bool ok;
    MeterLock() : ok(g_meter_mtx && xSemaphoreTake(g_meter_mtx, portMAX_DELAY) == pdTRUE) {}
    ~MeterLock() { if (ok) xSemaphoreGive(g_meter_mtx); }
};

void meter_forget(uint64_t ieee) {
    MeterLock l;
    if (l.ok) g_meter.forget(ieee);
}

zhac_seen_fn_t g_seen_cb = nullptr;
zhac_seen_fn_t g_offline_cb = nullptr;

// On the RX path, so a short wait: a frame missed here only means one ping
// that was not needed.
void ping_heard(uint64_t ieee) {
    if (kPingIntervalMs == 0 || !g_meter_mtx) return;
    if (xSemaphoreTake(g_meter_mtx, pdMS_TO_TICKS(50)) != pdTRUE) return;
    const bool silence_ended = g_meter.heard(ieee, wake_now_ms(), kPingIntervalMs);
    xSemaphoreGive(g_meter_mtx);
    if (silence_ended && g_seen_cb) g_seen_cb(ieee);
}

// Pinged or not: zhac_meter::stays_awake, z2m's rule. A battery sensor whose
// power source the interview missed, parented by a router, used to count as
// awake here, could not answer its ping and went offline within half an hour
// (HOBEIAN ZG-102ZA, owner 2026-11-27).
bool stays_awake(const zhac_poll_device_t& d) {
    return zhac_meter::stays_awake(d.power_source, d.logical_type);
}

// Look a device up once: its def's meter_poll, and only when it stays awake.
std::uint8_t meter_flags_for(const zhac_poll_device_t& d, const zhc::PreparedDefinition* def) {
    if (kMeterIntervalMs == 0) return 0;
    if (!def || !def->meter_poll) return 0;
    if (!stays_awake(d)) return 0;
    ESP_LOGI(TAG, "[meter] 0x%016llx %s/%s: meter read every %u s",
             static_cast<unsigned long long>(d.ieee), d.model_id, d.manufacturer_name,
             static_cast<unsigned>(CONFIG_ZHAC_METER_POLL_S));
    return def->meter_poll;
}

// ── Definition polls (z2m m.poll; round 2026-12-07 C10) ──
// A config step flagged kStepFlagPoll (meter_poll.hpp) is read on its interval, not at configure: a Read (cluster,
// attributes, endpoint, manufacturer code), or a Callback for z2m's conditional polls (the FP400 zone list). The
// scheduler keeps the first kPollRows of a device that stays awake, read at most kMaxPerTick a tick.
static_assert(zhac_meter::kStepFlagPoll == zhc::kStepFlagPoll && zhac_meter::kPollRows == zhc::kPollRowsMax &&
              zhac_meter::kMinPollS == zhc::kPollMinS,
              "the hub's poll rows are the library's (poll.hpp)");
std::size_t poll_rows_of(const zhc::PreparedDefinition& def, zhac_meter::PollRow* out) {
    std::size_t n = 0;
    for (std::uint8_t i = 0; def.config_steps && i < def.config_steps_count; ++i) {
        const zhc::ConfigStep& s = def.config_steps[i];
        if (!(s.flags & zhac_meter::kStepFlagPoll)) continue;
        if (s.op != zhc::ConfigStepOp::Read && s.op != zhc::ConfigStepOp::Callback) {
            ESP_LOGW(TAG, "[poll] %s: step %u is flagged poll but neither Read nor Callback -- never run",
                     def.model ? def.model : "?", static_cast<unsigned>(i));
            continue;
        }
        if (n == zhac_meter::kPollRows) {
            ESP_LOGW(TAG, "[poll] %s: more than %u poll steps -- step %u and later never run",
                     def.model ? def.model : "?", static_cast<unsigned>(zhac_meter::kPollRows), static_cast<unsigned>(i));
            break;
        }
        out[n++] = zhac_meter::PollRow{i, s.wait_ms};
    }
    return n;
}

// A Callback row: the definition's callback with the configure context (its hooks reach the device by slot), on the
// row's endpoint (0 = 1, as the configure walk). No configure_sleep: it runs on the wake task, which also sends the
// held writes of sleeping devices and the read-backs, so a poll must not wait (review M2). One callback row counts
// once against the tick budget, however many reads it sends.
bool poll_callback(const zhc::PreparedDefinition& def, const zhc::ConfigStep& s, std::uint64_t ieee,
                   std::uint16_t nwk) {
    if (!def.config_callbacks || s.cmd_id >= def.config_callbacks_count || !def.config_callbacks[s.cmd_id]) return false;
    const std::uint16_t idx = resolve_device_index(ieee);
    if (idx == kInvalidDeviceIndex) return false;
    latch_cfg_nwk(idx, nwk);
    zhc::RuntimeContext ctx{};
    configure_ctx(ctx, idx, nwk);
    ctx.configure_sleep = nullptr;
    return def.config_callbacks[s.cmd_id](nwk, s.endpoint ? s.endpoint : 1, ctx);
}

// One due row. A Read with endpoint 0 goes to the first endpoint the node lists the cluster on, else 1 (as the
// meter's). The answer decodes like a report.
bool run_poll_row(const zhc::PreparedDefinition& def, std::uint8_t step, std::uint64_t ieee, std::uint16_t nwk) {
    if (!def.config_steps || step >= def.config_steps_count) return false;
    const zhc::ConfigStep& s = def.config_steps[step];
    if (!(s.flags & zhac_meter::kStepFlagPoll)) return false;
    if (s.op == zhc::ConfigStepOp::Callback) return poll_callback(def, s, ieee, nwk);
    if (s.op != zhc::ConfigStepOp::Read || !g_cfg_read || s.payload_len < 2) return false;
    std::uint8_t ep = s.endpoint;
    if (!ep) {
        std::uint8_t eps[8];
        const int ne = g_node_endpoints ? g_node_endpoints(ieee, s.cluster_id, eps, sizeof(eps)) : -1;
        ep = zhac_meter::poll_endpoint(eps, ne);
    }
    return g_cfg_read(ieee, nwk, ep, s.cluster_id, s.payload, static_cast<std::uint8_t>(s.payload_len / 2),
                      s.manu_code);
}

// Availability: one ping per tick to a quiet device that stays awake, as
// herdsman's Device.ping() (Basic zclVersion). Its answer is a frame like any
// other: zhac_adapter_try_decode hears it (ping_heard) before decoding.
void ping_quiet_device(std::uint32_t now) {
    zhac_meter::Due p{};
    bool missed = false;
    {
        MeterLock l;
        if (!l.ok || g_meter.take_ping_due(now, &p, 1) == 0) return;
        // Booked before it goes out: the answer can be handled before this task runs again (review 2026-11-19 P3 #4).
        missed = g_meter.pinged(p.ieee, now, kPingIntervalMs);
    }
    static const std::uint8_t kZclVersion[2] = {0x00, 0x00};
    const bool sent = g_cfg_read(p.ieee, p.nwk, p.ep, 0x0000, kZclVersion, 1, 0);
    if (!sent) {
        MeterLock l;   // the hub's miss, not the device's: no offline for it
        if (l.ok) g_meter.not_sent(p.ieee);
    }
    if (missed) {
        ESP_LOGW(TAG, "[ping] 0x%016llx did not answer its last ping -- pinging less often until it is heard",
                 static_cast<unsigned long long>(p.ieee));
    }
    ESP_LOGD(TAG, "[ping] 0x%016llx quiet -- pinged ep %u%s", static_cast<unsigned long long>(p.ieee),
             static_cast<unsigned>(p.ep), sent ? "" : " (not sent)");
}

void meter_tick() {
    if (!g_poll_source || !g_cfg_read || !g_meter_mtx) return;   // definition polls run whatever the meter / ping say
    static std::uint32_t s_last = 0;
    static bool s_ran = false;
    const std::uint32_t now = wake_now_ms();
    if (s_ran && now - s_last < zhac_meter::kTickMs) return;   // woken early by wake_seen
    s_ran = true;
    s_last = now;

    // Mark-and-sweep against the device pool. The pool lock (inside the
    // source) and the meter lock are never held together.
    { MeterLock l; if (!l.ok) return; g_meter.begin_scan(); }
    zhac_poll_device_t d;
    for (std::uint16_t i = 0; i <= kMaxDevices; ++i) {
        d = zhac_poll_device_t{};
        if (!g_poll_source(i, &d)) break;
        if (!d.ieee) continue;
        { MeterLock l; if (!l.ok || g_meter.refresh(d.ieee, d.nwk, stays_awake(d))) continue; }
        d.model_id[sizeof(d.model_id) - 1] = '\0';
        d.manufacturer_name[sizeof(d.manufacturer_name) - 1] = '\0';
        const zhc::PreparedDefinition* def = find_definition(d.model_id, d.manufacturer_name);
        const std::uint8_t flags = meter_flags_for(d, def);
        const bool awake = stays_awake(d);
        // Its definition's polls, for a device that stays awake (a sleeper would not hear them). The registry's
        // definitions are static, so the scheduler may keep the pointer.
        zhac_meter::PollRow rows[zhac_meter::kPollRows];
        const std::size_t nrows = def && awake ? poll_rows_of(*def, rows) : 0;
        if (nrows) {
            ESP_LOGI(TAG, "[poll] 0x%016llx %s/%s: %u definition poll(s)", static_cast<unsigned long long>(d.ieee),
                     d.model_id, d.manufacturer_name, static_cast<unsigned>(nrows));
        }
        MeterLock l;
        if (l.ok && g_meter.add(d.ieee, d.nwk, flags, now, kMeterIntervalMs, awake, d.ping_ep, kPingIntervalMs)) {
            (void)g_meter.set_rows(d.ieee, def, rows, nrows, now);
        }
    }
    zhac_meter::Due due[zhac_meter::kMaxPerTick];
    std::size_t n = 0;
    {
        MeterLock l;
        if (!l.ok) return;
        g_meter.end_scan();
        n = g_meter.take_due(now, due, zhac_meter::kMaxPerTick);
    }

    for (std::size_t i = 0; i < n; ++i) {
        zhac_meter::Read reads[2];
        const std::size_t nr = zhac_meter::reads_for(due[i].flags, reads);
        bool ok = true;
        for (std::size_t r = 0; r < nr && ok; ++r) {
            // On the endpoint the node lists the cluster on (ubisys S2: seMetering on 5), else 1.
            std::uint8_t eps[8];
            const int ne = g_node_endpoints ? g_node_endpoints(due[i].ieee, reads[r].cluster, eps, sizeof(eps)) : -1;
            ok = g_cfg_read(due[i].ieee, due[i].nwk, zhac_meter::poll_endpoint(eps, ne), reads[r].cluster,
                            reads[r].attrs_le, reads[r].count, 0);
        }
        if (!ok) {
            // Send/hook failed (radio busy or backend not ready): back this
            // device off to the full poll interval instead of retrying every
            // kTickMs (I-2), and log the warning once per failure streak --
            // again only after a success resets it. The rest that never got
            // a chance this tick are untouched and stay due for the next one.
            bool should_warn = true;
            {
                MeterLock l;
                if (l.ok) should_warn = g_meter.polled(due[i].ieee, now, kMeterIntervalMs, false);
            }
            if (should_warn) {
                ESP_LOGW(TAG, "[meter] 0x%016llx read not sent -- backing off %u s",
                         static_cast<unsigned long long>(due[i].ieee),
                         static_cast<unsigned>(CONFIG_ZHAC_METER_POLL_S));
            }
            break;
        }
        ESP_LOGD(TAG, "[meter] 0x%016llx polled", static_cast<unsigned long long>(due[i].ieee));
        MeterLock l;
        if (l.ok) g_meter.polled(due[i].ieee, now, kMeterIntervalMs);
    }

    // Definition polls: a row goes again one interval later whether it went or not (as the meter's I-2).
    zhac_meter::RowDue rows_due[zhac_meter::kMaxPerTick];
    std::size_t nrd = 0, due_all = 0;
    {
        MeterLock l;
        if (l.ok) nrd = g_meter.take_rows_due(now, rows_due, zhac_meter::kMaxPerTick, &due_all);
    }
    static bool s_poll_over = false;   // said once a boot: the most overdue go first, every interval stretches
    if (due_all > zhac_meter::kMaxPerTick && !s_poll_over) {
        s_poll_over = true;
        ESP_LOGW(TAG, "[poll] %u definition polls due, %u run a tick -- polls run later than their interval",
                 static_cast<unsigned>(due_all), static_cast<unsigned>(zhac_meter::kMaxPerTick));
    }
    for (std::size_t i = 0; i < nrd; ++i) {
        const auto* def = static_cast<const zhc::PreparedDefinition*>(rows_due[i].def);
        const bool ok = def && run_poll_row(*def, rows_due[i].step, rows_due[i].ieee, rows_due[i].nwk);
        ESP_LOGD(TAG, "[poll] 0x%016llx step %u%s", static_cast<unsigned long long>(rows_due[i].ieee),
                 static_cast<unsigned>(rows_due[i].step), ok ? "" : " -- not sent");
        MeterLock l;
        if (l.ok) g_meter.row_polled(rows_due[i].ieee, rows_due[i].step, now);
    }

    // Silent too long -- an hour with its ping unanswered, or 48 h for a device
    // that is not pinged: offline, said once per silence until a frame brings
    // it back through ping_heard (research 2026-11-18 B7; owner 2026-11-27).
    std::uint64_t gone[4];
    std::size_t ng = 0;
    {
        MeterLock l;
        if (l.ok) ng = g_meter.take_offline(now, gone, 4);
    }
    for (std::size_t i = 0; i < ng; ++i) {
        ESP_LOGW(TAG, "[offline] 0x%016llx silent too long -- offline until it is heard",
                 static_cast<unsigned long long>(gone[i]));
        if (g_offline_cb) g_offline_cb(gone[i]);
    }

    ping_quiet_device(now);
}

void held_drain();   // with the send path below (W6-H4)

void wake_task(void*) {
    for (;;) {
        // Frames for a device that just woke come by notify; the meter tick
        // needs the timeout. Flush the wake queue FIRST (I-2): meter reads
        // can block the send path for seconds when the radio is degraded
        // (NO_MEM retries, ZNP SREQ timeouts) -- exactly when frames are
        // pending for a child that just woke, so they must go out before
        // meter_tick() has a chance to stall behind a bad read.
        // The tick, or sooner when a read-back is due before it. At least one tick for a non-zero wait: a rounded-
        // down zero would spin this task until the entry is due.
        std::uint32_t wait_ms = zhac_meter::kTickMs;
        if (g_wake_mtx && xSemaphoreTake(g_wake_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
            wait_ms = g_readback.wait_ms(wake_now_ms(), wait_ms);
            wait_ms = g_later.wait_ms(wake_now_ms(), wait_ms);   // a frame after its pause (W6-H4)
            xSemaphoreGive(g_wake_mtx);
        }
        TickType_t wait_ticks = pdMS_TO_TICKS(wait_ms);
        if (wait_ms && !wait_ticks) wait_ticks = 1;
        ulTaskNotifyTake(pdTRUE, wait_ticks);
        if (g_wake_mtx) {
            // The settings a device's report asked for, first: the valve listens only a few seconds (W6-H4).
            held_drain();
            zhac_wake::Frame f{};
            for (;;) {
                bool got = false;
                if (xSemaphoreTake(g_wake_mtx, portMAX_DELAY) == pdTRUE) {
                    got = g_wake.take_due(wake_now_ms(), f);
                    xSemaphoreGive(g_wake_mtx);
                }
                if (!got) break;
                bool sent;
                if (f.query) {
                    sent = g_cfg_cmd && g_cfg_cmd(f.ieee, f.nwk, f.ep, f.cluster, 0x03, nullptr, 0, 0, 0, 0);
                } else {
                    // A frame of a write that waits after the one before it waits again (W6-H4: Immax 07703L).
                    // ponytail: the pause is kept whatever was resent before it in this round; a frame whose
                    // predecessor already left the queue waits for nothing.
                    if (f.gap_ms) vTaskDelay(pdMS_TO_TICKS(f.gap_ms));
                    // The hook numbers the copy it sends; the queue keeps the number to match the answer to it.
                    const uint8_t tsn =
                        g_af_send ? g_af_send(f.nwk, f.ep, f.cluster, f.bytes, f.len, f.profile, f.src_ep) : 0;
                    sent = tsn != 0;
                    if (sent && xSemaphoreTake(g_wake_mtx, portMAX_DELAY) == pdTRUE) {
                        g_wake.note_resend(f, tsn);
                        xSemaphoreGive(g_wake_mtx);
                    }
                }
                ESP_LOGI(TAG, "[wake] 0x%016llx is awake -- resent %s (try %u)%s",
                         static_cast<unsigned long long>(f.ieee), f.key,
                         static_cast<unsigned>(f.tries), sent ? "" : " -- send failed");
            }
            later_drain();
            readback_drain();
        }
        meter_tick();
        attr_flush();   // a meter's changed multiplier / divisor to flash, off the Zigbee stack task
    }
}

// A number for each write (one key's frames): the wake queue drops the frames of an older write of the key. Never 0.
std::uint32_t next_write_id() {
    static std::atomic<std::uint32_t> s_id{0};
    std::uint32_t v = 0;
    while (!v) v = s_id.fetch_add(1) + 1;
    return v;
}

// An encoded write on its way: numbered (a Tuya command), logged, sent; every frame of the key is also held for a
// device that sleeps (in order, with its pause; W6-H4), and read back after the main frame when the converter asked.
// A main frame of 0 bytes (the converter took the value and wrote none) is done here: z2m keeps such a setting in the
// device's state only and sends nothing (MakeDIY MD-GATE sensor_mode, TRV-ZBT linkage ON, TP-WGZBA temporary-mode
// values while it is off); the message's outcome says kept, and device_cmd keeps the value as a confirmed state
// change (round 2026-12-07 C10, state-only writes). One the definition holds for the device's next report
// (r.queue_key: Schneider EER53000) is kept for it here, its outcome kept too (z2m publishes the state at once).
// `part`: the frame's tz_frame index (0 = main); `after_ms`: send it that long from now (z2m's pauses, tz_send.hpp),
// by the wake task; `msg`: the write the frame belongs to; `flush`: a held setting going out now -- sent once, not
// held again. The write path's context has no configure hooks, so a converter cannot send frames of its own here.
bool send_encoded(uint64_t ieee, const char* key, const zhc::Value& value, uint16_t nwk, uint8_t target_ep,
                  const zhc::TzDispatchResult& r, std::uint8_t* frame, std::uint8_t part, std::uint32_t after_ms,
                  std::uint32_t msg, bool flush) {
    const bool main = part == 0;
    // A Tuya dataRequest / sendData carries its own 2-byte sequence after the
    // ZCL header. The library writes a constant 1; z2m and ZHA number every
    // command, and a Tuya MCU may take a repeated number for a repeated
    // command. Numbered here, where every write passes.
    const std::size_t hdr = (frame[0] & 0x04) ? 5 : 3;   // manufacturer code adds two bytes
    if (r.cluster_id == 0xEF00 && (frame[0] & 0x03) == 0x01 && r.frame_size >= hdr + 2 &&
        (frame[hdr - 1] == 0x00 || frame[hdr - 1] == 0x04)) {
        static std::atomic<std::uint16_t> s_tuya_seq{0};
        const std::uint16_t seq = static_cast<std::uint16_t>(s_tuya_seq.fetch_add(1) + 1);
        frame[hdr]     = static_cast<std::uint8_t>(seq >> 8);
        frame[hdr + 1] = static_cast<std::uint8_t>(seq);
    }

    // What was asked for, so a device that does something else can be told
    // apart from a UI that sent something else.
    char shown[48];
    switch (value.type) {
        case zhc::ValueType::StringRef:
            std::snprintf(shown, sizeof(shown), "\"%s\"", value.str ? value.str : ""); break;
        case zhc::ValueType::Bool:  std::snprintf(shown, sizeof(shown), "%s", value.b ? "true" : "false"); break;
        case zhc::ValueType::Uint:  std::snprintf(shown, sizeof(shown), "%llu", static_cast<unsigned long long>(value.u)); break;
        case zhc::ValueType::Int:   std::snprintf(shown, sizeof(shown), "%lld", static_cast<long long>(value.i)); break;
        case zhc::ValueType::Float: std::snprintf(shown, sizeof(shown), "%.2f", static_cast<double>(value.f)); break;
        default: std::snprintf(shown, sizeof(shown), "(type %u)", static_cast<unsigned>(value.type)); break;
    }
    if (zcl_attr_key_is_secret(key)) std::snprintf(shown, sizeof(shown), "<hidden>");   // a lock PIN (ZR-06)
    ESP_LOGI(TAG, "[zhc-send] 0x%016llx %s=%s -> ep=%u cl=0x%04x len=%u%s%s",
             static_cast<unsigned long long>(ieee), key, shown, target_ep, r.cluster_id,
             static_cast<unsigned>(r.frame_size), main ? "" : " (extra frame)", flush ? " (held, on its report)" : "");

    if (r.frame_size == 0) {
        if (r.queue_key && main && !flush) {
            if (!held_put(ieee, r.queue_key, key, target_ep, value)) {
                ESP_LOGW(TAG, "[queue] 0x%016llx %s: not kept for its next report", static_cast<unsigned long long>(ieee),
                         key);
                return false;
            }
            ESP_LOGI(TAG, "[queue] 0x%016llx %s kept -- sent when the device next reports",
                     static_cast<unsigned long long>(ieee), key);
            return true;
        }
        ESP_LOGI(TAG, "[zhc-send] 0x%016llx %s kept in its state, no frame", static_cast<unsigned long long>(ieee), key);
        return true;
    }
    if (!g_af_send) return false;
    // After a pause: the wake task sends it (and holds it for a sleeper), the caller does not wait (W6-H4).
    // ponytail: such a frame counts as sent; a main frame after a pause gets no read-back (no converter has one).
    if (after_ms) {
        zhac_wake::Later l{};
        l.hold = !flush;
        l.ep = target_ep;
        l.src_ep = r.src_endpoint;
        l.part = part;
        l.cluster = r.cluster_id;
        l.profile = r.profile_id;
        l.gap_ms = r.gap_ms;
        l.nwk = nwk;
        l.ieee = ieee;
        l.due_ms = wake_now_ms() + after_ms;
        l.msg = msg;
        std::strncpy(l.key, key, zhac_wake::kKeyMax);
        l.len = static_cast<std::uint8_t>(r.frame_size);
        if (r.frame_size <= zhac_wake::kFrameMax) std::memcpy(l.bytes, frame, r.frame_size);
        if (r.frame_size <= zhac_wake::kFrameMax && later_push(l)) return true;
        ESP_LOGW(TAG, "[zhc-send] 0x%016llx %s: no room to wait %u ms -- sent now", static_cast<unsigned long long>(ieee),
                 key, static_cast<unsigned>(after_ms));
    }
    // The converter's APS profile, 0 = the radio's default (Home Automation; W6-H H3), and the hub's endpoint it goes
    // from, 0 = the radio's default (W6-H4: EER53000 11). A converter with a profile of its own (an RPC) never comes
    // here: its frames go to the RPC task (rpc_push).
    const uint8_t sent_tsn = g_af_send(nwk, target_ep, r.cluster_id, frame, r.frame_size, r.profile_id, r.src_endpoint);
    const bool sent = sent_tsn != 0;
    // Also when the send failed: a device asleep is exactly when it does. A held setting sent on its report is not.
    if (!flush)
        wake_hold(ieee, key, false, target_ep, r.cluster_id, frame, r.frame_size, sent_tsn, r.profile_id,
                  r.src_endpoint, part, r.gap_ms, msg, &value);
    if (!main) return sent;
    // The reads the converter asked for go to the endpoint the command went to. Only after a command that left: a
    // read of a state nothing changed tells nothing.
    if (sent) readback_request(ieee, nwk, target_ep, r.read_back);
    return sent;
}

zhc::Value value_of(const zhac_set_item_t& it) {
    zhc::Value v{};
    switch (it.kind) {
        case ZHAC_VAL_BOOL:  v.type = zhc::ValueType::Bool;      v.b = it.b; break;
        case ZHAC_VAL_UINT:  v.type = zhc::ValueType::Uint;      v.u = it.u; break;
        case ZHAC_VAL_INT:   v.type = zhc::ValueType::Int;       v.i = it.i; break;
        case ZHAC_VAL_FLOAT: v.type = zhc::ValueType::Float;     v.f = static_cast<float>(it.f); break;
        case ZHAC_VAL_STR:   v.type = zhc::ValueType::StringRef; v.str = it.s; break;
        default: break;   // ValueType::None: no converter takes it
    }
    return v;
}

// ── RPC task ─────────────────────────────────────────────────────────
// A converter with its own APS profile (Shelly Gen4 RPC: txCtl, then the JSON in chunks) needs each frame answered
// before the next, up to 5 s each (zhac_rpc::kAnswerMs): tz_send encodes the key's frames, rpc_push queues them and the caller goes on;
// one task sends them, one RPC at a time (src/rpc_gate.hpp; W6-B fix round 3, C-1 / I-1: the web server, MQTT, the
// event bus pump, rule_cron and Lua under its watchdog never wait for a device). The queue (4 jobs of ~470 B) and the
// job being sent sit in PSRAM where there is some.
EXT_RAM_BSS_ATTR zhac_rpc::Worker<> g_rpc;
EXT_RAM_BSS_ATTR zhac_rpc::Job      g_rpc_job;   // the RPC task's own
TaskHandle_t       g_rpc_task = nullptr;
zhac_rpc_done_fn_t g_rpc_done = nullptr;

// tz_send's queue hook: Queued; Busy when 4 RPCs wait already; Failed when no RPC task runs, or the key or a text
// value is longer than a job keeps (a Shelly RPC takes words of 11 bytes at most).
zhac_tz::Status rpc_push(uint64_t ieee, uint16_t nwk, const zhac_set_item_t& it, const zhac_rpc::Frames& f) {
    const auto id = static_cast<unsigned long long>(ieee);
    const std::size_t klen = std::strlen(it.key);
    const std::size_t tlen = it.kind == ZHAC_VAL_STR && it.s ? std::strlen(it.s) : 0;
    if (!g_rpc_task || klen >= zhac_rpc::kKeyMax || tlen >= zhac_rpc::kTextMax) {
        ESP_LOGW(TAG, "[zhc-send] 0x%016llx %s: %s -- not sent", id, it.key,
                 g_rpc_task ? "key or value too long for an RPC" : "no RPC task");
        return zhac_tz::Status::Failed;
    }
    const bool queued = g_rpc.push([&](zhac_rpc::Job& j) {
        j.ieee = ieee;
        j.nwk = nwk;
        j.frames = f;
        std::memcpy(j.key, it.key, klen);
        j.kind = it.kind;
        j.b = it.b;
        j.u = it.u;
        j.i = it.i;
        j.f = it.f;
        if (tlen) std::memcpy(j.text, it.s, tlen);
    });
    if (!queued) {
        ESP_LOGW(TAG, "[zhc-send] 0x%016llx %s: %u RPCs wait already -- not sent, try again", id, it.key,
                 static_cast<unsigned>(zhac_rpc::kQueue));
        return zhac_tz::Status::Busy;
    }
    ESP_LOGI(TAG, "[zhc-send] 0x%016llx %s: RPC of %u frames queued", id, it.key, static_cast<unsigned>(f.n));
    return zhac_tz::Status::Queued;
}

// After a failed RPC: zhac_rpc::kSettleMs before the next one (W6-B fix round 4, m-f).
void rpc_settle() {
    vTaskDelay(pdMS_TO_TICKS(zhac_rpc::kSettleMs));
}

// One RPC off the queue, on the RPC task: its frames in order, each answered with success before the next
// (zhac_rpc::run); then the RPC-done hook, which mirrors the key's state only when the device took every frame.
// Nothing is resent: a frame refused or not answered within zhac_rpc::kAnswerMs ends the RPC, the setting is left as
// it was, and the task settles before the next RPC.
void rpc_run(const zhac_rpc::Job& j) {
    const std::uint8_t went = zhac_rpc::run(j, [](const zhac_rpc::Job& job, std::uint8_t k) -> std::uint8_t {
        return g_af_send ? g_af_send(job.nwk, job.frames.ep, job.frames.cluster, job.frames.bytes[k], job.frames.len[k],
                                     job.frames.profile, 0)
                         : 0;
    });
    const bool ok = went == j.frames.n;
    const auto id = static_cast<unsigned long long>(j.ieee);
    if (ok) {
        ESP_LOGI(TAG, "[zhc-send] 0x%016llx %s: RPC done, %u frames answered", id, j.key, static_cast<unsigned>(went));
    } else {
        ESP_LOGW(TAG, "[zhc-send] 0x%016llx %s: the device did not take the setting -- RPC frame %u of %u on cl=0x%04x "
                      "refused or not answered", id, j.key, static_cast<unsigned>(went + 1),
                 static_cast<unsigned>(j.frames.n), static_cast<unsigned>(j.frames.cluster));
    }
    if (g_rpc_done) {
        zhac_set_item_t it{};
        it.key = j.key;
        it.kind = j.kind;
        it.b = j.b;
        it.u = j.u;
        it.i = j.i;
        it.f = j.f;
        it.s = j.kind == ZHAC_VAL_STR ? j.text : nullptr;
        g_rpc_done(j.ieee, &it, ok);
    }
    if (!ok) rpc_settle();
}

void rpc_task(void*) {
    for (;;) {
        g_rpc.pop(g_rpc_job);
        rpc_run(g_rpc_job);
    }
}
}  // namespace

namespace {
// One message through the definition (zhac_adapter_send_message), or (flush) a setting the definition held for the
// device's report going out now: the converter builds its frame from what it keeps (ctx.tz_flush), from the
// definition alone (a converter that has nothing to send then is not a missing one), sent once (W6-H4).
void send_items(uint64_t ieee, const zhc::PreparedDefinition* def, const char* model_id, const char* manu_name,
                uint16_t nwk_addr, uint8_t dst_ep, const zhac_set_item_t* items, size_t n, uint16_t transition_ds,
                zhac_set_outcome_t* out, bool flush) {
    if (!g_af_send) {
        ESP_LOGW(TAG, "[zhc-send] 0x%016llx radio hook not registered",
                 static_cast<unsigned long long>(ieee));
        return;
    }

    // The message's keys and outcomes off the caller's stack (~450 B on 32-bit; the callers are the web server's,
    // MQTT's, the rule engine's and Lua's tasks), freed on return.
    static_assert(ZHAC_SET_MAX_KEYS == zhac_tz::kMaxKeys, "one message limit");
    static_assert(ZHAC_SET_IGNORED == static_cast<int>(zhac_tz::Status::Ignored) &&
                  ZHAC_SET_NO_MEMORY == static_cast<int>(zhac_tz::Status::NoMemory) &&
                  ZHAC_SET_CARRIED == static_cast<int>(zhac_tz::Status::Carried) &&
                  ZHAC_SET_QUEUED == static_cast<int>(zhac_tz::Status::Queued) &&
                  ZHAC_SET_BUSY == static_cast<int>(zhac_tz::Status::Busy), "the C outcome is tz_send's");
    struct Msg { zhac_tz::Item in[ZHAC_SET_MAX_KEYS]; zhac_tz::Outcome res[ZHAC_SET_MAX_KEYS]; };
    const std::unique_ptr<Msg> msg(new (std::nothrow) Msg{});
    if (!msg) {
        for (size_t i = 0; i < n; ++i) out[i].status = ZHAC_SET_NO_MEMORY;
        return;
    }
    zhac_tz::Item* const in = msg->in;
    zhac_tz::Outcome* const res = msg->res;
    for (size_t i = 0; i < n; ++i) {
        if (items[i].kind == ZHAC_VAL_FLOAT && items[i].f != items[i].f) return;   // NaN never reaches a converter
        in[i] = zhac_tz::Item{items[i].key, value_of(items[i])};
    }
    const std::uint16_t idx = resolve_device_index(ieee);
    std::uint32_t msg_id = 0;
    zhac_tz::send_message(in, n, res,
        // Multi-endpoint routing: `<key>_<label>` for a whole endpoint_map label (R4_5 too) goes to that endpoint as
        // `<key>`; any other key to the def's default_endpoint (z2m's `endpoint:{default:N}`), else to the caller's
        // dst_ep (onoff_gangs.hpp, host-tested). The converters are told (ctx.tz_endpoint), for keys z2m routes by
        // endpoint. A write z2m makes on a fixed endpoint (the converter's TzConverter::endpoint: a wall switch's
        // operation_mode_right, a legacy switch's genBasic write) goes there whatever the key named.
        [&](std::string_view& key) { return zhac_gangs::route_endpoint(key, *def, dst_ep); },
        // What the command asks for, and what the platform kept of the device's state (a light's fade reads its
        // brightness and on/off state through it, as the decode path reads a setting): the wall clock too, a
        // time-dependent write needs it. Writes that merge with another value z2m keeps in meta.state read it here
        // too: Niko 552-721X2 led_state_<l> / led_sync_mode_<l> (the other channel's bit), Lumi led-night schedule
        // ends, WT-A03E presets.
        [&](zhc::RuntimeContext& ctx) {
            hub_ctx(ctx, idx, nwk_addr);
            ctx.transition_ds = transition_ds;
            ctx.tz_flush = flush;
            msg_id = next_write_id();   // one per key: its frames are one write (wake queue, W6-H4)
        },
        // The definition's converters, else (main frame only) the supplementary fallback's: DIY forks that add
        // writable clusters beyond what the registry def knows. An extra frame comes from the def that made the main.
        [&](const zhc::PreparedDefinition*& used, std::string_view key, const zhc::Value& v, zhc::RuntimeContext& ctx,
            std::span<std::uint8_t> frame) {
            if (used) return zhc::dispatch_to_zigbee(*used, key, v, ctx, frame);
            auto r = zhc::dispatch_to_zigbee(*def, key, v, ctx, frame);
            if (r.ok) { used = def; return r; }
            if (flush) {
                ESP_LOGI(TAG, "[queue] 0x%016llx key='%.*s': nothing to send", static_cast<unsigned long long>(ieee),
                         static_cast<int>(key.size()), key.data());
                return r;
            }
            if (const auto* supp = resolve_supplement(ieee, model_id, manu_name, def)) {
                r = zhc::dispatch_to_zigbee(*supp, key, v, ctx, frame);
                if (r.ok) used = supp;
            }
            if (!r.ok) ESP_LOGW(TAG, "[zhc-send] 0x%016llx key='%.*s' no converter, or the value does not encode "
                                     "into one frame (%u bytes at most)",
                                static_cast<unsigned long long>(ieee), static_cast<int>(key.size()), key.data(),
                                static_cast<unsigned>(zhac_tz::kFrameMax));
            return r;
        },
        [&](std::size_t i, std::uint8_t ep, const zhc::TzDispatchResult& r, std::uint8_t* frame, std::uint8_t part,
            std::uint32_t after_ms) {
            return send_encoded(ieee, in[i].key, in[i].value, nwk_addr, ep, r, frame, part, after_ms, msg_id, flush);
        },
        // kTzColorTemp and its variants, and Tuya's led_control: the same conversion made the frame.
        [](const zhc::PreparedDefinition& d, const zhc::Value& v) { return zhc::generic::color_temp_to_send(d, v); },
        // An RPC key's frames: to the RPC task, the caller does not wait for the device.
        [&](std::size_t i, const zhac_rpc::Frames& f) { return rpc_push(ieee, nwk_addr, items[i], f); });
    for (size_t i = 0; i < n; ++i) out[i] = zhac_set_outcome_t{static_cast<uint8_t>(res[i].status), res[i].ct_mireds, res[i].level};
}

// The held settings whose device reported (wake task): each through the library again, in the order they were held.
void held_drain() {
    zhac_wake::Held h{};
    for (;;) {
        bool got = false;
        if (xSemaphoreTake(g_wake_mtx, portMAX_DELAY) == pdTRUE) {
            got = g_held.take_due(h);
            xSemaphoreGive(g_wake_mtx);
        }
        if (!got) return;
        const auto id = static_cast<unsigned long long>(h.ieee);
        // The definition the report was just decoded with.
        const SlotSnapshot snap = snapshot_slot(h.ieee);
        const zhc::PreparedDefinition* def = snap.present && snap.cached_def && snap.cached_def != kMissSentinel &&
                                                     zhc_fallback::owns(h.ieee, snap.cached_def)
                                                 ? snap.cached_def
                                                 : nullptr;
        if (!def) {
            ESP_LOGW(TAG, "[queue] 0x%016llx %s: no definition -- dropped", id, h.key);
            continue;
        }
        zhac_set_item_t it{};
        it.key = h.key;
        it.kind = h.kind;
        it.b = h.b;
        it.u = h.u;
        it.i = h.i;
        it.f = h.f;
        it.s = h.kind == ZHAC_VAL_STR ? h.text : nullptr;
        zhac_set_outcome_t o{};
        send_items(h.ieee, def, nullptr, nullptr, h.nwk, h.ep, &it, 1, ZHAC_TRANSITION_UNSET, &o, true);
        // The deepest path the wake task runs: send_items -> dispatch -> the radio (W6-H4 review M1).
        ESP_LOGI(TAG, "[queue] 0x%016llx %s: sent on its report%s; TaskZhcWake stack: %u B never used", id, h.key,
                 o.status == ZHAC_SET_SENT ? "" : " -- nothing went",
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t)));
    }
}
}  // namespace

extern "C" void zhac_adapter_send_message(uint64_t ieee, const char* model_id, const char* manu_name,
                                          uint16_t nwk_addr, uint8_t dst_ep,
                                          const zhac_set_item_t* items, size_t n,
                                          uint16_t transition_ds, zhac_set_outcome_t* out) {
    if (!out) return;
    for (size_t i = 0; i < n && i < ZHAC_SET_MAX_KEYS; ++i) out[i] = zhac_set_outcome_t{ZHAC_SET_FAILED, -1, -1};
    if (!model_id || !items || n == 0 || n > ZHAC_SET_MAX_KEYS) return;

    // Reuse the per-ieee cached def that try_decode maintains (def 6)
    // instead of re-walking the 5500-def registry (or rebuilding a
    // fallback) on every command. Snapshot under s_slots_mtx; the cached
    // pointer is honoured only if it is a real def (not null, not the
    // negative-miss sentinel) AND still owned by this ieee in the pool
    // (the one-generation A/B lifetime rule — revalidate via owns() under
    // g_pool_mtx, sequential with the slot lock, never nested). Otherwise
    // fall back to a fresh resolve. We do NOT write the cache here — that
    // stays try_decode's job, keeping the eviction/invalidation contract
    // in one place.
    const SlotSnapshot snap = snapshot_slot(ieee);
    const zhc::PreparedDefinition* def = nullptr;
    if (snap.present && snap.cached_def && snap.cached_def != kMissSentinel &&
        zhc_fallback::owns(ieee, snap.cached_def)) {
        def = snap.cached_def;
    } else {
        def = resolve_definition(ieee, model_id, manu_name);
    }
    if (!def) {
        ESP_LOGW(TAG, "[zhc-send] 0x%016llx model=%s no definition",
                 static_cast<unsigned long long>(ieee), model_id);
        return;
    }
    send_items(ieee, def, model_id, manu_name, nwk_addr, dst_ep, items, n, transition_ds, out, false);
}

extern "C" void zhac_adapter_register_send(zhac_af_send_fn_t fn) {
    g_af_send = fn;
    // The RPC task: 6 KB, as the wake task, which runs the same radio hook, log lines and waits; plus the RPC-done hook
    // (device_cmd's mirror: shadow, definition lookup, event bus, ~1.5 KB). Started once; PSRAM where zhac_task_create
    // can put stacks (S31), internal RAM on the P4.
    if (fn && !g_rpc_task &&
        zhac_task_create(rpc_task, "TaskZhcRpc", 6 * 1024, nullptr, 3, &g_rpc_task) != pdPASS) {
        g_rpc_task = nullptr;
        ESP_LOGE(TAG, "[zhc-send] RPC task create failed -- Shelly RPC settings are off");
    }
}

extern "C" void zhac_adapter_register_rpc_done(zhac_rpc_done_fn_t fn) {
    g_rpc_done = fn;
}

namespace {
// The wake task also runs the meter tick; whichever hook arrives first starts it.
void ensure_worker() {
    if (!g_wake_mtx)  g_wake_mtx  = xSemaphoreCreateMutex();
    if (!g_meter_mtx) g_meter_mtx = xSemaphoreCreateMutex();
    if (g_wake_mtx && g_meter_mtx && !g_wake_task &&
        zhac_task_create(wake_task, "TaskZhcWake", kWakeStack, nullptr, 3, &g_wake_task) != pdPASS) {
        g_wake_task = nullptr;
        ESP_LOGE(TAG, "[wake] task create failed -- sleeping-device holds and meter polls are off");
    }
}
}  // namespace

extern "C" void zhac_adapter_register_sleepy(zhac_is_sleepy_fn_t fn) {
    ensure_worker();
    g_is_sleepy = fn;
}

extern "C" void zhac_adapter_register_poll_source(zhac_poll_device_fn_t fn) {
    ensure_worker();
    g_poll_source = fn;
}

extern "C" void zhac_adapter_register_offline(zhac_seen_fn_t fn) {
    g_offline_cb = fn;
}

extern "C" bool zhac_adapter_device_offline(uint64_t ieee) {
    if (kPingIntervalMs == 0) return false;
    MeterLock l;
    return l.ok && g_meter.offline(ieee);
}

// From the radio task (the backend's address-lookup callback): a short wait, as ping_heard's.
extern "C" void zhac_adapter_unreachable(uint64_t ieee) {
    if (kPingIntervalMs == 0 || !g_meter_mtx) return;
    if (xSemaphoreTake(g_meter_mtx, pdMS_TO_TICKS(50)) != pdTRUE) return;
    g_meter.unreachable(ieee, wake_now_ms());
    xSemaphoreGive(g_meter_mtx);
}

extern "C" void zhac_adapter_heard(uint64_t ieee) {
    ping_heard(ieee);
}

extern "C" void zhac_adapter_announced(uint64_t ieee, uint16_t nwk, const char* model_id,
                                       const char* manufacturer_name) {
    if (!model_id || !model_id[0]) return;
    const zhc::PreparedDefinition* def = resolve_definition(ieee, model_id, manufacturer_name);
    if (!def || !def->on_event) return;
    zhac_adapter_set_runtime_addr(ieee, nwk);   // the bridges send to the address the announce carried
    const std::uint16_t idx = resolve_device_index(ieee);
    if (idx == kInvalidDeviceIndex) return;
    zhc::RuntimeContext ctx{};
    hub_ctx(ctx, idx, nwk);
    ctx.configure_cmd  = g_cfg_cmd    ? &configure_cmd_bridge  : nullptr;
    ctx.configure_read = g_cfg_read   ? &configure_read_bridge : nullptr;
    def->on_event(idx, zhc::EventId::Announce, ctx);
}

extern "C" bool zhac_adapter_answers_read(uint64_t ieee, const char* model_id, const char* manufacturer_name,
                                          uint16_t cluster_id) {
    // Until SNTP sets the clock the definition has no time to give: the backend's generic answer (all
    // UNSUPPORTED) goes out, and the device asks again (review C9 I1).
    if (!model_id || !model_id[0] || !hub_clock_set()) return false;
    const zhc::PreparedDefinition* def = resolve_definition(ieee, model_id, manufacturer_name);
    return def && zhc::answers_read(*def, cluster_id);
}

extern "C" void zhac_adapter_register_seen(zhac_seen_fn_t fn) {
    g_seen_cb = fn;
}

extern "C" void zhac_adapter_set_runtime_addr(uint64_t ieee, uint16_t nwk) {
    // Per-call addressing (def 3+4): latch this device's current NWK into
    // ITS OWN slot (keyed on the stable ieee), so the converter-response
    // bridges (Tuya sync-time etc.) resolve the right destination by
    // device_index during the subsequent try_decode. No global address,
    // no cross-device clobber — a different device's set_runtime_addr or a
    // configure writes a DIFFERENT slot. Allocates the slot if first-seen
    // so the very first frame's response routes correctly.
    const std::uint16_t idx = resolve_device_index(ieee);
    if (idx == kInvalidDeviceIndex) return;   // table full — logged once
    SlotsLock lock;
    if (idx < g_slot_count) g_slots[idx].cfg_nwk = nwk;
}

extern "C" bool zhac_adapter_color_state(uint64_t ieee, const char* model_id,
                                         const char* manufacturer_name,
                                         char* hex, const char** mode) {
    hex[0] = '\0';
    *mode = nullptr;
    const zhc::PreparedDefinition* def = resolve_definition(ieee, model_id, manufacturer_name);
    if (!def || !zhc::generic::color_hex_support(*def).write) return false;
    // The device's own runtime scratch, where kTzColor / kFzColor keep its colour.
    zhc::RuntimeContext ctx{};
    hub_ctx(ctx, resolve_device_index(ieee), 0);
    const zhc::generic::ColorState s = zhc::generic::color_state(ctx);
    std::memcpy(hex, s.hex, sizeof(s.hex));
    *mode = s.mode;
    return true;
}

extern "C" bool zhac_adapter_key_is_state(uint64_t ieee, const char* model_id,
                                          const char* manufacturer_name, const char* key) {
    const zhc::PreparedDefinition* def = resolve_definition(ieee, model_id, manufacturer_name);
    if (!def || !def->exposes || !key) return false;
    for (std::size_t i = 0; i < def->exposes_count; ++i)
        if (std::strcmp(def->exposes[i].name, key) == 0)
            return def->exposes[i].access != zhc::Access::Set;
    return false;
}

// The type of `key`'s expose, from the rows the exposes list shows (zhac_adapter_build_exposes_json): the definition's,
// else its Tuya datapoint map's, then the supplement's. ponytail: a datapoint-map device allocates the synthesis for
// each lookup (a rule firing, not a hot path); a no-memory synthesis gives no type, the caller's old 1/0.
extern "C" int zhac_adapter_key_expose_type(uint64_t ieee, const char* model_id,
                                            const char* manufacturer_name, const char* key) {
    static_assert(static_cast<int>(zhc::ExposeType::Numeric) == ZHAC_EXPOSE_NUMERIC &&
                      static_cast<int>(zhc::ExposeType::Enum) == ZHAC_EXPOSE_ENUM &&
                      static_cast<int>(zhc::ExposeType::Binary) == ZHAC_EXPOSE_BINARY &&
                      static_cast<int>(zhc::ExposeType::String) == ZHAC_EXPOSE_STRING,
                  "ZHAC_EXPOSE_* are zhc::ExposeType");
    const zhc::PreparedDefinition* def = key ? resolve_definition(ieee, model_id, manufacturer_name) : nullptr;
    if (!def) return ZHAC_EXPOSE_NONE;
    auto type_of = [key](const zhc::Expose* rows, std::size_t n) {
        for (std::size_t i = 0; rows && i < n; ++i)
            if (rows[i].name && std::strcmp(rows[i].name, key) == 0) return static_cast<int>(rows[i].type);
        return ZHAC_EXPOSE_NONE;
    };
    int t = type_of(def->exposes, def->exposes_count);
    if (t == ZHAC_EXPOSE_NONE && !(def->exposes && def->exposes_count > 0)) {
        std::unique_ptr<zhc::Expose[]> synth;
        std::unique_ptr<const char*[]> synth_labels;
        const std::size_t n = synth_tuya_exposes(def, synth, synth_labels);
        if (n != ZHAC_ADAPTER_NO_MEMORY) t = type_of(synth.get(), n);
    }
    if (t == ZHAC_EXPOSE_NONE)
        if (const zhc::PreparedDefinition* supp = resolve_supplement(ieee, model_id, manufacturer_name, def))
            t = type_of(supp->exposes, supp->exposes_count);
    return t;
}

// The definition's and the supplement's lists and the datapoint map, plus what a list leaves out: a value under its
// channel's label where the list has the bare name, a lamp's colour, and kBesideList. ponytail: not every key a decoder
// adds is here (a lock's or a thermostat's extras, a second meter phase); one that is still sent comes back with the
// device's next report. Here are those a sleeping device sends seldom and somebody relies on, those a writer reads back,
// and the hub's own. The Aqara row can go when those definitions list what they decode.
extern "C" bool zhac_adapter_key_known(uint64_t ieee, const char* model_id, const char* manufacturer_name,
                                       const char* key) {
    static constexpr const char* kBesideList[] = {
        "battery_low", "voltage", "tamper", "contact", "door_state", "alarm_1", "alarm_2", "no_occupancy_since",
        // Aqara / Xiaomi (WSDCGQ11LM, GZCGQ01LM, ZNQBKG13LM and others), which get no supplement either
        "temperature", "humidity", "pressure", "illuminance", "battery", "state_left", "state_center", "state_right",
        // the writers of Moes ZM7LT3, Sunricher SR-ZG9093TRV, Aqara PS-S04D
        "alarm_settings_raw", "away_or_boost_mode", "detection_range_prefix"};
    const zhc::PreparedDefinition* def = key ? resolve_definition(ieee, model_id, manufacturer_name) : nullptr;
    const zhc::tuya::TuyaDatapointMap* map = dp_map_of(def);
    if (!def || (!def->exposes_count && !map)) return true;
    // dp_<n>: the adapter drops it itself, at the first report the definition decodes.
    if (zhac_adapter_raw_dp_id(key) >= 0 || std::strncmp(key, "color_", 6) == 0) return true;
    const zhc::PreparedDefinition* supp = resolve_supplement(ieee, model_id, manufacturer_name, def);
    auto named = [&](std::string_view k) {
        auto listed = [k](const zhc::PreparedDefinition* d) {
            for (std::size_t i = 0; d && i < d->exposes_count; ++i)
                if (d->exposes[i].name && k == d->exposes[i].name) return true;
            return false;
        };
        for (std::size_t i = 0; map && i < map->count; ++i)
            if (map->entries[i].out_key && k == map->entries[i].out_key) return true;
        for (const char* b : kBesideList)
            if (k == b) return true;
        return listed(def) || listed(supp);
    };
    const std::string_view k(key);
    if (named(k)) return true;
    for (std::size_t i = 0; i < def->endpoint_map_count; ++i) {
        const std::string_view label(def->endpoint_map[i].label ? def->endpoint_map[i].label : "");
        if (label.empty() || k.size() < label.size() + 2 || !k.ends_with(label) || k[k.size() - label.size() - 1] != '_') continue;
        if (named(k.substr(0, k.size() - label.size() - 1))) return true;
    }
    return false;
}
