// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// One set message through the library's real dispatcher (src/tz_send.hpp; round 2026-12-07 W6-T2): several keys,
// one converter call where a converter carries its siblings; the extra frames a converter asks for, in order; a
// key kept without a frame; z2m's key order; the colour-temperature mirror.
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <cstring>
#include <string>
#include <vector>

#include "tz_send.hpp"

static int g_fail = 0;
static void expect(const char* what, bool ok) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

namespace {
using zhac_tz::Item;
using zhac_tz::Outcome;
using zhac_tz::Status;

zhc::Value u(std::uint64_t v) { zhc::Value x{}; x.type = zhc::ValueType::Uint; x.u = v; return x; }
zhc::Value s(const char* v) { zhc::Value x{}; x.type = zhc::ValueType::StringRef; x.str = v; return x; }

bool frame(std::span<std::uint8_t> out, std::size_t& n, std::uint8_t cmd, std::uint8_t a = 0) {
    out[0] = 0x11; out[1] = 0x00; out[2] = cmd; out[3] = a;
    n = 4;
    return true;
}

// What the converters saw.
int g_msg_count = -1;
int g_tz_endpoint = -1;
int g_style_seen = -1;

// Hue-like gradient: one frame with the style, from either key (z2m gradient + gradient_style).
bool tz_gradient(std::string_view key, const zhc::Value& in, const zhc::TzConverter&, const zhc::PreparedDefinition&,
                 zhc::RuntimeContext& ctx, std::span<std::uint8_t> out, std::size_t& n) {
    g_msg_count = ctx.tz_message_count;
    g_tz_endpoint = ctx.tz_endpoint;
    const zhc::Value* style = key == "gradient_style" ? &in : zhc::tz_take(ctx, "gradient_style");
    if (key == "gradient_style") (void)zhc::tz_take(ctx, "gradient");
    g_style_seen = style ? static_cast<int>(style->u) : -1;
    return frame(out, n, 0x4C, style ? static_cast<std::uint8_t>(style->u) : 0xFF);
}
// Three frames: 0x41 before, 0x40 main, 0x42 after on genIdentify (Hue stop + identify stop).
bool tz_effect(std::string_view, const zhc::Value&, const zhc::TzConverter&, const zhc::PreparedDefinition&,
               zhc::RuntimeContext& ctx, std::span<std::uint8_t> out, std::size_t& n) {
    if (ctx.tz_frame == 1) return frame(out, n, 0x41);
    if (ctx.tz_frame == 2) { ctx.tz_cluster_override = 0x0003; return frame(out, n, 0x42); }
    ctx.tz_frames_before = 1;
    ctx.tz_frames_after  = 1;
    return frame(out, n, 0x40);
}
bool tz_kept(std::string_view, const zhc::Value&, const zhc::TzConverter&, const zhc::PreparedDefinition&,
             zhc::RuntimeContext&, std::span<std::uint8_t>, std::size_t& n) {
    n = 0;
    return true;
}
bool tz_plain(std::string_view key, const zhc::Value& in, const zhc::TzConverter&, const zhc::PreparedDefinition&,
              zhc::RuntimeContext&, std::span<std::uint8_t> out, std::size_t& n) {
    if (in.type != zhc::ValueType::Uint && in.type != zhc::ValueType::StringRef) return false;
    return frame(out, n, key == "state" ? 0x01 : 0x00, in.type == zhc::ValueType::Uint ? static_cast<std::uint8_t>(in.u) : 0);
}
// moveToColorTemp; brightness with color_temp in the message makes the colour-temperature frame (led_control:
// RGB-mode switch 0xF0 before it, moveToLevel after it).
bool tz_ct(std::string_view key, const zhc::Value& in, const zhc::TzConverter&, const zhc::PreparedDefinition&,
           zhc::RuntimeContext& ctx, std::span<std::uint8_t> out, std::size_t& n) {
    const zhc::Value* ct = key == "color_temp" ? &in : zhc::tz_take(ctx, "color_temp");
    if (!ct) return frame(out, n, 0x00, static_cast<std::uint8_t>(in.u));   // moveToLevel
    if (ctx.tz_frame == 1) return frame(out, n, 0xF0);
    if (ctx.tz_frame == 2) { ctx.tz_cluster_override = 0x0008; return frame(out, n, 0x00, key == "brightness" ? static_cast<std::uint8_t>(in.u) : 0x55); }
    ctx.tz_frames_before = 1;
    ctx.tz_frames_after  = 1;
    return frame(out, n, 0x0A, static_cast<std::uint8_t>(ct->type == zhc::ValueType::Uint ? ct->u : 0));
}

// A Slacky thermostat's 10-transition heat + cool schedule: one 66-byte Tuya setData (W6-B1); refused when the
// buffer it is given cannot hold it, as the library's encoders do.
bool tz_schedule(std::string_view, const zhc::Value&, const zhc::TzConverter&, const zhc::PreparedDefinition&,
                 zhc::RuntimeContext&, std::span<std::uint8_t> out, std::size_t& n) {
    if (out.size() < 66) return false;
    for (std::size_t i = 0; i < 66; ++i) out[i] = static_cast<std::uint8_t>(i);
    out[0] = 0x11; out[1] = 0x00; out[2] = 0x00;
    n = 66;
    return true;
}
// A Shelly Gen4 RPC as the library sends it (W6-H H3): txCtl as the main frame, then the JSON in chunks as after-frames,
// all with APS profile 0xC001 (W6-B fix round 2, I-A). g_rpc_tag marks this call's frames.
thread_local std::uint8_t g_rpc_tag = 0;
bool tz_rpc(std::string_view, const zhc::Value&, const zhc::TzConverter&, const zhc::PreparedDefinition&,
            zhc::RuntimeContext& ctx, std::span<std::uint8_t> out, std::size_t& n) {
    if (ctx.tz_frame == 0) ctx.tz_frames_after = 3;
    return frame(out, n, static_cast<std::uint8_t>(0xA0 + ctx.tz_frame), g_rpc_tag);
}
constexpr zhc::TzConverter kGradient{"gradient", "manuSpecificPhilips2", 0xFC03, 0, &tz_gradient, nullptr};
constexpr zhc::TzConverter kStyle{"gradient_style", "manuSpecificPhilips2", 0xFC03, 0, &tz_gradient, nullptr};
constexpr zhc::TzConverter kEffect{"effect", "manuSpecificPhilips2", 0xFC03, 0, &tz_effect, nullptr};
constexpr zhc::TzConverter kKept{"sensor_mode", "genBasic", 0x0000, 0, &tz_kept, nullptr};
constexpr zhc::TzConverter kState{"state", "genOnOff", 0x0006, 0, &tz_plain, nullptr};
constexpr zhc::TzConverter kLevel{"level", "genLevelCtrl", 0x0008, 0, &tz_plain, nullptr};
constexpr zhc::TzConverter kCtKey{"color_temp", "lightingColorCtrl", 0x0300, 0, &tz_ct, nullptr};
constexpr zhc::TzConverter kCtBri{"brightness", "lightingColorCtrl", 0x0300, 0, &tz_ct, nullptr};
constexpr zhc::TzConverter kPct{"brightness_percent", "genLevelCtrl", 0x0008, 0, &tz_plain, nullptr};
constexpr zhc::TzConverter kSchedule{"schedule", "manuSpecificTuya", 0xEF00, 0, &tz_schedule, nullptr};
constexpr zhc::TzConverter kRpc{"switch_type", "shellyRpc", 0xFC01, 0, &tz_rpc, nullptr, 239, 0xC001};
const zhc::TzConverter* const kTz[] = {&kGradient, &kStyle, &kEffect, &kKept, &kState, &kLevel, &kCtKey, &kCtBri, &kPct,
                                       &kSchedule, &kRpc};
// A generic light as the library's W6-T2 phase B writers: state takes brightness / brightness_percent and brightness
// takes state, into one moveToLevelWithOnOff (0x04) on genLevelCtrl on ON, an Off (0x00) on genOnOff on OFF;
// brightness alone is moveToLevelWithOnOff. brightness_percent has no writer of its own (state's frame carries it).
// The level in the frame is the one z2m's light_onoff_brightness sends: a percent mapped 0-100 -> 0-255, 255 -> 254,
// 0 -> 1, and 1 -> 2 for a light that turns off at 1 (g_turns_off_at_1, z2m meta turnsOffAtBrightness1). A bool
// state true is ON.
bool g_turns_off_at_1 = false;
std::uint8_t sent_level(const char* key, const zhc::Value& v) {
    std::int32_t l = zhac_tz::on_level(key, v);
    if (l == 1 && g_turns_off_at_1) l = 2;
    return static_cast<std::uint8_t>(l);
}
bool tz_light(std::string_view key, const zhc::Value& in, const zhc::TzConverter&, const zhc::PreparedDefinition&,
              zhc::RuntimeContext& ctx, std::span<std::uint8_t> out, std::size_t& n) {
    const zhc::Value* st = key == "state" ? &in : zhc::tz_take(ctx, "state");
    const char* lkey = key != "state" ? (key == "brightness" ? "brightness" : "brightness_percent") : "brightness";
    const zhc::Value* lvl = key != "state" ? &in : zhc::tz_take(ctx, "brightness");
    if (!lvl && (lvl = zhc::tz_take(ctx, "brightness_percent"))) lkey = "brightness_percent";
    const bool on = st && (st->type == zhc::ValueType::Bool ? st->b
                                                            : st->type == zhc::ValueType::StringRef && (st->str[1] | 0x20) == 'n');
    if (lvl && (!st || on)) {
        ctx.tz_cluster_override = 0x0008;
        return frame(out, n, 0x04, sent_level(lkey, *lvl));
    }
    ctx.tz_cluster_override = 0x0006;
    return frame(out, n, on ? 0x01 : 0x00);
}
constexpr zhc::TzConverter kLightState{"state", "genOnOff", 0x0006, 0, &tz_light, nullptr};
constexpr zhc::TzConverter kLightBri{"brightness", "genLevelCtrl", 0x0008, 0, &tz_light, nullptr};
const zhc::TzConverter* const kLightTz[] = {&kLightState, &kLightBri};
constexpr zhc::EndpointLabel kMap[] = {{"l1", 11}, {"l2", 12}};
zhc::PreparedDefinition make_def() {
    zhc::PreparedDefinition d{};
    d.to_zigbee = kTz;
    d.to_zigbee_count = sizeof(kTz) / sizeof(kTz[0]);
    return d;
}
const zhc::PreparedDefinition kDef = make_def();
zhc::PreparedDefinition make_light() {
    zhc::PreparedDefinition d{};
    d.to_zigbee = kLightTz;
    d.to_zigbee_count = sizeof(kLightTz) / sizeof(kLightTz[0]);
    return d;
}
const zhc::PreparedDefinition kLight = make_light();
const zhc::PreparedDefinition* g_def = &kDef;   // the definition run() dispatches to

struct Sent { std::size_t i; std::uint8_t ep; std::uint16_t cluster; std::uint8_t cmd; std::size_t size; bool main; std::uint8_t a; };
std::vector<Sent> g_sent;
std::vector<std::uint16_t> g_profiles;
bool g_send_ok = true;
bool g_main_fails = false;   // the radio refuses main frames only
int  g_fail_at = -1;         // the radio refuses (or nobody answers) the n-th frame of a run, 0-based; -1 none

void run(const Item* items, std::size_t n, Outcome* out) {
    g_sent.clear();
    g_profiles.clear();
    g_msg_count = -1;
    zhac_tz::send_message(items, n, out,
        [](std::string_view& k) -> std::uint8_t {
            for (const auto& l : kMap) {
                const std::string suffix = std::string("_") + l.label;
                if (k.size() > suffix.size() && k.ends_with(suffix)) { k.remove_suffix(suffix.size()); return l.endpoint; }
            }
            return 1;
        },
        [](zhc::RuntimeContext& ctx) { ctx.device_index = 7; },
        [](const zhc::PreparedDefinition*& def, std::string_view k, const zhc::Value& v, zhc::RuntimeContext& ctx,
           std::span<std::uint8_t> f) {
            const zhc::PreparedDefinition& d = def ? *def : *g_def;
            const auto r = zhc::dispatch_to_zigbee(d, k, v, ctx, f);
            if (r.ok && !def) def = &d;
            return r;
        },
        [](std::size_t i, std::uint8_t ep, const zhc::TzDispatchResult& r, std::uint8_t* f, bool main) {
            g_sent.push_back({i, ep, r.cluster_id, r.frame_size ? f[2] : std::uint8_t{0}, r.frame_size, main,
                              r.frame_size > 3 ? f[3] : std::uint8_t{0}});
            g_profiles.push_back(r.profile_id);
            return g_send_ok && !(main && g_main_fails) && static_cast<int>(g_sent.size()) - 1 != g_fail_at;
        },
        [](const zhc::PreparedDefinition&, const zhc::Value& v) -> std::int32_t {
            return v.type == zhc::ValueType::Uint ? static_cast<std::int32_t>(v.u) + 1000 : -1;
        });
}
}  // namespace

int main() {
    Outcome out[zhac_tz::kMaxKeys + 1];

    {   // Two keys, one converter call: gradient carries gradient_style.
        const Item m[] = {{"gradient", u(3)}, {"gradient_style", u(2)}};
        run(m, 2, out);
        expect("gradient + gradient_style: one frame", g_sent.size() == 1 && g_sent[0].cmd == 0x4C && g_sent[0].main);
        expect("the converter saw both keys and took the style", g_msg_count == 2 && g_style_seen == 2);
        expect("gradient sent, gradient_style carried by its frame",
               out[0].status == Status::Sent && out[1].status == Status::Carried);
    }
    {   // From the other key: the style first.
        const Item m[] = {{"gradient_style", u(1)}, {"gradient", u(3)}};
        run(m, 2, out);
        expect("gradient_style first: still one frame, gradient carried",
               g_sent.size() == 1 && out[0].status == Status::Sent && out[1].status == Status::Carried);
    }
    {   // One key: no message for the converter (a host sending one key per call).
        const Item m[] = {{"gradient", u(3)}};
        run(m, 1, out);
        expect("a single key: no sibling list", g_msg_count == 0 && g_style_seen == -1 && g_sent.size() == 1);
    }
    {   // Endpoint groups: siblings only on the same endpoint.
        const Item m[] = {{"gradient_l1", u(3)}, {"gradient_style_l2", u(2)}};
        run(m, 2, out);
        expect("keys for two endpoints: two frames, one per endpoint",
               g_sent.size() == 2 && g_sent[0].ep == 11 && g_sent[1].ep == 12);
        expect("each converter saw only its endpoint's key, and was told the endpoint",
               g_msg_count == 1 && g_tz_endpoint == 12);
        expect("both sent on their own", out[0].status == Status::Sent && out[1].status == Status::Sent);
    }
    {   // Several frames: before, main, after; same endpoint; the cluster an extra frame names.
        const Item m[] = {{"effect_l2", s("stop_effect")}};
        run(m, 1, out);
        expect("effect: three frames in order 0x41, 0x40, 0x42",
               g_sent.size() == 3 && g_sent[0].cmd == 0x41 && g_sent[1].cmd == 0x40 && g_sent[2].cmd == 0x42);
        expect("only the middle one is the main frame",
               g_sent.size() == 3 && !g_sent[0].main && g_sent[1].main && !g_sent[2].main);
        expect("all to the key's endpoint; the after-frame on genIdentify",
               g_sent.size() == 3 && g_sent[0].ep == 12 && g_sent[1].ep == 12 && g_sent[2].ep == 12 &&
               g_sent[0].cluster == 0xFC03 && g_sent[2].cluster == 0x0003);
        expect("effect sent", out[0].status == Status::Sent);
    }
    {   // A setting kept without a frame.
        const Item m[] = {{"sensor_mode", s("auto")}, {"level", u(5)}};
        run(m, 2, out);
        expect("kept key: handed over with no frame, no extras", g_sent.size() == 2 && g_sent[0].size == 0 &&
               g_sent[0].main && g_sent[1].cmd == 0x00);
        expect("kept, then sent", out[0].status == Status::Kept && out[1].status == Status::Sent);
    }
    {   // No converter for a key: that key fails, the others go.
        const Item m[] = {{"nonsense", u(1)}, {"level", u(5)}};
        run(m, 2, out);
        expect("unknown key failed, the other sent",
               out[0].status == Status::Failed && out[1].status == Status::Sent && g_sent.size() == 1);
    }
    {   // The radio refuses: the frame's carried siblings fail with it.
        g_send_ok = false;
        const Item m[] = {{"gradient", u(3)}, {"gradient_style", u(2)}};
        run(m, 2, out);
        g_send_ok = true;
        expect("send failed: the key and the one it carried fail",
               out[0].status == Status::Failed && out[1].status == Status::Failed);
    }
    {   // z2m's order: state first, or last when it is OFF.
        const Item on[] = {{"level", u(5)}, {"state", s("ON")}};
        run(on, 2, out);
        expect("state ON goes first", g_sent.size() == 2 && g_sent[0].i == 1 && g_sent[1].i == 0);
        const Item off[] = {{"state", s("off")}, {"level", u(5)}};
        run(off, 2, out);
        expect("state OFF goes last", g_sent.size() == 2 && g_sent[0].i == 1 && g_sent[1].i == 0);
        expect("outcomes stay with their keys", out[0].status == Status::Sent && out[1].status == Status::Sent);
    }
    {   // Colour temperature: the mireds the light holds, for the color_temp key, whoever sent the frame.
        const Item ct[] = {{"color_temp", u(250)}};
        run(ct, 1, out);
        expect("color_temp alone: mirrored through the hook", out[0].ct_mireds == 1250);
        const Item both[] = {{"brightness", u(200)}, {"color_temp", u(300)}};
        run(both, 2, out);
        expect("brightness carrying color_temp: one frame set (mode, moveToColorTemp, moveToLevel)",
               g_sent.size() == 3 && g_sent[1].cmd == 0x0A && g_sent[1].main);
        expect("color_temp gets the mireds, brightness none",
               out[1].ct_mireds == 1300 && out[0].ct_mireds == -1 && out[1].status == Status::Carried);
        const Item bri[] = {{"brightness", u(200)}};
        run(bri, 1, out);
        expect("brightness alone (moveToLevel): no colour temperature", out[0].ct_mireds == -1);
    }
    {   // Fix round 1 I1: z2m's lead keys are state, brightness, brightness_percent (publish.ts). {color_temp,
        // brightness} on a led_control light: brightness first, ONE converter call carries color_temp -- z2m's three
        // frames (RGB-mode switch, moveToColorTemp, moveToLevel at the message's brightness), not six.
        const Item m[] = {{"color_temp", u(300)}, {"brightness", u(100)}};
        run(m, 2, out);
        expect("color_temp before brightness: brightness leads, three frames in z2m's order",
               g_sent.size() == 3 && g_sent[0].i == 1 && g_sent[0].cmd == 0xF0 && g_sent[1].cmd == 0x0A &&
                   g_sent[2].cmd == 0x00 && g_sent[2].cluster == 0x0008 && g_sent[2].a == 100);
        expect("  color_temp carried by brightness's frame, mireds mirrored",
               out[0].status == Status::Carried && out[1].status == Status::Sent && out[0].ct_mireds == 1300);
        const Item pct[] = {{"color_temp", u(300)}, {"brightness_percent", u(40)}, {"state", s("ON")}};
        run(pct, 3, out);
        expect("brightness_percent and state lead too (in message order, then color_temp's three frames)",
               g_sent.size() == 5 && g_sent[0].i == 1 && g_sent[0].cmd == 0x00 && g_sent[0].a == 40 && g_sent[1].i == 2 &&
                   g_sent[2].i == 0 && g_sent[3].i == 0 && g_sent[3].cmd == 0x0A && g_sent[4].i == 0);
        const Item pct_only[] = {{"color_temp", u(300)}, {"brightness_percent", u(40)}};
        run(pct_only, 2, out);
        expect("brightness_percent leads color_temp without a state", g_sent.size() == 4 && g_sent[0].i == 1 &&
                                                                       g_sent[1].i == 0 && g_sent[2].cmd == 0x0A);
    }
    {   // Fix round 1 I2 (interim, until the library's state converter takes brightness as z2m's
        // light_onoff_brightness does): OFF + brightness is Off and nothing else -- never a level command that would
        // switch the light on first.
        const Item m[] = {{"brightness", u(128)}, {"state", s("OFF")}};
        run(m, 2, out);
        expect("OFF + brightness: only the Off frame", g_sent.size() == 1 && g_sent[0].i == 1 && g_sent[0].cmd == 0x01);
        expect("  brightness has no effect of its own (as z2m: not sent, not mirrored)",
               out[1].status == Status::Sent && out[0].status == Status::Ignored);
        const Item other_ep[] = {{"brightness_l2", u(128)}, {"state_l1", s("OFF")}};
        run(other_ep, 2, out);
        expect("  a brightness for another endpoint still goes", g_sent.size() == 2);
    }
    {   // Phase C (library review I1/I2): a level the state's ON frame carried is reported as z2m publishes it
        // (light_onoff_brightness: 0 -> 1, 255 -> 254, brightness_percent mapped 0-100 -> 0-255 rounded, then 255 ->
        // 254), whichever of the two keys' converters made the frame; anything else reports no level.
        g_def = &kLight;
        struct C { const char* key; std::uint64_t v; std::int32_t level; };
        bool all = true;
        for (const C& c : {C{"brightness", 100, 100}, C{"brightness", 0, 1}, C{"brightness", 255, 254},
                           C{"brightness_percent", 50, 128}, C{"brightness_percent", 0, 1}, C{"brightness_percent", 100, 254},
                           C{"brightness_percent", 1, 3}}) {
            const Item m[] = {{c.key, u(c.v)}, {"state", s("on")}};
            run(m, 2, out);
            const bool ok = g_sent.size() == 1 && out[0].status != Status::Failed && out[1].status != Status::Failed &&
                            out[0].level == c.level && out[1].level == -1;
            if (!ok) std::printf("  %s %u: level %d\n", c.key, unsigned(c.v), int(out[0].level));
            all = all && ok;
        }
        expect("ON + level in one frame: the level z2m publishes (0 -> 1, 255 -> 254, percent mapped)", all);
        const Item ep2[] = {{"brightness_l2", u(255)}, {"state_l2", s("ON")}};
        run(ep2, 2, out);
        expect("  per endpoint too (brightness_l2 with state_l2)", g_sent.size() == 1 && out[0].level == 254);
        const Item state_first[] = {{"state", s("ON")}, {"brightness_percent", u(50)}};
        run(state_first, 2, out);
        expect("  a brightness_percent with no writer of its own, carried by state's frame: carried, level 128",
               g_sent.size() == 1 && out[1].status == Status::Carried && out[1].level == 128);
        const Item pct_first[] = {{"brightness_percent", u(50)}, {"state", s("ON")}};
        run(pct_first, 2, out);
        expect("  ... also when it comes first (its own lookup failed, the later frame carried it)",
               g_sent.size() == 1 && out[0].status == Status::Carried && out[0].level == 128);
        const Item other_ep[] = {{"brightness_l2", u(255)}, {"state_l1", s("ON")}};
        run(other_ep, 2, out);
        expect("  a brightness for another endpoint: its own frame, the level it sent",
               g_sent.size() == 2 && out[0].status == Status::Sent && out[0].level == 254);
        const Item alone[] = {{"brightness", u(255)}};
        run(alone, 1, out);
        expect("  brightness alone: the level its frame sent (z2m publishes 254 for 255)",
               out[0].status == Status::Sent && out[0].level == 254);
        // W6-B9 (W6-T2 minor): the level is read from the genLevelCtrl frame that went, not derived again from the
        // value -- a light that turns off at 1 was sent 2 (z2m publishes 2), a bool state true + 255 was sent 254.
        g_turns_off_at_1 = true;
        const Item one[] = {{"brightness", u(1)}, {"state", s("ON")}};
        run(one, 2, out);
        const std::int32_t l1 = out[0].level;
        const Item zero[] = {{"brightness", u(0)}, {"state", s("ON")}};
        run(zero, 2, out);
        const std::int32_t l0 = out[0].level;
        const Item alone1[] = {{"brightness", u(1)}};
        run(alone1, 1, out);
        g_turns_off_at_1 = false;
        expect("  turnsOffAtBrightness1: 1 and 0 with ON, and 1 alone, report the 2 that was sent",
               l1 == 2 && l0 == 2 && out[0].level == 2);
        zhc::Value on_true{};
        on_true.type = zhc::ValueType::Bool;
        on_true.b = true;
        const Item bool_on[] = {{"state", on_true}, {"brightness", u(255)}};
        run(bool_on, 2, out);
        expect("  state true + brightness 255: one frame, the 254 it sent",
               g_sent.size() == 1 && out[1].status == Status::Carried && out[1].level == 254);
        const Item off[] = {{"state", s("OFF")}, {"brightness", u(255)}};
        run(off, 2, out);
        expect("  OFF + brightness: Off only, the brightness void, no level",
               g_sent.size() == 1 && g_sent[0].cmd == 0x00 && out[1].status == Status::Ignored && out[1].level == -1);
        g_def = &kDef;
        const Item apart[] = {{"brightness", u(255)}, {"state", s("ON")}};
        run(apart, 2, out);
        expect("  a light whose state takes no level (each key its own frame): the values as given",
               g_sent.size() == 2 && out[0].status == Status::Sent && out[0].level == -1);
    }
    {   // Fix round 1 (review M3): the main frame refused -> no after-frames (they would act on a failed command).
        g_main_fails = true;
        const Item m[] = {{"effect", s("stop_effect")}};
        run(m, 1, out);
        g_main_fails = false;
        expect("main frame refused: the before-frame went, no after-frame",
               g_sent.size() == 2 && g_sent[0].cmd == 0x41 && g_sent[1].cmd == 0x40 && out[0].status == Status::Failed);
    }
    {   // W6-B1: a 66-byte frame (Slacky 10-transition heat + cool schedule) is encoded and sent whole.
        const Item m[] = {{"schedule", s("x")}};
        run(m, 1, out);
        expect("a 66-byte schedule frame goes whole",
               g_sent.size() == 1 && g_sent[0].size == 66 && g_sent[0].main && out[0].status == Status::Sent);
        expect("  the frame buffer is the largest unfragmented ZCL frame (82 bytes)", zhac_tz::kFrameMax == 82);
    }
    {   // W6-B fix round 2 (I-A): a Shelly RPC (profile 0xC001) goes txCtl, chunk 1, 2, 3 in order, every frame with the
        // profile; a frame that fails (refused, or not answered: send_encoded waits for its Write Attributes Response)
        // fails the key and stops the rest -- no state is mirrored for a Failed key.
        const Item m[] = {{"switch_type", s("momentary")}};
        run(m, 1, out);
        expect("RPC: txCtl then three chunks, in order, profile 0xC001 on each",
               out[0].status == Status::Sent && g_sent.size() == 4 && g_sent[0].cmd == 0xA0 && g_sent[1].cmd == 0xA1 &&
                   g_sent[3].cmd == 0xA3 && g_profiles == std::vector<std::uint16_t>(4, 0xC001));
        g_fail_at = 2;   // chunk 2
        run(m, 1, out);
        g_fail_at = -1;
        expect("RPC: chunk 2 fails -> the key fails, chunk 3 is not sent",
               out[0].status == Status::Failed && g_sent.size() == 3);
        // A plain converter's extra frame stays best effort (a Hue identify stop).
        const Item e[] = {{"effect", s("stop_effect")}};
        g_fail_at = 2;
        run(e, 1, out);
        g_fail_at = -1;
        expect("a plain converter's failed after-frame: the key still sent", out[0].status == Status::Sent);
    }
    {   // I-A: two RPCs to Shelly devices from two tasks at once never interleave: one RPC at a time, hub-wide.
        std::mutex mu;
        std::vector<std::uint8_t> order;   // the tags, in the order frames went out
        auto rpc_thread = [&](std::uint8_t tag) {
            const Item m[] = {{"switch_type", s("momentary")}};
            Outcome o[1];
            zhac_tz::send_message(m, 1, o,
                [](std::string_view& k) -> std::uint8_t { (void)k; return 239; },
                [](zhc::RuntimeContext&) {},
                [tag](const zhc::PreparedDefinition*& def, std::string_view k, const zhc::Value& v, zhc::RuntimeContext& ctx,
                      std::span<std::uint8_t> f) {
                    g_rpc_tag = tag;
                    const zhc::PreparedDefinition& d = def ? *def : kDef;
                    const auto r = zhc::dispatch_to_zigbee(d, k, v, ctx, f);
                    if (r.ok && !def) def = &d;
                    return r;
                },
                [&](std::size_t, std::uint8_t, const zhc::TzDispatchResult&, std::uint8_t* f, bool) {
                    { std::lock_guard<std::mutex> l(mu); order.push_back(f[3]); }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));   // the device's answer takes a while
                    return true;
                },
                [](const zhc::PreparedDefinition&, const zhc::Value&) -> std::int32_t { return -1; });
        };
        std::thread a(rpc_thread, std::uint8_t{1}), b(rpc_thread, std::uint8_t{2});
        a.join();
        b.join();
        bool apart = order.size() == 8;
        for (std::size_t k = 1; apart && k < 4; ++k) apart = order[k] == order[0] && order[k + 4] == order[4];
        expect("two RPCs at once: one after the other, never interleaved", apart && order[0] != order[4]);
    }
    {   // Too many keys: nothing sent.
        const std::vector<Item> m(zhac_tz::kMaxKeys + 1, Item{"level", u(1)});
        run(m.data(), m.size(), out);
        expect("more than kMaxKeys: all failed, nothing sent", g_sent.empty() && out[0].status == Status::Failed);
    }

    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
