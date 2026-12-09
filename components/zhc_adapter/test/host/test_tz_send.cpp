// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// One set message through the library's real dispatcher (src/tz_send.hpp; round 2026-12-07 W6-T2): several keys,
// one converter call where a converter carries its siblings; the extra frames a converter asks for, in order; a
// key kept without a frame; z2m's key order; the colour-temperature mirror.
#include <cstdio>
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
// all with APS profile 0xC001 (W6-B fix round 2, I-A). g_rpc_before: one of the chunks as a before-frame instead (the
// order the frames go in); g_rpc_bad: that frame does not encode.
int g_rpc_before = 0;
int g_rpc_bad = -1;
bool tz_rpc(std::string_view, const zhc::Value&, const zhc::TzConverter&, const zhc::PreparedDefinition&,
            zhc::RuntimeContext& ctx, std::span<std::uint8_t> out, std::size_t& n) {
    if (ctx.tz_frame == g_rpc_bad) return false;
    if (ctx.tz_frame == 0) {
        ctx.tz_frames_before = static_cast<std::uint8_t>(g_rpc_before);
        ctx.tz_frames_after  = static_cast<std::uint8_t>(3 - g_rpc_before);
    }
    return frame(out, n, static_cast<std::uint8_t>(0xA0 + ctx.tz_frame));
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
constexpr zhc::TzConverter kRpc{"switch_type", "shellyRpc", 0xFC01, 0, &tz_rpc, nullptr, 239, 0, 0xC001};
// Four frames with z2m's pauses between them (W6-H4): one before (no pause), the main one 200 ms after it, then 500 ms,
// then none.
bool tz_gap(std::string_view, const zhc::Value&, const zhc::TzConverter&, const zhc::PreparedDefinition&,
            zhc::RuntimeContext& ctx, std::span<std::uint8_t> out, std::size_t& n) {
    static constexpr std::uint16_t kGap[] = {200, 0, 500, 0};
    if (ctx.tz_frame == 0) { ctx.tz_frames_before = 1; ctx.tz_frames_after = 2; }
    ctx.tz_gap_ms = kGap[ctx.tz_frame];
    return frame(out, n, static_cast<std::uint8_t>(0xB0 + ctx.tz_frame));
}
constexpr zhc::TzConverter kGap{"gap", "manuSpecificTuya", 0xEF00, 0, &tz_gap, nullptr};
const zhc::TzConverter* const kTz[] = {&kGradient, &kStyle, &kEffect, &kKept, &kState, &kLevel, &kCtKey, &kCtBri, &kPct,
                                       &kSchedule, &kRpc, &kGap};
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

struct Sent { std::size_t i; std::uint8_t ep; std::uint16_t cluster; std::uint8_t cmd; std::size_t size; bool main; std::uint8_t a;
              std::uint8_t fi; std::uint32_t after; };
std::vector<Sent> g_sent;
std::vector<std::uint16_t> g_profiles;
bool g_send_ok = true;
bool g_main_fails = false;   // the radio refuses main frames only
int  g_fail_at = -1;         // the radio refuses the n-th frame of a run, 0-based; -1 none
std::vector<zhac_rpc::Frames> g_queued;           // RPC keys handed to the worker
Status g_queue_answer = Status::Queued;           // what the worker's queue answers

void run(const Item* items, std::size_t n, Outcome* out) {
    g_sent.clear();
    g_profiles.clear();
    g_queued.clear();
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
        [](std::size_t i, std::uint8_t ep, const zhc::TzDispatchResult& r, std::uint8_t* f, std::uint8_t fi,
           std::uint32_t after) {
            const bool main = fi == 0;
            g_sent.push_back({i, ep, r.cluster_id, r.frame_size ? f[2] : std::uint8_t{0}, r.frame_size, main,
                              r.frame_size > 3 ? f[3] : std::uint8_t{0}, fi, after});
            g_profiles.push_back(r.profile_id);
            return g_send_ok && !(main && g_main_fails) && static_cast<int>(g_sent.size()) - 1 != g_fail_at;
        },
        [](const zhc::PreparedDefinition&, const zhc::Value& v) -> std::int32_t {
            return v.type == zhc::ValueType::Uint ? static_cast<std::int32_t>(v.u) + 1000 : -1;
        },
        [](std::size_t, const zhac_rpc::Frames& f) {
            g_queued.push_back(f);
            return g_queue_answer;
        });
}
}  // namespace

int main() {
    Outcome out[zhac_tz::kMaxKeys + 1];

    {   // W6-H4: z2m's pauses inside one write. Each frame goes the sum of its own and the earlier frames' pauses from
        // now (the adapter sends a later one from its wake task); the frames keep their order and index.
        const Item m[] = {{"gap", u(1)}};
        run(m, 1, out);
        expect("pauses: four frames in order, before / main / after / after",
               g_sent.size() == 4 && g_sent[0].fi == 1 && g_sent[1].fi == 0 && g_sent[2].fi == 2 && g_sent[3].fi == 3 &&
                   g_sent[0].cmd == 0xB1 && g_sent[1].cmd == 0xB0 && g_sent[2].cmd == 0xB2 && g_sent[3].cmd == 0xB3);
        expect("pauses: 0, 200, 700, 700 ms from now",
               g_sent.size() == 4 && g_sent[0].after == 0 && g_sent[1].after == 200 && g_sent[2].after == 700 &&
                   g_sent[3].after == 700);
        expect("pauses: the key is sent", out[0].status == Status::Sent);
        const Item one[] = {{"state", u(1)}};
        run(one, 1, out);
        expect("no pause: now", g_sent.size() == 1 && g_sent[0].after == 0 && g_sent[0].fi == 0);
    }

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
    {   // W6-B fix round 3 (C-1 / I-1): a Shelly RPC (profile 0xC001) is encoded whole -- txCtl, chunk 1, 2, 3 in the
        // order they go -- and handed to the RPC worker as one job; the caller's task sends nothing and waits for no
        // answer (the worker does, src/rpc_gate.hpp).
        const Item m[] = {{"switch_type", s("momentary")}};
        run(m, 1, out);
        bool order = g_queued.size() == 1 && g_queued[0].n == 4;
        for (std::size_t k = 0; order && k < 4; ++k) order = g_queued[0].len[k] == 4 && g_queued[0].bytes[k][2] == 0xA0 + k;
        expect("RPC: queued, nothing sent on the caller's task", out[0].status == Status::Queued && g_sent.empty());
        expect("  txCtl then three chunks, in order", order);
        expect("  to endpoint 239, cluster 0xFC01, profile 0xC001",
               g_queued.size() == 1 && g_queued[0].ep == 239 && g_queued[0].cluster == 0xFC01 &&
                   g_queued[0].profile == 0xC001);
        g_rpc_before = 1;   // frames_before go first, then the main one, then frames_after
        run(m, 1, out);
        g_rpc_before = 0;
        expect("  a before-frame first, then the main frame, then the after-frames",
               g_queued.size() == 1 && g_queued[0].n == 4 && g_queued[0].bytes[0][2] == 0xA1 &&
                   g_queued[0].bytes[1][2] == 0xA0 && g_queued[0].bytes[2][2] == 0xA2 && g_queued[0].bytes[3][2] == 0xA3);
        g_queue_answer = Status::Busy;
        run(m, 1, out);
        g_queue_answer = Status::Queued;
        expect("RPC: the worker's queue full -> Busy, nothing sent", out[0].status == Status::Busy && g_sent.empty());
        g_rpc_bad = 2;   // chunk 2 does not encode
        run(m, 1, out);
        g_rpc_bad = -1;
        expect("RPC: a chunk that does not encode -> failed, nothing queued or sent",
               out[0].status == Status::Failed && g_queued.empty() && g_sent.empty());
        // A plain converter's extra frame stays best effort (a Hue identify stop).
        const Item e[] = {{"effect", s("stop_effect")}};
        g_fail_at = 2;
        run(e, 1, out);
        g_fail_at = -1;
        expect("a plain converter's failed after-frame: the key still sent", out[0].status == Status::Sent);
    }
    {   // Too many keys: nothing sent.
        const std::vector<Item> m(zhac_tz::kMaxKeys + 1, Item{"level", u(1)});
        run(m.data(), m.size(), out);
        expect("more than kMaxKeys: all failed, nothing sent", g_sent.empty() && out[0].status == Status::Failed);
    }

    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
