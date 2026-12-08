// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// On/off gangs: the switchable channels of a device, by state key. The hub's device timers (on_for,
// on_in, off_in) hang off a gang, and the web UI and Home Assistant discovery list the same keys.
//
// A gang is a binary expose with set access named `state` (the first endpoint, or the only channel), or
//   * with an endpoint map: `state_<label>`, a key the send path routes to <label>'s endpoint (state_l1,
//     state_left_up; match_endpoint_label below);
//   * without one (a Tuya datapoint map): `state_l<digits>` (state_l1 .. state_l24), one full key the map
//     routes.
// What the pattern state_* also matches but is not a channel: state_all (one command for every gang),
// state_led_1 / state_indicator / state_lamp (a lamp), state_buzzer. They fail the tests above. A cover's
// or a lock's `state` is an enum, a sensor's is read-only: neither is a gang.
//
// Pure C++ over the library's Expose / EndpointLabel, no ESP-IDF, so it has a host test (test/host);
// zhac_adapter_onoff_gangs does the definition lookup and calls it, dispatch_and_send routes by route_write.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "zcl_attribute.h"             // ATTR_KEY_MAX
#include "zhc/runtime/definition.hpp"  // zhc::EndpointLabel, zhc::PreparedDefinition
#include "zhc/runtime/dispatch.hpp"    // zhc::RuntimeContext
#include "zhc/types.hpp"               // zhc::Expose

namespace zhac_gangs {

// The endpoint_map label `key` ends with, as `<base>_<label>`: the longest label L such that the key ends
// with '_' + L after a non-empty base, as z2m matches the full endpoint name (state_R4_5 is R4_5's state, not
// label 5's state_R4). Null for none.
inline const zhc::EndpointLabel* match_endpoint_label(std::string_view key, const zhc::EndpointLabel* labels, std::size_t n) {
    const zhc::EndpointLabel* best = nullptr;
    std::size_t best_len = 0;
    for (std::size_t i = 0; labels && i < n; i++) {
        if (!labels[i].label) continue;
        const std::string_view l(labels[i].label);
        if (l.size() > best_len && key.size() > l.size() + 1 && key.ends_with(l) && key[key.size() - l.size() - 1] == '_') {
            best = &labels[i];
            best_len = l.size();
        }
    }
    return best;
}

// Where the send path sends a write for `key`: a matched label's endpoint, with `key` cut to its base;
// else the definition's default_endpoint, else `dst_ep` (the caller's). The converters are told too
// (ctx.tz_endpoint): z2m routes some keys by endpoint (Bosch BMCT-SLZ `state`: the shutter on 1, relays on 2 / 3).
inline std::uint8_t route_write(std::string_view& key, const zhc::PreparedDefinition& def, std::uint8_t dst_ep,
                                zhc::RuntimeContext& ctx) {
    std::uint8_t ep = def.default_endpoint ? def.default_endpoint : dst_ep;
    if (const auto* l = match_endpoint_label(key, def.endpoint_map, def.endpoint_map_count)) {
        key.remove_suffix(std::strlen(l->label) + 1);
        ep = l->endpoint;
    }
    ctx.tz_endpoint = ep;
    return ep;
}

// state_l<digits>: the name of a datapoint-map channel.
inline bool is_state_l_digits(const char* s) {
    if (std::strncmp(s, "state_l", 7) != 0 || !s[7]) return false;
    for (const char* p = s + 7; *p; p++)
        if (*p < '0' || *p > '9') return false;
    return true;
}

// Appends the gang keys of ex[0..ex_n) to out[n..), in expose order, up to `max` rows in all; returns
// the new row count. A key already in out[0..n) is skipped (a supplement repeats the primary's `state`),
// and so is one too long for the shadow's key buffer.
inline std::size_t append_onoff_gangs(const zhc::Expose* ex, std::size_t ex_n,
                                      const zhc::EndpointLabel* labels, std::size_t label_n,
                                      char (*out)[ATTR_KEY_MAX], std::size_t n, std::size_t max) {
    for (std::size_t i = 0; ex && i < ex_n && n < max; i++) {
        const char* name = ex[i].name;
        if (!name || ex[i].type != zhc::ExposeType::Binary || ex[i].access == zhc::Access::State) continue;
        if (std::strlen(name) >= ATTR_KEY_MAX) continue;
        bool gang = std::strcmp(name, "state") == 0;
        if (!gang && labels && label_n) {
            const zhc::EndpointLabel* l = match_endpoint_label(name, labels, label_n);
            gang = l && std::strncmp(name, "state_", 6) == 0 && std::strcmp(name + 6, l->label) == 0;
        } else if (!gang) {
            gang = is_state_l_digits(name);
        }
        if (!gang) continue;
        bool taken = false;
        for (std::size_t k = 0; k < n && !taken; k++) taken = std::strcmp(out[k], name) == 0;
        if (taken) continue;
        std::strcpy(out[n++], name);
    }
    return n;
}

}  // namespace zhac_gangs
