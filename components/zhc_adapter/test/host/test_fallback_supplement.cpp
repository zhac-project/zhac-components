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
    if (g_fail) std::printf("%d FAILED\n", g_fail);
    return g_fail ? 1 : 0;
}
