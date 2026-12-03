// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// On/off gang selection (src/onoff_gangs.hpp): which exposes are a switchable channel of a device.
#include <cassert>
#include <cstdio>
#include <cstring>

#include "onoff_gangs.hpp"

using zhac_gangs::append_onoff_gangs;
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

static void test_multiword_label_excluded() {
    // The send path routes on the text after the last '_' ("up"), so a label with an '_' never reaches its
    // endpoint: state_left_up is not a gang, whatever the map says. A one-word label and the bare state are.
    const zhc::EndpointLabel labels[] = {{"left_up", 1}, {"left_down", 2}, {"l1", 3}};
    const Expose ex[] = {bin("state"), bin("state_left_up"), bin("state_left_down"), bin("state_up"), bin("state_l1")};
    char out[8][ATTR_KEY_MAX];
    assert(gangs(ex, labels, out, 8) == 2);
    assert(std::strcmp(out[0], "state") == 0 && std::strcmp(out[1], "state_l1") == 0);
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
    const Expose ex[] = {bin(nullptr), bin("state_aaaaaaaaaaaaaaaaaaaaaaaaaaaaa"), bin("state")};
    const zhc::EndpointLabel labels[] = {{"aaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 1}};
    char out[4][ATTR_KEY_MAX];
    assert(gangs(ex, labels, out, 4) == 1 && std::strcmp(out[0], "state") == 0);   // no key that would not fit the shadow
}

int main() {
    test_single_state();
    test_labelled_gangs_in_expose_order();
    test_pattern_without_a_label_is_not_a_gang();
    test_label_must_match_whole_suffix();
    test_multiword_label_excluded();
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
