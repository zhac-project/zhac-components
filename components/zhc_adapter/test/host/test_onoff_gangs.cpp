// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// On/off gang selection (src/onoff_gangs.hpp): which exposes are a switchable channel of a device.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

#include "onoff_gangs.hpp"

using zhac_gangs::append_onoff_gangs;
using zhac_gangs::route_write;
using zhc::Access;
using zhc::Expose;
using zhc::ExposeType;

static Expose bin(const char* name, Access a = Access::StateSet) { return {name, ExposeType::Binary, a, nullptr, nullptr, nullptr, 0}; }
static Expose num(const char* name) { return {name, ExposeType::Numeric, Access::StateSet, nullptr, nullptr, nullptr, 0}; }

static const char* const kEnumValues[] = {"OPEN", "CLOSE", "STOP"};
static const zhc::EndpointLabel kL123[] = {{"l1", 1}, {"l2", 2}, {"l3", 3}};

template <std::size_t N, std::size_t M>
static std::size_t gangs(const Expose (&ex)[N], const zhc::EndpointLabel (&labels)[M], char (*out)[ATTR_KEY_MAX], std::size_t max) {
    return append_onoff_gangs(ex, N, labels, M, out, 0, max);
}
template <std::size_t N>
static std::size_t gangs(const Expose (&ex)[N], char (*out)[ATTR_KEY_MAX], std::size_t max) {
    return append_onoff_gangs(ex, N, nullptr, 0, out, 0, max);
}

static void test_single_state() {
    const Expose ex[] = {bin("state"), num("brightness"), bin("occupancy", Access::State)};
    char out[4][ATTR_KEY_MAX];
    assert(gangs(ex, out, 4) == 1 && std::strcmp(out[0], "state") == 0);
}

static void test_labelled_gangs_in_expose_order() {
    const Expose ex[] = {bin("state_l3"), bin("state_l1"), bin("state_l2"), num("power")};
    char out[8][ATTR_KEY_MAX];
    assert(gangs(ex, kL123, out, 8) == 3);
    assert(std::strcmp(out[0], "state_l3") == 0 && std::strcmp(out[1], "state_l1") == 0 && std::strcmp(out[2], "state_l2") == 0);
}

static void test_pattern_without_a_label_is_not_a_gang() {
    // state_all (one command for every gang), an indicator LED and a buzzer match state_* but name no endpoint.
    const Expose ex[] = {bin("state_l1"), bin("state_all"), bin("state_led_1"), bin("state_buzzer")};
    char out[8][ATTR_KEY_MAX];
    assert(gangs(ex, kL123, out, 8) == 1 && std::strcmp(out[0], "state_l1") == 0);
    // No endpoint map (a Tuya datapoint map): state_l<digits> is a gang by its name, the others still are not.
    assert(gangs(ex, out, 8) == 1 && std::strcmp(out[0], "state_l1") == 0);
}

static void test_label_must_match_whole_suffix() {
    const zhc::EndpointLabel labels[] = {{"left", 1}, {"l1", 2}};
    const Expose ex[] = {bin("state_left"), bin("state_lef"), bin("state_l10"), bin("state_l1x"), bin("state_l1"), bin("state_l2")};
    char out[8][ATTR_KEY_MAX];
    // With an endpoint map the labels decide: state_l2 is a gang by name only where there is no map.
    assert(gangs(ex, labels, out, 8) == 2);
    assert(std::strcmp(out[0], "state_left") == 0 && std::strcmp(out[1], "state_l1") == 0);
}

static void test_multiword_label_is_a_gang() {
    // The send path matches whole labels, so state_left_up reaches left_up's endpoint: a gang. state_up names
    // no label (only the tail of one), and state_R4 is not R4_5.
    const zhc::EndpointLabel labels[] = {{"left_up", 1}, {"left_down", 2}, {"l1", 3}, {"R4_5", 4}};
    const Expose ex[] = {bin("state"), bin("state_left_up"), bin("state_left_down"), bin("state_up"), bin("state_l1"),
                         bin("state_R4_5"), bin("state_R4"), bin("state_5")};
    char out[8][ATTR_KEY_MAX];
    assert(gangs(ex, labels, out, 8) == 5);
    assert(std::strcmp(out[0], "state") == 0 && std::strcmp(out[1], "state_left_up") == 0 &&
           std::strcmp(out[2], "state_left_down") == 0 && std::strcmp(out[3], "state_l1") == 0 &&
           std::strcmp(out[4], "state_R4_5") == 0);
    // Overlapping labels: state_x_l1 is x_l1's (a gang), not l1's state_x.
    const zhc::EndpointLabel overlap[] = {{"l1", 1}, {"x_l1", 2}};
    const Expose ox[] = {bin("state_x_l1"), bin("state_l1")};
    assert(gangs(ox, overlap, out, 8) == 2);
}

// ── The send path: which endpoint a write for <key>_<label> goes to (route_write) ──

static zhc::PreparedDefinition def_with(const zhc::EndpointLabel* labels, std::uint8_t n, std::uint8_t default_ep = 0) {
    zhc::PreparedDefinition d{};
    d.endpoint_map = labels;
    d.endpoint_map_count = n;
    d.default_endpoint = default_ep;
    return d;
}
// The endpoint a write for `key` goes to, the caller having asked for endpoint 9; `base` gets the key the
// converters see.
// The converters are told the same endpoint (ctx.tz_endpoint).
static std::uint8_t route(const char* key, const zhc::PreparedDefinition& d, std::string* base) {
    std::string_view k(key);
    zhc::RuntimeContext ctx{};
    const std::uint8_t ep = route_write(k, d, 9, ctx);
    assert(ctx.tz_endpoint == ep);
    *base = k;
    return ep;
}

// Bosch BMCT-SLZ (C3 fix round 1): `state` is the shutter's on default endpoint 1, state_left / state_right the
// relays' on 2 / 3; the definition's `state` converter reads ctx.tz_endpoint to pick tz.cover_state or tz.on_off.
static void test_route_tells_converters_the_endpoint() {
    const zhc::EndpointLabel labels[] = {{"left", 2}, {"right", 3}};
    const auto d = def_with(labels, 2, 1);
    std::string base;
    assert(route("state", d, &base) == 1 && base == "state");
    assert(route("position", d, &base) == 1 && base == "position");
    assert(route("state_left", d, &base) == 2 && base == "state");
    assert(route("state_right", d, &base) == 3 && base == "state");
}

// C6: the keys whose converter merges by channel get the bare key and that channel's endpoint — Niko 552-721X2
// led_state_<l> / led_sync_mode_<l> (one attribute for both channels, the other one's kept value merged in) and
// the Hue Dymera's one-axis color_x_<l> / color_y_<l> (completed from that light's own colour).
static void test_route_tells_converters_the_channel() {
    const zhc::EndpointLabel niko[] = {{"l1", 1}, {"l2", 2}};
    const auto n = def_with(niko, 2, 1);
    std::string base;
    assert(route("led_state_l2", n, &base) == 2 && base == "led_state");
    assert(route("led_state_l1", n, &base) == 1 && base == "led_state");
    assert(route("led_sync_mode_l2", n, &base) == 2 && base == "led_sync_mode");
    const zhc::EndpointLabel dymera[] = {{"top", 11}, {"bottom", 12}};
    const auto d = def_with(dymera, 2, 11);
    assert(route("color_x_bottom", d, &base) == 12 && base == "color_x");
    assert(route("color_y_top", d, &base) == 11 && base == "color_y");
    assert(route("color_x", d, &base) == 11 && base == "color_x");   // a bare key: the default (top) light
}

static void test_route_label_with_underscore() {
    // z2m routes by the full endpoint name: state_R4_5 is R4_5's state, not label 5's state_R4.
    const zhc::EndpointLabel labels[] = {{"l1", 1}, {"5", 5}, {"R4_5", 4}};
    const auto d = def_with(labels, 3);
    std::string base;
    assert(route("state_R4_5", d, &base) == 4 && base == "state");
    assert(route("power_on_behavior_R4_5", d, &base) == 4 && base == "power_on_behavior");
    assert(route("state_5", d, &base) == 5 && base == "state");
    // DIYRuZ R4_5's own labels.
    const zhc::EndpointLabel diy[] = {{"bottom_left", 1}, {"bottom_right", 2}, {"top_left", 3}, {"top_right", 4}, {"center", 5}};
    assert(route("state_top_left", def_with(diy, 5), &base) == 3 && base == "state");
    assert(route("state_center", def_with(diy, 5), &base) == 5 && base == "state");
}

static void test_route_overlapping_labels_longest_wins() {
    const zhc::EndpointLabel a[] = {{"l1", 1}, {"x_l1", 2}};
    const zhc::EndpointLabel b[] = {{"x_l1", 2}, {"l1", 1}};   // the map's order does not matter
    for (const auto& d : {def_with(a, 2), def_with(b, 2)}) {
        std::string base;
        assert(route("state_x_l1", d, &base) == 2 && base == "state");
        assert(route("state_l1", d, &base) == 1 && base == "state");
        assert(route("power_on_behavior_l1", d, &base) == 1 && base == "power_on_behavior");
        assert(route("power_on_behavior_x_l1", d, &base) == 2 && base == "power_on_behavior");
    }
}

static void test_route_unknown_suffix_falls_back() {
    std::string base;
    const auto d = def_with(kL123, 3);
    assert(route("state_l9", d, &base) == 9 && base == "state_l9");   // the caller's endpoint, key untouched
    assert(route("state", d, &base) == 9 && base == "state");
    assert(route("xl1", d, &base) == 9 && base == "xl1");             // no '_' before the label
    assert(route("_l1", d, &base) == 9 && base == "_l1");             // no key before the label
    const auto dflt = def_with(kL123, 3, 7);
    assert(route("state_l9", dflt, &base) == 7 && base == "state_l9");   // default_endpoint, as before
    assert(route("state_l2", dflt, &base) == 2 && base == "state");       // a label wins over it
    assert(route("state_l1", def_with(nullptr, 0, 0), &base) == 9 && base == "state_l1");   // no map
    assert(route("state_l1", def_with(nullptr, 0, 6), &base) == 6 && base == "state_l1");
    const zhc::EndpointLabel with_null[] = {{nullptr, 1}, {"l2", 2}};
    assert(route("state_l2", def_with(with_null, 2), &base) == 2 && base == "state");
}

static void test_route_label_without_underscore_unchanged() {
    std::string base;
    const auto d = def_with(kL123, 3);
    assert(route("state_l2", d, &base) == 2 && base == "state");
    assert(route("brightness_l3", d, &base) == 3 && base == "brightness");
    assert(route("power_on_behavior_l1", d, &base) == 1 && base == "power_on_behavior");
    assert(route("state_led_1", d, &base) == 9 && base == "state_led_1");
}

static void test_dp_map_multi_gang() {
    // A Tuya datapoint map has no endpoint map; its gangs are the full keys state_l1.. the map routes.
    const Expose ex[] = {bin("state_l1"), bin("state_l2"), bin("state_l3"), bin("state_l24"), num("power")};
    char out[8][ATTR_KEY_MAX];
    assert(gangs(ex, out, 8) == 4);
    assert(std::strcmp(out[0], "state_l1") == 0 && std::strcmp(out[1], "state_l2") == 0 &&
           std::strcmp(out[2], "state_l3") == 0 && std::strcmp(out[3], "state_l24") == 0);
    // A read-only channel (a status DP) is not a gang here either.
    const Expose ro[] = {bin("state_l1", Access::State), bin("state_l2")};
    assert(gangs(ro, out, 8) == 1 && std::strcmp(out[0], "state_l2") == 0);
}

static void test_dp_map_state_all_excluded() {
    const Expose ex[] = {bin("state_l1"), bin("state_all"), bin("state_l2"), bin("state_led_1"), bin("state_buzzer")};
    char out[8][ATTR_KEY_MAX];
    assert(gangs(ex, out, 8) == 2 && std::strcmp(out[0], "state_l1") == 0 && std::strcmp(out[1], "state_l2") == 0);
}

static void test_dp_map_state_lx_non_digit_excluded() {
    const Expose ex[] = {bin("state_lamp"), bin("state_l"), bin("state_lx"), bin("state_l1x"), bin("state_l_1"), bin("state_L1"),
                         bin("state_l7")};
    char out[8][ATTR_KEY_MAX];
    assert(gangs(ex, out, 8) == 1 && std::strcmp(out[0], "state_l7") == 0);
}

static void test_read_only_and_enum_state_excluded() {
    const Expose ro[] = {bin("state", Access::State), bin("state_l1", Access::State)};
    char out[4][ATTR_KEY_MAX];
    assert(gangs(ro, kL123, out, 4) == 0);
    // A cover's state is an enum (OPEN/CLOSE/STOP), a lock's too: not on/off.
    const Expose cover[] = {{"state", ExposeType::Enum, Access::StateSet, nullptr, nullptr, kEnumValues, 3}};
    assert(gangs(cover, out, 4) == 0);
    const Expose text[] = {{"state", ExposeType::String, Access::StateSet, nullptr, nullptr, nullptr, 0}};
    assert(gangs(text, out, 4) == 0);
    // Set-only (write-only) is writable: a gang.
    const Expose wo[] = {bin("state", Access::Set)};
    assert(gangs(wo, out, 4) == 1);
}

static void test_max_is_respected() {
    const Expose ex[] = {bin("state_l1"), bin("state_l2"), bin("state_l3")};
    char out[8][ATTR_KEY_MAX];
    assert(gangs(ex, kL123, out, 2) == 2 && std::strcmp(out[1], "state_l2") == 0);
    assert(gangs(ex, kL123, out, 0) == 0);
}

static void test_append_skips_names_already_taken() {
    // The cluster-based supplement repeats `state` of the primary definition; two lists feed one result.
    const Expose primary[] = {bin("state"), bin("state_l1")};
    const Expose supp[] = {bin("state"), bin("state_l2")};
    char out[8][ATTR_KEY_MAX];
    std::size_t n = append_onoff_gangs(primary, 2, kL123, 3, out, 0, 8);
    n = append_onoff_gangs(supp, 2, kL123, 3, out, n, 8);
    assert(n == 3 && std::strcmp(out[0], "state") == 0 && std::strcmp(out[1], "state_l1") == 0 && std::strcmp(out[2], "state_l2") == 0);
}

static void test_null_and_overlong_names() {
    const std::string label(ATTR_KEY_MAX - 6, 'a');   // "state_" + it: ATTR_KEY_MAX characters, one past the shadow's keys
    const std::string name = "state_" + label;
    const Expose ex[] = {bin(nullptr), bin(name.c_str()), bin("state")};
    const zhc::EndpointLabel labels[] = {{label.c_str(), 1}};
    char out[4][ATTR_KEY_MAX];
    assert(gangs(ex, labels, out, 4) == 1 && std::strcmp(out[0], "state") == 0);   // no key that would not fit the shadow
}

int main() {
    test_single_state();
    test_labelled_gangs_in_expose_order();
    test_pattern_without_a_label_is_not_a_gang();
    test_label_must_match_whole_suffix();
    test_route_label_with_underscore();
    test_route_overlapping_labels_longest_wins();
    test_route_unknown_suffix_falls_back();
    test_route_label_without_underscore_unchanged();
    test_route_tells_converters_the_endpoint();
    test_route_tells_converters_the_channel();
    test_multiword_label_is_a_gang();
    test_dp_map_multi_gang();
    test_dp_map_state_all_excluded();
    test_dp_map_state_lx_non_digit_excluded();
    test_read_only_and_enum_state_excluded();
    test_max_is_respected();
    test_append_skips_names_already_taken();
    test_null_and_overlong_names();
    std::printf("onoff_gangs host tests: ok\n");
    return 0;
}
