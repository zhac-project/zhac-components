// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Inovelli VZM36 (canopy module: light on endpoint 1, fan on endpoint 2) through the hub's own set path: the key's
// `_<label>` picks the endpoint (zhac_gangs::route_endpoint, as zhac_adapter_send_message routes), the library's real
// definition encodes, and the frame goes to that endpoint with that endpoint's words (round 2026-12-07 W6-B8;
// W6-T7b4 review m-6: z2m's `smartBulbMode_2 = "Smart Fan Mode"` -> endpoint 2, attribute 0x0034 = 1).
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "onoff_gangs.hpp"
#include "tz_send.hpp"

namespace zhc::devices::inovelli { extern const zhc::PreparedDefinition kDef_VZM36; }

static int g_fail = 0;
static void expect(const char* what, bool ok) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

namespace {
struct Sent { std::uint8_t ep; std::uint16_t cluster; std::vector<std::uint8_t> bytes; };
std::vector<Sent> g_sent;

zhac_tz::Status set(const char* key, const char* word) {
    const zhc::PreparedDefinition& def = zhc::devices::inovelli::kDef_VZM36;
    zhc::Value v{};
    v.type = zhc::ValueType::StringRef;
    v.str = word;
    const zhac_tz::Item items[] = {{key, v}};
    zhac_tz::Outcome out[1];
    g_sent.clear();
    zhac_tz::send_message(items, 1, out,
        [&](std::string_view& k) { return zhac_gangs::route_endpoint(k, def, 1); },
        [](zhc::RuntimeContext&) {},
        [&](const zhc::PreparedDefinition*& used, std::string_view k, const zhc::Value& val, zhc::RuntimeContext& ctx,
            std::span<std::uint8_t> frame) {
            const auto r = zhc::dispatch_to_zigbee(used ? *used : def, k, val, ctx, frame);
            if (r.ok && !used) used = &def;
            return r;
        },
        [](std::size_t, std::uint8_t ep, const zhc::TzDispatchResult& r, std::uint8_t* f, std::uint8_t, std::uint32_t) {
            g_sent.push_back({ep, r.cluster_id, std::vector<std::uint8_t>(f, f + r.frame_size)});
            return true;
        },
        [](const zhc::PreparedDefinition&, const zhc::Value&) -> std::int32_t { return -1; });
    return out[0].status;
}

// Manufacturer-specific global Write Attributes, Inovelli code 0x122F, ending in attribute `attr`, type 0x10 (bool)
// and `value`.
bool write_of(const Sent& s, std::uint16_t attr, std::uint8_t value) {
    const auto& b = s.bytes;
    return b.size() >= 9 && (b[0] & 0x07) == 0x04 && b[1] == 0x2F && b[2] == 0x12 && b[4] == 0x02 &&
           b[b.size() - 4] == static_cast<std::uint8_t>(attr) && b[b.size() - 3] == static_cast<std::uint8_t>(attr >> 8) &&
           b[b.size() - 2] == 0x10 && b[b.size() - 1] == value;
}
}  // namespace

int main() {
    expect("smartBulbMode_2 = \"Smart Fan Mode\" -> endpoint 2, 0xFC31 attr 0x0034 = 1",
           set("smartBulbMode_2", "Smart Fan Mode") == zhac_tz::Status::Sent && g_sent.size() == 1 &&
               g_sent[0].ep == 2 && g_sent[0].cluster == 0xFC31 && write_of(g_sent[0], 0x0034, 1));
    expect("smartBulbMode_1 = \"Smart Bulb Mode\" -> endpoint 1, attr 0x0034 = 1",
           set("smartBulbMode_1", "Smart Bulb Mode") == zhac_tz::Status::Sent && g_sent.size() == 1 &&
               g_sent[0].ep == 1 && write_of(g_sent[0], 0x0034, 1));
    expect("endpoint 2's word on endpoint 1 is refused, nothing sent",
           set("smartBulbMode_1", "Smart Fan Mode") == zhac_tz::Status::Failed && g_sent.empty());
    expect("outputMode_2 = \"Exhaust Fan (On/Off)\" -> endpoint 2, attr 0x0102 = 1",
           set("outputMode_2", "Exhaust Fan (On/Off)") == zhac_tz::Status::Sent && g_sent.size() == 1 &&
               g_sent[0].ep == 2 && write_of(g_sent[0], 0x0102, 1));
    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
