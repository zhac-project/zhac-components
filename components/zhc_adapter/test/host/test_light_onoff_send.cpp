// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// W6-T2 phase C: state + brightness in one message to real lights, through tz_send and embedded-zhc's real
// dispatcher and converters (z2m light_onoff_brightness, library W6-T2 phase B), with the hub's interim OFF rule kept
// (phase C amendment, library review I1/I2):
//   generic light (Aqara LGZCDD01LM): {ON, brightness} -> one moveToLevelWithOnOff, the level carried and reported as
//   z2m publishes it (0 -> 1, 255 -> 254, brightness_percent mapped); {OFF, brightness} -> Off only, the brightness
//   void (not mirrored); {brightness} alone -> moveToLevelWithOnOff, as before, mirrored as given;
//   Tuya DP dimmer (_TZE200_0hb4rdnp): {ON, brightness} -> both datapoints, each as given; {OFF, brightness} -> the
//   state datapoint only (the hub's OFF rule; z2m sends both datapoints: a known residual).
// Built with the registry (it links the definitions): -DZHAC_ADAPTER_REGISTRY_TEST=ON.
#include <cstdio>
#include <vector>

#include "tz_send.hpp"
#include "zhc/runtime/store.hpp"

namespace zhc::devices::lumi { extern const zhc::PreparedDefinition kDefLGZCDD01LM; }
namespace zhc::devices::tuya { extern const zhc::PreparedDefinition kDefGen__TZE200_0hb4rdnp; }

static int g_fail = 0;
static void expect(const char* what, bool ok) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

namespace {
using zhac_tz::Item;
using zhac_tz::Outcome;
using zhac_tz::Status;

struct Frame { std::size_t i; std::uint16_t cluster; std::vector<std::uint8_t> b; };
std::vector<Frame> g_sent;

void run(const zhc::PreparedDefinition& def, const Item* m, std::size_t n, Outcome* out) {
    static zhc::RuntimeStore<4> store;
    g_sent.clear();
    zhac_tz::send_message(m, n, out,
        [](std::string_view&) -> std::uint8_t { return 1; },
        [&](zhc::RuntimeContext& ctx) { ctx.store = &store; ctx.store_get = &zhc::RuntimeStore<4>::get; ctx.device_index = 1; },
        [&](const zhc::PreparedDefinition*& used, std::string_view k, const zhc::Value& v, zhc::RuntimeContext& ctx,
            std::span<std::uint8_t> f) {
            const auto r = zhc::dispatch_to_zigbee(def, k, v, ctx, f);
            if (r.ok) used = &def;
            return r;
        },
        [](std::size_t i, std::uint8_t, const zhc::TzDispatchResult& r, std::uint8_t* f, std::uint8_t, std::uint32_t) {
            g_sent.push_back({i, r.cluster_id, std::vector<std::uint8_t>(f, f + r.frame_size)});
            return true;
        },
        [](const zhc::PreparedDefinition&, const zhc::Value&) -> std::int32_t { return -1; });
    for (const auto& f : g_sent) {
        std::printf("  key %zu cl 0x%04x:", f.i, f.cluster);
        for (auto b : f.b) std::printf(" %02x", b);
        std::printf("\n");
    }
}
zhc::Value u(std::uint64_t v) { zhc::Value x{}; x.type = zhc::ValueType::Uint; x.u = v; return x; }
zhc::Value s(const char* v) { zhc::Value x{}; x.type = zhc::ValueType::StringRef; x.str = v; return x; }
// Its own frame or carried by the sibling's: the library takes either key first (brightness_percent has no writer
// of its own: state's frame carries it).
bool went(Status st) { return st == Status::Sent || st == Status::Carried; }
}  // namespace

int main() {
    const zhc::PreparedDefinition& light = zhc::devices::lumi::kDefLGZCDD01LM;
    const zhc::PreparedDefinition& tdim = zhc::devices::tuya::kDefGen__TZE200_0hb4rdnp;
    Outcome out[2];
    struct OnCase { const char* key; std::uint64_t v; std::uint8_t sent; };
    for (const OnCase& c : {OnCase{"brightness", 100, 100}, OnCase{"brightness", 0, 1}, OnCase{"brightness", 255, 254},
                            OnCase{"brightness_percent", 50, 128}, OnCase{"brightness_percent", 100, 254}}) {
        const Item m[] = {{c.key, u(c.v)}, {"state", s("ON")}};
        run(light, m, 2, out);
        char what[128];
        std::snprintf(what, sizeof(what), "generic light {ON, %s %u}: one moveToLevelWithOnOff %u, reported as level %u",
                      c.key, unsigned(c.v), unsigned(c.sent), unsigned(c.sent));
        expect(what, g_sent.size() == 1 && g_sent[0].cluster == 0x0008 && g_sent[0].b.size() >= 4 &&
                         g_sent[0].b[2] == 0x04 && g_sent[0].b[3] == c.sent && went(out[0].status) && went(out[1].status) &&
                         out[0].level == c.sent && out[1].level == -1);
    }
    {
        const Item m[] = {{"state", s("OFF")}, {"brightness", u(100)}};
        run(light, m, 2, out);
        expect("generic light {OFF, brightness 100}: Off only", g_sent.size() == 1 && g_sent[0].cluster == 0x0006 &&
                                                                    g_sent[0].b.size() == 3 && g_sent[0].b[2] == 0x00);
        expect("  the brightness is void: not mirrored (z2m publishes the state only)",
               out[0].status == Status::Sent && out[1].status == Status::Ignored && out[1].level == -1);
    }
    {
        const Item m[] = {{"brightness", u(255)}};
        run(light, m, 1, out);
        expect("generic light {brightness 255} alone: unchanged, no level to report",
               g_sent.size() == 1 && g_sent[0].cluster == 0x0008 && out[0].status == Status::Sent && out[0].level == -1);
    }
    // Tuya frame: ZCL header (3) | seq (2) | dp id | type | len (2) | data.
    {
        const Item m[] = {{"state", s("ON")}, {"brightness", u(255)}};
        run(tdim, m, 2, out);
        expect("Tuya DP dimmer {ON, brightness 255}: both datapoints, each its own frame, the value as given",
               g_sent.size() == 2 && g_sent[0].b.size() > 5 && g_sent[1].b.size() > 5 && g_sent[0].b[5] == 1 &&
                   g_sent[1].b[5] == 2 && out[0].status == Status::Sent && out[1].status == Status::Sent &&
                   out[1].level == -1);
    }
    {
        const Item m[] = {{"state", s("OFF")}, {"brightness", u(100)}};
        run(tdim, m, 2, out);
        expect("Tuya DP dimmer {OFF, brightness 100}: the state datapoint only (hub OFF rule; z2m sends both)",
               g_sent.size() == 1 && g_sent[0].cluster == 0xEF00 && g_sent[0].b.size() > 5 && g_sent[0].b[5] == 1 &&
                   out[1].status == Status::Ignored);
    }
    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
