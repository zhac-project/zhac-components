// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The supplement zhc_adapter_fallback.cpp builds next to a registry definition: the standard clusters the
// definition leaves alone, and nothing else. A cluster is the definition's when it binds it, decodes it (a
// from-zigbee converter on it, any endpoint) or already exposes the key the supplement would add, plain or as
// <key>_<endpoint-map label>. Everything the hub does with the supplement (its exposes, the binds, reports and
// reads at configure, the frames it decodes, the writes it takes) comes from what is built here.
//
// Fixtures have the shape of the shipped definitions; the generic converters are stand-ins with their clusters.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "zhc_adapter_fallback.hpp"
#include "zhc_adapter_internal.hpp"
#include "zhc/runtime/definition.hpp"
#include "definitions/_generic/_shared.hpp"
#include "definitions/tuya/_shared.hpp"

// The datapoint-map decoder, only for its address (the mark of a definition's map).
bool zhc::tuya::fz_tuya_datapoints(std::span<const TuyaDpRecord>, const DecodedMessage&, const FzConverter&,
                                   const PreparedDefinition&, RuntimeContext&, FixedPayload<ZHC_FIXED_PAYLOAD_CAP>&) {
    return false;
}

// The pointers the adapter would drop (its def caches into a reset slot): the last test checks none was a supplement
// still in use.
static const void* g_watch = nullptr;
static int g_watch_dropped = 0;
namespace zhc_adapter_internal {
void invalidate_cached_defs_in(const void* lo, const void* hi) {
    if (g_watch && g_watch >= lo && g_watch < hi) g_watch_dropped++;
}
}

static zhc::FzConverter fz(const char* cluster) {
    zhc::FzConverter f{};
    f.family   = zhc::FrameFamily::Zcl;
    f.cluster  = cluster;
    f.endpoint = zhc::WILDCARD_ENDPOINT;
    return f;
}
static zhc::TzConverter tz(const char* key, std::uint16_t cluster_id) {
    zhc::TzConverter t{};
    t.key        = key;
    t.cluster_id = cluster_id;
    return t;
}

namespace zhc::generic {
const FzConverter kFzOnOff            = fz("genOnOff");
const FzConverter kFzBrightness       = fz("genLevelCtrl");
const FzConverter kFzColorTemperature = fz("lightingColorCtrl");
const FzConverter kFzColor            = fz("lightingColorCtrl");
const FzConverter kFzBattery          = fz("genPowerCfg");
const FzConverter kFzTemperature      = fz("msTemperatureMeasurement");
const FzConverter kFzHumidity         = fz("msRelativeHumidity");
const FzConverter kFzPressure         = fz("msPressureMeasurement");
const FzConverter kFzIlluminance      = fz("msIlluminanceMeasurement");
const TzConverter kTzOnOff            = tz("state", 0x0006);
const TzConverter kTzBrightness       = tz("brightness", 0x0008);
const TzConverter kTzColorTemp        = tz("color_temp", 0x0300);
const TzConverter kTzColor            = tz(nullptr, 0x0300);
}  // namespace zhc::generic

static int g_fail = 0;
static void expect(const char* what, bool ok) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_fail++;
}

static zhc::Expose ex(const char* name, zhc::ExposeType type = zhc::ExposeType::Binary,
                      zhc::Access access = zhc::Access::StateSet) {
    return {name, type, access, nullptr, nullptr, nullptr, 0};
}

static bool exposes(const zhc::PreparedDefinition* d, const char* name) {
    for (std::size_t i = 0; d && i < d->exposes_count; i++)   // 16-bit count (W6-H H1)
        if (!std::strcmp(d->exposes[i].name, name)) return true;
    return false;
}
// What the supplement does with `cluster`: binds, reporting, reads at configure, decoders, writers.
static int touches(const zhc::PreparedDefinition* d, std::uint16_t cluster) {
    if (!d) return 0;
    const char* name = nullptr;
    switch (cluster) {
        case 0x0001: name = "genPowerCfg"; break;
        case 0x0006: name = "genOnOff"; break;
        case 0x0300: name = "lightingColorCtrl"; break;
    }
    int n = 0;
    for (std::uint8_t i = 0; i < d->bindings_count; i++) n += d->bindings[i].cluster_id == cluster;
    for (std::uint8_t i = 0; i < d->reports_count; i++) n += d->reports[i].cluster_id == cluster;
    for (std::uint8_t i = 0; i < d->config_steps_count; i++) n += d->config_steps[i].cluster_id == cluster;
    for (std::uint8_t i = 0; i < d->from_zigbee_count; i++) n += name && !std::strcmp(d->from_zigbee[i]->cluster, name);
    for (std::uint8_t i = 0; i < d->to_zigbee_count; i++) n += d->to_zigbee[i]->cluster_id == cluster;
    return n;
}

static std::uint64_t g_ieee = 0x00124B0000000000ULL;
// A device's interview: one endpoint and its input clusters; returns the supplement built against `base`.
static const zhc::PreparedDefinition* supplement(const zhc::PreparedDefinition& base, std::uint8_t ep,
                                                 std::initializer_list<std::uint16_t> in) {
    const std::uint64_t ieee = ++g_ieee;
    zhc_fallback::register_endpoint(ieee, ep, 0x0104, 0x0100, in.begin(), in.size(), nullptr, 0);
    return zhc_fallback::synth_definition(ieee, base.model, base.vendor, &base);
}

// Livolo TI0001-switch-2gang as the review saw it: decodes genOnOff on its own endpoints, binds nothing, exposes
// state_left / state_right (no endpoint map; both gangs on endpoint 6).
static void livolo_decoding_onoff() {
    static const zhc::FzConverter      kFz = fz("genOnOff");
    static const zhc::FzConverter*     fzs[] = {&kFz};
    static const zhc::Expose           exs[] = {ex("state_left"), ex("state_right")};
    zhc::PreparedDefinition d{};
    d.model = "TI0001-switch-2gang"; d.vendor = "Livolo";
    d.exposes = exs; d.exposes_count = 2;
    d.from_zigbee = fzs; d.from_zigbee_count = 1;
    d.default_endpoint = 6;
    const auto* s = supplement(d, 6, {0x0000, 0x0006});
    expect("livolo (decodes genOnOff): no bare state", !exposes(s, "state"));
    expect("livolo (decodes genOnOff): no genOnOff bind / report / read / decoder / writer", touches(s, 0x0006) == 0);
    expect("livolo (decodes genOnOff): no supplement at all, so a write to state is not routed to one", s == nullptr);
}

// Livolo as shipped: its state frames ride on genPowerCfg, which it decodes. No battery / voltage from there.
static void livolo_decoding_powercfg() {
    static const zhc::FzConverter      kFz = fz("genPowerCfg");
    static const zhc::FzConverter*     fzs[] = {&kFz};
    static const zhc::Expose           exs[] = {ex("state_left"), ex("state_right")};
    zhc::PreparedDefinition d{};
    d.model = "TI0001-switch-2gang"; d.vendor = "Livolo";
    d.exposes = exs; d.exposes_count = 2;
    d.from_zigbee = fzs; d.from_zigbee_count = 1;
    const auto* s = supplement(d, 6, {0x0000, 0x0001});
    expect("livolo (decodes genPowerCfg): no battery / voltage", !exposes(s, "battery") && !exposes(s, "voltage"));
    expect("livolo (decodes genPowerCfg): no genPowerCfg bind / report / read", touches(s, 0x0001) == 0);
}

// Halemeier HA-ZM12mw2-4K: binds genOnOff + genLevelCtrl on endpoint 1, decodes colour temperature, exposes the
// channel keys per endpoint (color_temp_l1 .. _l4), endpoint map l1..l4 -> 1..4.
static void halemeier_per_endpoint_colour() {
    static const zhc::FzConverter*  fzs[] = {&zhc::generic::kFzOnOff, &zhc::generic::kFzBrightness,
                                            &zhc::generic::kFzColorTemperature};
    static const zhc::Expose        exs[] = {
        ex("state_l1"), ex("brightness_l1", zhc::ExposeType::Numeric), ex("color_temp_l1", zhc::ExposeType::Numeric),
        ex("state_l2"), ex("brightness_l2", zhc::ExposeType::Numeric), ex("color_temp_l2", zhc::ExposeType::Numeric)};
    static const zhc::BindingSpec   binds[] = {{1, 0x0006}, {1, 0x0008}};
    static const zhc::EndpointLabel eps[] = {{"l1", 1}, {"l2", 2}};
    zhc::PreparedDefinition d{};
    d.model = "HA-ZM12mw2-4K"; d.vendor = "Halemeier";
    d.exposes = exs; d.exposes_count = 6;
    d.from_zigbee = fzs; d.from_zigbee_count = 3;
    d.bindings = binds; d.bindings_count = 2;
    d.endpoint_map = eps; d.endpoint_map_count = 2;
    const auto* s = supplement(d, 1, {0x0006, 0x0008, 0x0300});
    expect("HA-ZM12mw2-4K: no bare color_temp / color_x / color_y / color_mode",
           !exposes(s, "color_temp") && !exposes(s, "color_x") && !exposes(s, "color_y") && !exposes(s, "color_mode"));
    expect("HA-ZM12mw2-4K: no colour bind / report / read", touches(s, 0x0300) == 0);
    expect("HA-ZM12mw2-4K: no supplement at all", s == nullptr);
}

// A definition that only exposes the keys (per endpoint, or plain) decodes them some other way: no supplement.
static void exposes_only() {
    static const zhc::Expose        exs[] = {ex("state_l1"), ex("state_l2"),
                                             ex("temperature", zhc::ExposeType::Numeric, zhc::Access::State)};
    static const zhc::EndpointLabel eps[] = {{"l1", 1}, {"l2", 2}};
    zhc::PreparedDefinition d{};
    d.model = "per-endpoint"; d.vendor = "test";
    d.exposes = exs; d.exposes_count = 3;
    d.endpoint_map = eps; d.endpoint_map_count = 2;
    const auto* s = supplement(d, 1, {0x0006, 0x0402});
    expect("exposes state_l1 / state_l2 + temperature: no state, no temperature", !exposes(s, "state") &&
           !exposes(s, "temperature"));
    expect("exposes state_l1 / state_l2 + temperature: no supplement at all", s == nullptr);
}

// W6-B2 H1: exposes_count is 16-bit (Danfoss Icon2: 276 rows). A base definition with 300 exposes, the covering
// key at row 299: found (an 8-bit index would wrap at 256 and never end).
static void three_hundred_exposes() {
    static std::string names[300];
    static zhc::Expose exs[300];
    for (int k = 0; k < 300; ++k) {
        names[k] = k == 299 ? "temperature" : "n" + std::to_string(k);
        exs[k] = ex(names[k].c_str(), zhc::ExposeType::Numeric, zhc::Access::State);
    }
    zhc::PreparedDefinition d{};
    d.model = "Icon2-like"; d.vendor = "test";
    d.exposes = exs; d.exposes_count = 300;
    const auto* s = supplement(d, 1, {0x0402});
    expect("300 exposes, temperature at row 299: covered, no temperature supplement", !exposes(s, "temperature"));
}

// A Tuya datapoint-map definition without an expose table (review 2026-12-08 M-1): the keys its map yields are
// keys it exposes, so a device that also lists msTemperatureMeasurement / genPowerCfg gets no generic temperature
// or battery next to the map's; genOnOff, which the map does not yield, is still filled in.
static void datapoint_map_keys() {
    static const zhc::tuya::TuyaDpMapEntry kEntries[] = {{1, "temperature", zhc::TuyaDpType::Numeric, 10, nullptr, 0},
                                                         {4, "battery", zhc::TuyaDpType::Numeric, 1, nullptr, 0}};
    static const zhc::tuya::TuyaDatapointMap kMap{kEntries, 2};
    static zhc::FzConverter kFzDp = [] {
        zhc::FzConverter f = fz("manuSpecificTuya");
        f.family     = zhc::FrameFamily::TuyaDp;
        f.fn.tuya_fn = &zhc::tuya::fz_tuya_datapoints;
        f.user_config = &kMap;
        return f;
    }();
    static const zhc::FzConverter* fzs[] = {&kFzDp};
    zhc::PreparedDefinition d{};
    d.model = "TS0601_temperature_humidity_sensor_1"; d.vendor = "Tuya";
    d.from_zigbee = fzs; d.from_zigbee_count = 1;
    const auto* s = supplement(d, 1, {0x0000, 0x0001, 0x0006, 0x0402, 0xEF00});
    expect("DP map yields temperature + battery: no generic temperature / battery / voltage",
           !exposes(s, "temperature") && !exposes(s, "battery") && !exposes(s, "voltage"));
    expect("DP map yields temperature + battery: no msTemperatureMeasurement / genPowerCfg bind",
           touches(s, 0x0001) == 0 && [&] {
               for (std::uint8_t i = 0; s && i < s->bindings_count; i++) if (s->bindings[i].cluster_id == 0x0402) return false;
               return true;
           }());
    expect("DP map without state: genOnOff still filled in", exposes(s, "state"));
}

// A definition that neither binds, decodes nor exposes genOnOff gets the supplement exactly as before. A key that
// only starts like one (state_led, not an endpoint label; battery_low) does not count.
static void untouched_cluster_still_supplemented() {
    static const zhc::FzConverter   kFz = fz("msTemperatureMeasurement");
    static const zhc::FzConverter*  fzs[] = {&kFz};
    static const zhc::Expose        exs[] = {ex("temperature", zhc::ExposeType::Numeric, zhc::Access::State),
                                             ex("state_led"), ex("battery_low", zhc::ExposeType::Binary,
                                                                 zhc::Access::State)};
    static const zhc::BindingSpec   binds[] = {{1, 0x0402}};
    static const zhc::EndpointLabel eps[] = {{"l1", 1}};
    zhc::PreparedDefinition d{};
    d.model = "range-extender"; d.vendor = "test";
    d.exposes = exs; d.exposes_count = 3;
    d.from_zigbee = fzs; d.from_zigbee_count = 1;
    d.bindings = binds; d.bindings_count = 1;
    d.endpoint_map = eps; d.endpoint_map_count = 1;
    const auto* s = supplement(d, 1, {0x0001, 0x0006, 0x0402});
    expect("untouched genOnOff: supplement built", s != nullptr);
    if (!s) return;
    expect("untouched genOnOff: exposes state", exposes(s, "state"));
    expect("untouched genPowerCfg: exposes voltage + battery", exposes(s, "voltage") && exposes(s, "battery"));
    expect("handled temperature: not in the supplement", !exposes(s, "temperature"));
    expect("supplement: exactly state, voltage, battery", s->exposes_count == 3);
    bool bind = false, report = false, read = false, fz_on = false, tz_on = false;
    for (std::uint8_t i = 0; i < s->bindings_count; i++)
        bind |= s->bindings[i].endpoint == 1 && s->bindings[i].cluster_id == 0x0006;
    for (std::uint8_t i = 0; i < s->reports_count; i++)
        report |= s->reports[i].endpoint == 1 && s->reports[i].cluster_id == 0x0006 && s->reports[i].attr_id == 0x0000;
    for (std::uint8_t i = 0; i < s->config_steps_count; i++)
        read |= s->config_steps[i].op == zhc::ConfigStepOp::Read && s->config_steps[i].endpoint == 1 &&
                s->config_steps[i].cluster_id == 0x0006;
    for (std::uint8_t i = 0; i < s->from_zigbee_count; i++) fz_on |= s->from_zigbee[i] == &zhc::generic::kFzOnOff;
    for (std::uint8_t i = 0; i < s->to_zigbee_count; i++) tz_on |= s->to_zigbee[i] == &zhc::generic::kTzOnOff;
    expect("untouched genOnOff: binds, reports, reads it on endpoint 1", bind && report && read);
    expect("untouched genOnOff: decodes and writes state", fz_on && tz_on);
    expect("handled temperature: no bind / report / read", [&] {
        for (std::uint8_t i = 0; i < s->bindings_count; i++) if (s->bindings[i].cluster_id == 0x0402) return false;
        for (std::uint8_t i = 0; i < s->reports_count; i++) if (s->reports[i].cluster_id == 0x0402) return false;
        return true;
    }());
}

// A reboot empties the pool, and the interview that filled it does not run again: the clusters come back from the
// descriptors it stored (the refill hook, zigbee_mgr's), so the supplement -- exposes, decoding, binds -- does not
// depend on the boot (round 2026-12-07 C8 fix round 1, I1: Home Assistant lost its entities after a restart).
static std::uint64_t g_refilled = 0;
static void refill_from_store(std::uint64_t ieee) {
    g_refilled = ieee;
    static const std::uint16_t kIn[] = {0x0001, 0x0006, 0x0402};
    zhc_fallback::register_endpoint(ieee, 1, 0, 0, kIn, 3, nullptr, 0);
}
static void refilled_after_reboot() {
    static const zhc::FzConverter   kFz = fz("msTemperatureMeasurement");
    static const zhc::FzConverter*  fzs[] = {&kFz};
    static const zhc::Expose        exs[] = {ex("temperature", zhc::ExposeType::Numeric, zhc::Access::State)};
    static const zhc::BindingSpec   binds[] = {{1, 0x0402}};
    zhc::PreparedDefinition d{};
    d.model = "range-extender"; d.vendor = "test";
    d.exposes = exs; d.exposes_count = 1;
    d.from_zigbee = fzs; d.from_zigbee_count = 1;
    d.bindings = binds; d.bindings_count = 1;
    const auto* s = supplement(d, 1, {0x0001, 0x0006, 0x0402});
    const std::uint64_t ieee = g_ieee;
    expect("interviewed this boot: supplement with state, voltage, battery", s && s->exposes_count == 3);
    zhc_fallback::clear(ieee);   // the reboot
    expect("after a reboot, no hook: no supplement (the gap)", !zhc_fallback::synth_definition(ieee, d.model, d.vendor, &d));
    zhc_fallback::set_refill(&refill_from_store);
    s = zhc_fallback::synth_definition(ieee, d.model, d.vendor, &d);
    expect("after a reboot, with the hook: refilled from the stored descriptors", g_refilled == ieee);
    expect("  the same supplement as after the interview", s && s->exposes_count == 3 && exposes(s, "state") &&
           exposes(s, "battery") && !exposes(s, "temperature"));
    g_refilled = 0;
    zhc_fallback::synth_definition(ieee, d.model, d.vendor, &d);
    expect("  once: a slot with data is not refilled again", g_refilled == 0);
    zhc_fallback::set_refill(nullptr);
}

// After a reboot every registry-matched device resolves its supplement once (refilled from its stored descriptors),
// and most build nothing: a Tuya TS0601 has only genBasic, groups, scenes and 0xEF00, which the fallback maps none of.
// 28 such devices on a 16-slot pool evicted the few devices whose supplement is real, and each of those, invalidated,
// resolved again and evicted the next one (W6 HW 1: "pool full -- evicting" on every first genBasic report). A slot
// whose build published nothing is recycled first; a real supplement stays.
static void empty_builds_do_not_evict_a_supplement() {
    static const zhc::Expose exs[] = {ex("temperature", zhc::ExposeType::Numeric, zhc::Access::State)};
    zhc::PreparedDefinition d{};
    d.model = "range-extender"; d.vendor = "test";
    d.exposes = exs; d.exposes_count = 1;
    const auto* real = supplement(d, 1, {0x0001, 0x0006});
    const std::uint64_t real_ieee = g_ieee;
    expect("pool: a real supplement", real && real->exposes_count > 0);
    if (!real) return;
    g_watch = real; g_watch_dropped = 0;
    static const zhc::Expose tuya_exs[] = {ex("co2", zhc::ExposeType::Numeric, zhc::Access::State)};
    zhc::PreparedDefinition tuya{};
    tuya.model = "TS0601_smart_air_box"; tuya.vendor = "Tuya";
    tuya.exposes = tuya_exs; tuya.exposes_count = 1;
    int empty = 0;
    for (int i = 0; i < 28; i++) empty += supplement(tuya, 1, {0x0000, 0x0004, 0x0005, 0xEF00}) == nullptr;
    expect("pool: 28 Tuya devices build no supplement", empty == 28);
    expect("pool: the real supplement is not evicted by them", zhc_fallback::owns(real_ieee, real) &&
                                                                 zhc_fallback::has_data(real_ieee));
    expect("pool: and the adapter's cached pointer to it is not dropped", g_watch_dropped == 0);
    g_watch = nullptr;
}

// ─── R4: the device's support level and static gaps (zhc_fallback::classify) ───────────────────────────────────────
//
// A device is filled in as the hub does it: the stored record (endpoints, input and output clusters), and the same
// endpoints registered with the fallback pool, skipping an endpoint with no cluster at all, as zhc_node_refill does.
struct EpSpec { std::uint8_t ep; std::vector<std::uint16_t> in, out; };
struct Classified {
    zhac_support_t       level;
    zhac_support_gap_t   gaps[ZHAC_SUPPORT_GAPS_MAX];
    std::size_t          n;
};
static Classified classify_dev(const std::vector<EpSpec>& eps, bool registry_def, const char* model = "m") {
    ZapDevice d{};
    d.ieee_addr = ++g_ieee;
    std::snprintf(d.model_id, sizeof d.model_id, "%s", model);
    std::snprintf(d.manufacturer_name, sizeof d.manufacturer_name, "%s", "mfr");
    for (const EpSpec& e : eps) {
        if (d.endpoint_count >= 8) break;
        const std::size_t i = d.endpoint_count++;
        d.endpoints[i] = e.ep;
        for (std::size_t c = 0; c < e.in.size() && c < ZAP_CLUSTERS_PER_EP; c++)  d.clusters[i][c] = e.in[c];
        for (std::size_t c = 0; c < e.out.size() && c < ZAP_CLUSTERS_PER_EP; c++) d.clusters_out[i][c] = e.out[c];
        if (!e.in.empty() || !e.out.empty())
            zhc_fallback::register_endpoint(d.ieee_addr, e.ep, 0, 0, e.in.data(), e.in.size(), e.out.data(), e.out.size());
    }
    Classified r{};
    r.level = zhc_fallback::classify(d, registry_def, r.gaps, &r.n);
    return r;
}
static bool gap_is(const zhac_support_gap_t& g, zhac_gap_reason_t reason, std::uint8_t ep, std::uint16_t cluster) {
    return g.reason == reason && g.ep == ep && g.cluster == cluster;
}
static bool gap_outputs(const zhac_support_gap_t& g, std::uint8_t ep, std::vector<std::uint16_t> ids) {
    if (g.reason != ZHAC_GAP_OUTPUT_CLUSTERS || g.ep != ep || g.count != ids.size()) return false;
    for (std::size_t i = 0; i < ids.size(); i++) if (g.clusters[i] != ids[i]) return false;
    return true;
}

static void unknown_without_model() {
    const Classified r = classify_dev({{1, {0x0006}, {}}}, false, "");
    expect("unknown_without_model: UNKNOWN", r.level == ZHAC_SUPPORT_UNKNOWN);
    expect("  one gap, interview_incomplete", r.n == 1 && r.gaps[0].reason == ZHAC_GAP_INTERVIEW_INCOMPLETE &&
           r.gaps[0].ep == 0 && r.gaps[0].cluster == 0 && r.gaps[0].count == 0);
    const Classified d = classify_dev({{1, {0x0006}, {}}}, true, "");
    expect("  a definition does not make it known: still UNKNOWN", d.level == ZHAC_SUPPORT_UNKNOWN && d.n == 1);
}

static void definition_has_no_static_gaps() {
    const Classified r = classify_dev({{1, {0x0006, 0x0702, 0xEF00}, {0x0006}}}, true);
    expect("definition_has_no_static_gaps: DEFINITION, no gap", r.level == ZHAC_SUPPORT_DEFINITION && r.n == 0);
}

static void generic_complete_light() {
    const Classified r = classify_dev({{1, {0x0000, 0x0003, 0x0004, 0x0005, 0x0006, 0x0008, 0x0300, 0x1000}, {0x0019}}}, false);
    expect("generic_complete_light: GENERIC_COMPLETE, no gap", r.level == ZHAC_SUPPORT_GENERIC_COMPLETE && r.n == 0);
}

static void generic_partial_metering_plug() {
    const Classified r = classify_dev({{1, {0x0000, 0x0006, 0x0B04, 0x0702}, {0x000A, 0x0019}}}, false);
    expect("generic_partial_metering_plug: GENERIC_PARTIAL", r.level == ZHAC_SUPPORT_GENERIC_PARTIAL);
    expect("  gaps: unmapped 0x0702, unmapped 0x0B04 (ep 1)", r.n == 2 &&
           gap_is(r.gaps[0], ZHAC_GAP_UNMAPPED_CLUSTER, 1, 0x0702) && gap_is(r.gaps[1], ZHAC_GAP_UNMAPPED_CLUSTER, 1, 0x0B04));
}

static void remote_is_none_with_output_clusters() {
    const Classified r = classify_dev({{1, {0x0000, 0x0003, 0x1000},
                                        {0x0003, 0x0004, 0x0005, 0x0006, 0x0008, 0x0019, 0x1000}}}, false);
    expect("remote_is_none_with_output_clusters: NONE", r.level == ZHAC_SUPPORT_NONE);
    expect("  one gap: output_clusters 0004 0005 0006 0008 on ep 1", r.n == 1 &&
           gap_outputs(r.gaps[0], 1, {0x0004, 0x0005, 0x0006, 0x0008}));
}

static void tuya_mcu_none_and_gp_endpoint_ignored() {
    const Classified r = classify_dev({{1, {0x0000, 0x0004, 0x0005, 0xEF00}, {0x000A, 0x0019}}, {242, {}, {0x0021}}}, false);
    expect("tuya_mcu_none_and_gp_endpoint_ignored: NONE", r.level == ZHAC_SUPPORT_NONE);
    expect("  one gap: mfr_cluster 0xEF00 on ep 1 (the Green Power endpoint says nothing)", r.n == 1 &&
           gap_is(r.gaps[0], ZHAC_GAP_MFR_CLUSTER, 1, 0xEF00));
}

static void second_gang_is_synth_limit() {
    const Classified r = classify_dev({{1, {0x0006}, {}}, {2, {0x0006}, {}}}, false);
    expect("second_gang_is_synth_limit: GENERIC_PARTIAL", r.level == ZHAC_SUPPORT_GENERIC_PARTIAL);
    expect("  one gap: synth_limit 0x0006 on ep 2", r.n == 1 && gap_is(r.gaps[0], ZHAC_GAP_SYNTH_LIMIT, 2, 0x0006));
}

static void fifth_endpoint_is_synth_limit() {
    const Classified r = classify_dev({{1, {0x0006}, {}}, {2, {0x0008}, {}}, {3, {}, {}}, {4, {0x0402}, {}},
                                       {5, {0x0405}, {}}, {6, {0x0403}, {}}}, false);
    expect("fifth_endpoint_is_synth_limit: GENERIC_PARTIAL", r.level == ZHAC_SUPPORT_GENERIC_PARTIAL);
    expect("  one gap: synth_limit 0x0403 on ep 6 (the empty endpoint 3 takes no place in the pool)", r.n == 1 &&
           gap_is(r.gaps[0], ZHAC_GAP_SYNTH_LIMIT, 6, 0x0403));
}

static void output_after_inputs() {
    const Classified r = classify_dev({{1, {0x0006, 0x0702}, {0x0006, 0x0019}}}, false);
    expect("output_after_inputs: GENERIC_PARTIAL", r.level == ZHAC_SUPPORT_GENERIC_PARTIAL);
    expect("  gaps: unmapped 0x0702, then output_clusters [0x0006]", r.n == 2 &&
           gap_is(r.gaps[0], ZHAC_GAP_UNMAPPED_CLUSTER, 1, 0x0702) && gap_outputs(r.gaps[1], 1, {0x0006}));
}

// Endpoints 8 down to 1, each with 12 unmapped input clusters (0x010B down to 0x0100): 96 gaps, 16 kept in ep / cluster
// order, then "more" with the 80 left out.
static void gaps_sorted_and_capped() {
    std::vector<EpSpec> eps;
    for (std::uint8_t ep = 8; ep >= 1; ep--) {
        EpSpec e{ep, {}, {}};
        for (std::uint16_t c = 0x010B;; c--) { e.in.push_back(c); if (c == 0x0100) break; }
        eps.push_back(e);
    }
    const Classified r = classify_dev(eps, false);
    expect("gaps_sorted_and_capped: NONE, 17 entries", r.level == ZHAC_SUPPORT_NONE && r.n == 17);
    bool order = r.n == 17;
    for (std::size_t i = 0; order && i < 12; i++) order = gap_is(r.gaps[i], ZHAC_GAP_UNMAPPED_CLUSTER, 1, static_cast<std::uint16_t>(0x0100 + i));
    for (std::size_t i = 0; order && i < 4; i++) order = gap_is(r.gaps[12 + i], ZHAC_GAP_UNMAPPED_CLUSTER, 2, static_cast<std::uint16_t>(0x0100 + i));
    expect("  gaps 0-11: ep 1 0x0100..0x010B; gaps 12-15: ep 2 0x0100..0x0103", order);
    expect("  gaps[16]: more, count 80", r.n == 17 && r.gaps[16].reason == ZHAC_GAP_MORE && r.gaps[16].count == 80 &&
           r.gaps[16].ep == 0 && r.gaps[16].cluster == 0);
}

// The classifier's mapped set is the synth's: a device with only ep 1 {c} has a synth exactly when maps_cluster(c).
static void mapped_set_matches_synth() {
    static const std::uint16_t kProbe[] = {0x0006, 0x0008, 0x0300, 0x0001, 0x0402, 0x0405, 0x0403, 0x0400,
                                           0x0000, 0x0003, 0x0004, 0x0005, 0x0101, 0x0102, 0x0201, 0x0500,
                                           0x0702, 0x0B04, 0xEF00, 0xFC00};
    bool agree = true, first_eight = true;
    for (std::size_t i = 0; i < sizeof kProbe / sizeof kProbe[0]; i++) {
        const std::uint16_t c = kProbe[i];
        const std::uint64_t ieee = ++g_ieee;
        zhc_fallback::register_endpoint(ieee, 1, 0, 0, &c, 1, nullptr, 0);
        const bool synth = zhc_fallback::synth_definition(ieee, "m", "mfr") != nullptr;
        agree &= synth == zhc_fallback::maps_cluster(c);
        first_eight &= zhc_fallback::maps_cluster(c) == (i < 8);
    }
    expect("mapped_set_matches_synth: the synth builds exposes for exactly the clusters maps_cluster names", agree);
    expect("  and those are the eight in the emitter table", first_eight);
}

static void housekeeping_lists() {
    static const std::uint16_t kIn[]  = {0x0000, 0x0003, 0x0004, 0x0005, 0x000A, 0x0019, 0x0020, 0x0021, 0x0B05, 0x1000};
    static const std::uint16_t kOut[] = {0x0000, 0x0003, 0x000A, 0x0019, 0x0020, 0x1000};
    bool in_ok = true, out_ok = true;
    for (std::uint32_t c = 0; c <= 0xFFFF; c++) {
        bool in = false, out = false;
        for (std::uint16_t k : kIn)  in  |= k == c;
        for (std::uint16_t k : kOut) out |= k == c;
        in_ok  &= zcl_cluster_is_housekeeping_in(static_cast<std::uint16_t>(c)) == in;
        out_ok &= zcl_cluster_is_housekeeping_out(static_cast<std::uint16_t>(c)) == out;
    }
    expect("housekeeping_lists: input housekeeping is exactly the ten listed clusters", in_ok);
    expect("  output housekeeping is exactly the six listed clusters", out_ok);
}

static void names() {
    expect("names: support levels", !std::strcmp(zhac_support_name(ZHAC_SUPPORT_UNKNOWN), "unknown") &&
           !std::strcmp(zhac_support_name(ZHAC_SUPPORT_DEFINITION), "definition") &&
           !std::strcmp(zhac_support_name(ZHAC_SUPPORT_GENERIC_COMPLETE), "generic_complete") &&
           !std::strcmp(zhac_support_name(ZHAC_SUPPORT_GENERIC_PARTIAL), "generic_partial") &&
           !std::strcmp(zhac_support_name(ZHAC_SUPPORT_NONE), "none"));
    const char* want[] = {"interview_incomplete", "unmapped_cluster", "mfr_cluster", "output_clusters",
                          "synth_limit", "more", "tuya_dp", "unhandled"};
    bool ok = true;
    for (std::uint8_t i = 0; i < 8; i++) ok &= !std::strcmp(zhac_gap_reason_name(i), want[i]);
    expect("names: gap reasons", ok);
    expect("  out of range is empty", !std::strcmp(zhac_gap_reason_name(8), "") && !std::strcmp(zhac_gap_reason_name(255), ""));
}

static void raw_dp_id() {
    expect("raw_dp_id: dp_0 -> 0, dp_255 -> 255, dp_101 -> 101", zhac_adapter_raw_dp_id("dp_0") == 0 &&
           zhac_adapter_raw_dp_id("dp_255") == 255 && zhac_adapter_raw_dp_id("dp_101") == 101);
    expect("  dp_256, dp_, dp_1a, dp_1_l1, xdp_1, dp_1234, null -> -1", zhac_adapter_raw_dp_id("dp_256") == -1 &&
           zhac_adapter_raw_dp_id("dp_") == -1 && zhac_adapter_raw_dp_id("dp_1a") == -1 &&
           zhac_adapter_raw_dp_id("dp_1_l1") == -1 && zhac_adapter_raw_dp_id("xdp_1") == -1 &&
           zhac_adapter_raw_dp_id("dp_1234") == -1 && zhac_adapter_raw_dp_id(nullptr) == -1);
}

int main() {
    three_hundred_exposes();
    refilled_after_reboot();
    livolo_decoding_onoff();
    livolo_decoding_powercfg();
    halemeier_per_endpoint_colour();
    exposes_only();
    datapoint_map_keys();
    untouched_cluster_still_supplemented();
    empty_builds_do_not_evict_a_supplement();
    unknown_without_model();
    definition_has_no_static_gaps();
    generic_complete_light();
    generic_partial_metering_plug();
    remote_is_none_with_output_clusters();
    tuya_mcu_none_and_gp_endpoint_ignored();
    second_gang_is_synth_limit();
    fifth_endpoint_is_synth_limit();
    output_after_inputs();
    gaps_sorted_and_capped();
    mapped_set_matches_synth();
    housekeeping_lists();
    names();
    raw_dp_id();
    if (g_fail) std::printf("%d FAILED\n", g_fail);
    return g_fail ? 1 : 0;
}
