// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// W6-T2 fix round 1 (review I1): {color_temp, brightness} to a real Tuya led_control light (Lidl Livarno light bar,
// 14149505L/14149506L_2) through tz_send and embedded-zhc's real dispatcher and converter. z2m sorts brightness
// first (publish.ts lead keys), led_control takes color_temp with it (one converter call) and sends three frames:
// tuyaRgbMode 0, moveToColorTemp, moveToLevel at the message's brightness. Built with the registry (it links the
// definitions): -DZHAC_ADAPTER_REGISTRY_TEST=ON.
#include <cstdio>
#include <vector>

#include "definitions/_generic/_shared.hpp"   // color_temp_to_send
#include "tz_send.hpp"
#include "zhc/runtime/store.hpp"

namespace zhc::devices::tuya { extern const zhc::PreparedDefinition kDef_14149505L_14149506L_2; }

static int g_fail = 0;
static void expect(const char* what, bool ok) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

int main() {
    static zhc::RuntimeStore<4> store;
    const zhc::PreparedDefinition& def = zhc::devices::tuya::kDef_14149505L_14149506L_2;
    struct Frame { std::size_t i; std::uint16_t cluster; std::vector<std::uint8_t> b; bool main; };
    std::vector<Frame> sent;
    auto run = [&](const zhac_tz::Item* m, std::size_t n, zhac_tz::Outcome* out) {
        sent.clear();
        zhac_tz::send_message(m, n, out,
            [](std::string_view&) -> std::uint8_t { return 1; },
            [&](zhc::RuntimeContext& ctx) { ctx.store = &store; ctx.store_get = &zhc::RuntimeStore<4>::get; ctx.device_index = 1; },
            [&](const zhc::PreparedDefinition*& used, std::string_view k, const zhc::Value& v, zhc::RuntimeContext& ctx,
                std::span<std::uint8_t> f) {
                const auto r = zhc::dispatch_to_zigbee(def, k, v, ctx, f);
                if (r.ok) used = &def;
                return r;
            },
            [&](std::size_t i, std::uint8_t, const zhc::TzDispatchResult& r, std::uint8_t* f, std::uint8_t fi, std::uint32_t) {
                const bool main = fi == 0;
                sent.push_back({i, r.cluster_id, std::vector<std::uint8_t>(f, f + r.frame_size), main});
                return true;
            },
            [](const zhc::PreparedDefinition& d, const zhc::Value& v) { return zhc::generic::color_temp_to_send(d, v); });
    };
    zhc::Value ct{};  ct.type = zhc::ValueType::Uint;  ct.u = 300;
    zhc::Value bri{}; bri.type = zhc::ValueType::Uint; bri.u = 150;
    const zhac_tz::Item m[] = {{"color_temp", ct}, {"brightness", bri}};
    zhac_tz::Outcome out[2];
    run(m, 2, out);
    for (const auto& f : sent) {
        std::printf("  key %zu cl 0x%04x%s:", f.i, f.cluster, f.main ? " (main)" : "");
        for (auto b : f.b) std::printf(" %02x", b);
        std::printf("\n");
    }
    expect("led_control {color_temp 300, brightness 150}: three frames, as z2m", sent.size() == 3);
    expect("  the colour-temperature command once, from brightness's converter call",
           sent.size() == 3 && sent[1].main && sent[1].i == 1 && sent[1].b.size() >= 5 && sent[1].b[2] == 0x0A &&
               sent[1].b[3] == 0x2C && sent[1].b[4] == 0x01);
    expect("  then moveToLevel at the message's brightness (150, not the kept 100)",
           sent.size() == 3 && sent[2].cluster == 0x0008 && sent[2].b.size() >= 4 && sent[2].b[3] == 150);
    expect("  color_temp carried, its mireds mirrored", out[0].status == zhac_tz::Status::Carried && out[0].ct_mireds == 300);
    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
