// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// On/off gangs: the switchable channels of a device, by state key. The hub's device timers (on_for,
// on_in, off_in) hang off a gang, and the web UI and Home Assistant discovery list the same keys.
//
// A gang is a binary expose with set access that is either
//   * named `state` (the first endpoint, or the only channel), or
//   * named `state_<label>` where <label> is one of the definition's endpoint-map labels (state_l1,
//     state_left_up).
// What the pattern state_* also matches but is not a channel: state_all (one command for every gang),
// state_led_1 / state_indicator (a lamp), state_buzzer. They name no endpoint, so they fail the label
// test. A cover's or a lock's `state` is an enum, a sensor's is read-only: neither is a gang.
//
// Pure C++ over the library's Expose / EndpointLabel, no ESP-IDF, so it has a host test (test/host);
// zhac_adapter_onoff_gangs does the definition lookup and calls it.
#pragma once

#include <cstddef>
#include <cstring>

#include "zcl_attribute.h"             // ATTR_KEY_MAX
#include "zhc/runtime/definition.hpp"  // zhc::EndpointLabel
#include "zhc/types.hpp"               // zhc::Expose

namespace zhac_gangs {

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
        if (!gang && std::strncmp(name, "state_", 6) == 0)
            for (std::size_t j = 0; labels && j < label_n && !gang; j++)
                gang = labels[j].label && std::strcmp(name + 6, labels[j].label) == 0;
        if (!gang) continue;
        bool taken = false;
        for (std::size_t k = 0; k < n && !taken; k++) taken = std::strcmp(out[k], name) == 0;
        if (taken) continue;
        std::strcpy(out[n++], name);
    }
    return n;
}

}  // namespace zhac_gangs
