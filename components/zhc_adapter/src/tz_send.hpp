// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// One set message (several keys of one device) through the definition's converters, as embedded-zhc's sender
// contract asks (zhc/runtime/dispatch.hpp, dispatch_to_zigbee; round 2026-12-07 W6):
//   * keys in z2m's order (publish.ts: `state`, `brightness`, `brightness_percent` first, last when state is
//     "OFF"; an OFF voids a brightness on its endpoint, z2m's light_onoff_brightness; a level sent in one frame with
//     an ON is reported as z2m publishes it, Outcome::level), grouped by the
//     endpoint the write goes to; a converter sees its group's keys (endpoint suffix removed) in ctx.tz_message
//     and may carry siblings in its own frame (tz_take): a key an earlier frame carried sends nothing itself and
//     counts as carried by that frame (sent, kept or failed with it);
//   * per key, the main frame and the extra frames the converter asks for (frames_before, the main one,
//     frames_after), all with the same context, key and value, all to the main frame's endpoint;
//   * a key whose converter took it without a frame is kept (z2m state-only setting): nothing is sent.
// Pure C++ over the library's types, no ESP-IDF, so it has a host test against the library's real dispatcher
// (test/host/test_tz_send.cpp); zhac_adapter.cpp supplies the hooks: routing, the hub context, the definition
// (and its supplement), the radio and the colour-temperature mirror.
#pragma once

#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <string_view>

#include "zcl_attribute.h"             // ATTR_KEY_MAX
#include "zhc/runtime/definition.hpp"  // zhc::PreparedDefinition
#include "zhc/runtime/dispatch.hpp"    // zhc::RuntimeContext, dispatch_to_zigbee's contract
#include "rpc_gate.hpp"                // RPC frames go to one worker (W6-B fix rounds 2 and 3)

namespace zhac_tz {

constexpr std::size_t kMaxKeys  = 16;   // keys one message may carry (ZHAC_SET_MAX_KEYS)
// One encoded frame: the largest ZCL frame one unfragmented APS frame carries with network security (82 bytes; a
// Slacky 10-transition heat + cool schedule is 66, W6-B1). Two of them sit on the sender's stack (send_key).
constexpr std::size_t kFrameMax = 82;

// Ignored: taken by another key's command and of no effect of its own (z2m: brightness in an OFF message), nothing
// sent, nothing to mirror. NoMemory: the message's work memory could not be had, nothing sent. Queued: an RPC key's
// frames wait for the RPC worker, which mirrors the state once the device answered them all; Busy: its queue was
// full, nothing sent (W6-B fix round 3).
enum class Status : std::uint8_t { Failed = 0, Sent, Kept, Carried, Ignored, NoMemory, Queued, Busy };
static_assert(kFrameMax == zhac_rpc::kFrameBytes, "an RPC job holds whole frames");

// No RPC worker: an RPC key fails.
struct NoQueue {
    Status operator()(std::size_t, const zhac_rpc::Frames&) const { return Status::Failed; }
};

struct Item {
    const char* key = nullptr;      // as the caller named it, endpoint suffix included
    zhc::Value  value = zhc::Value{};
};

struct Outcome {
    Status       status = Status::Failed;
    std::int32_t ct_mireds = -1;   // a moveToColorTemp went out for this key: the mireds the light holds now
    std::int32_t level = -1;       // a brightness / brightness_percent that went (its own frame or carried): the level
                                   // z2m publishes as `brightness` -- read from the genLevelCtrl frame (frame_level),
                                   // else derived for state ON (on_level, a Tuya dimmer); -1: mirror the value
};

// "off" in any case, as z2m compares message.state.toLowerCase().
inline bool is_off(const zhc::Value& v) {
    const char* s = v.type == zhc::ValueType::StringRef ? v.str : nullptr;
    return s && (s[0] | 0x20) == 'o' && (s[1] | 0x20) == 'f' && (s[2] | 0x20) == 'f' && s[3] == '\0';
}
// "on" in any case, likewise.
inline bool is_on(const zhc::Value& v) {
    const char* s = v.type == zhc::ValueType::StringRef ? v.str : nullptr;
    return s && (s[0] | 0x20) == 'o' && (s[1] | 0x20) == 'n' && s[2] == '\0';
}
inline bool level_key(const char* k) {
    return std::strcmp(k, "brightness") == 0 || std::strcmp(k, "brightness_percent") == 0;
}
// The level z2m publishes as `brightness` for a brightness / brightness_percent that went in ONE frame with state ON
// (light_onoff_brightness, the library's generic writers since W6-T2 phase B): a percent mapped 0-100 -> 0-255
// (mapNumberRange, rounded), then 255 -> 254, 0 -> 1. -1: no number the converter would take.
inline std::int32_t on_level(const char* key, const zhc::Value& v) {
    double x;
    switch (v.type) {
        case zhc::ValueType::Uint:  x = static_cast<double>(v.u); break;
        case zhc::ValueType::Int:   x = static_cast<double>(v.i); break;
        case zhc::ValueType::Float: x = static_cast<double>(v.f); break;
        default: return -1;
    }
    if (std::strcmp(key, "brightness_percent") == 0) {
        if (!(x >= 0 && x <= 100)) return -1;
        x = x * 255.0 / 100.0;
    }
    if (!(x >= 0 && x <= 255)) return -1;
    const long l = std::lround(x);
    return l == 255 ? 254 : l == 0 ? 1 : static_cast<std::int32_t>(l);
}
// z2m's lead keys (publish.ts sorts every set message by them).
inline bool lead_key(const char* k) {
    return k && (std::strcmp(k, "state") == 0 || std::strcmp(k, "brightness") == 0 ||
                 std::strcmp(k, "brightness_percent") == 0);
}

// z2m sorts a message before it walks it: `state`, `brightness`, `brightness_percent` first, or last when state is
// "off". Stable otherwise. Fills order[0..n).
inline void z2m_order(const Item* items, std::size_t n, std::uint8_t* order) {
    bool off = false;
    for (std::size_t i = 0; i < n; ++i)
        if (items[i].key && std::strcmp(items[i].key, "state") == 0) off = is_off(items[i].value);
    std::size_t at = 0;
    for (int pass = 0; pass < 2; ++pass) {
        const bool want_lead = (pass == 0) != off;
        for (std::size_t i = 0; i < n; ++i)
            if (lead_key(items[i].key) == want_lead) order[at++] = static_cast<std::uint8_t>(i);
    }
}

// The level a genLevelCtrl moveToLevel (0x00) / moveToLevelWithOnOff (0x04) frame sends, -1 for any other frame.
// z2m publishes that level as `brightness` (light_onoff_brightness: Number(brightness), after 255 -> 254, 0 -> 1 and
// a turnsOffAtBrightness1 light's 1 -> 2), so the hub reads it from the frame rather than derive it again.
inline std::int32_t frame_level(const zhc::TzDispatchResult& r, const std::uint8_t* f) {
    if (r.cluster_id != 0x0008 || r.frame_size < 3 || (f[0] & 0x03) != 0x01) return -1;
    const std::size_t cmd = (f[0] & 0x04) ? 4 : 2;
    if (r.frame_size <= cmd + 1 || (f[cmd] != 0x00 && f[cmd] != 0x04)) return -1;
    return f[cmd + 1];
}

// Is this a lightingColorCtrl moveToColorTemp (0x0A) frame?
inline bool is_move_to_color_temp(const zhc::TzDispatchResult& r, const std::uint8_t* f) {
    if (r.cluster_id != 0x0300 || r.frame_size < 3 || (f[0] & 0x03) != 0x01) return false;
    const std::size_t cmd = (f[0] & 0x04) ? 4 : 2;
    return r.frame_size > cmd && f[cmd] == 0x0A;
}

// Hooks:
//   route(std::string_view& key) -> std::uint8_t        endpoint the write goes to; cuts an endpoint label off key
//   prep(zhc::RuntimeContext&)                          the hub's context for this device (clock, store, fade)
//   dispatch(const zhc::PreparedDefinition*& def, std::string_view key, const zhc::Value&, zhc::RuntimeContext&,
//            std::span<std::uint8_t>) -> zhc::TzDispatchResult
//            def null: try the definition, then its supplement, and set def to the one that took the key; else
//            that definition only (an extra frame comes from the main frame's converter)
//   send(std::size_t i, std::uint8_t ep, const zhc::TzDispatchResult&, std::uint8_t* frame, std::uint8_t f,
//        std::uint32_t after_ms) -> bool
//            f: the frame's tz_frame index, 0 = the key's main frame (frame_size 0 = kept, nothing on air; a queue_key
//            = held for the device's next report; read-back), else an extra frame, best effort. after_ms: send it that
//            long from now -- the gaps (r.gap_ms) of this frame and every frame of the key before it; 0 = now
//   ct(const zhc::PreparedDefinition&, const zhc::Value&) -> std::int32_t   mireds a colour-temperature value sends
//   queue(std::size_t i, const zhac_rpc::Frames&) -> Status   an RPC key's frames for the RPC worker: Queued, Busy
//            (its queue full) or Failed; returns at once, the device's answers are the worker's to wait for
// out[0..n) gets each key's outcome. More than kMaxKeys keys: all Failed, nothing sent. A message of one key needs no
// work memory; a longer one whose work memory cannot be had: all NoMemory, nothing sent.
template <class Route, class Prep, class Dispatch, class Send, class Ct, class Queue = NoQueue>
void send_message(const Item* items, std::size_t n, Outcome* out, Route&& route, Prep&& prep, Dispatch&& dispatch,
                  Send&& send, Ct&& ct, Queue&& queue = Queue{}) {
    for (std::size_t i = 0; i < n; ++i) out[i] = Outcome{};
    if (n == 0 || n > kMaxKeys) return;
    for (std::size_t i = 0; i < n; ++i)
        if (!items[i].key) return;

    // One key's frames: the main one and the extra ones its converter asks for, before it and -- only when the main
    // frame went, they act on it -- after it. `msg` / `msg_n`: its endpoint's keys for the converter (none for a
    // message of one).
    struct Sent { Status status; std::uint32_t consumed; bool made_ct; const zhc::PreparedDefinition* def;
                  std::int32_t level; };   // frame_level of the main frame that went, else -1
    auto send_key = [&](std::size_t i, std::string_view key, std::uint8_t ep0, const zhc::KeyValue* msg,
                        std::uint8_t msg_n) -> Sent {
        zhc::RuntimeContext ctx{};
        prep(ctx);
        ctx.tz_endpoint      = ep0;
        ctx.tz_message       = msg;
        ctx.tz_message_count = msg_n;
        std::uint8_t main[kFrameMax] = {};
        const zhc::PreparedDefinition* def = nullptr;
        ctx.tz_frame = 0;
        const zhc::TzDispatchResult r = dispatch(def, key, items[i].value, ctx, std::span<std::uint8_t>(main, sizeof(main)));
        if (!r.ok || !def) return Sent{Status::Failed, 0, false, nullptr, -1};
        // A write z2m makes on a fixed endpoint goes there whatever the key named (the converter's endpoint).
        const std::uint8_t ep = r.endpoint ? r.endpoint : ep0;
        const std::uint8_t total = static_cast<std::uint8_t>(r.frames_before + r.frames_after);
        const bool kept = r.frame_size == 0;
        // A converter with its own APS profile sends one RPC in several frames (Shelly Gen4: txCtl, then the JSON
        // chunks), each answered before the next: all of them encoded here, in the order they go, and handed to the
        // RPC worker as one job; the caller does not wait for the device (W6-B fix round 3, src/rpc_gate.hpp). A frame
        // that does not encode, or goes to another cluster or profile, fails the key: nothing is queued.
        // ponytail: "own APS profile => an RPC answered by Write Attributes Responses" holds because Shelly Gen4 is the
        // only converter with a profile_id (W6-B fix round 4, m-h). A future one-frame command with its own profile
        // (ZLL, Green Power) would fail here after kAnswerMs and never be mirrored: give the library a flag for
        // "answered RPC" then, instead of keying on the profile.
        if (r.profile_id != 0 && !kept) {
            const std::unique_ptr<zhac_rpc::Frames> fr(new (std::nothrow) zhac_rpc::Frames{});
            if (!fr) return Sent{Status::NoMemory, 0, false, def, -1};
            fr->cluster = r.cluster_id;
            fr->profile = r.profile_id;
            fr->ep = ep;
            bool ok = total < zhac_rpc::kFrames;
            for (std::uint8_t p = 0; p <= total && ok; ++p) {   // frames_before (1..), the main one (0), frames_after
                if (p == r.frames_before) {
                    std::memcpy(fr->bytes[p], main, r.frame_size);
                    fr->len[p] = static_cast<std::uint8_t>(r.frame_size);
                    continue;
                }
                ctx.tz_frame = p < r.frames_before ? static_cast<std::uint8_t>(p + 1) : p;
                const zhc::TzDispatchResult e = dispatch(def, key, items[i].value, ctx,
                                                         std::span<std::uint8_t>(fr->bytes[p], zhac_rpc::kFrameBytes));
                ok = e.ok && e.frame_size && e.cluster_id == r.cluster_id && e.profile_id == r.profile_id;
                fr->len[p] = static_cast<std::uint8_t>(e.frame_size);
            }
            fr->n = static_cast<std::uint8_t>(total + 1);
            return Sent{ok ? queue(i, static_cast<const zhac_rpc::Frames&>(*fr)) : Status::Failed, r.consumed, false,
                        def, -1};
        }
        // Other converters' extra frames are best effort (a Hue identify stop, a Tuya mode switch). A frame after a
        // pause goes that long after the one before it, and so every frame after it (W6-H4: Immax 07703L).
        std::uint32_t after = 0;
        auto extra = [&](std::uint8_t f) {
            std::uint8_t frame[kFrameMax] = {};
            ctx.tz_frame = f;
            const zhc::TzDispatchResult e = dispatch(def, key, items[i].value, ctx, std::span<std::uint8_t>(frame, sizeof(frame)));
            if (!e.ok || !e.frame_size) return;
            after += e.gap_ms;
            (void)send(i, ep, e, frame, f, after);
        };
        if (!kept) for (std::uint8_t f = 1; f <= r.frames_before; ++f) extra(f);
        if (!kept) after += r.gap_ms;
        const bool ok = send(i, ep, r, main, std::uint8_t{0}, after);
        if (!kept && ok) for (std::uint8_t f = r.frames_before + 1; f <= total; ++f) extra(f);
        return Sent{!ok ? Status::Failed : kept ? Status::Kept : Status::Sent, r.consumed,
                    ok && !kept && is_move_to_color_temp(r, main), def, ok && !kept ? frame_level(r, main) : -1};
    };

    if (n == 1) {   // a message of one: no sibling list, no work memory
        std::string_view k(items[0].key);
        const std::uint8_t ep = route(k);
        if (k.empty() || k.size() >= ATTR_KEY_MAX) return;   // Failed
        char key[ATTR_KEY_MAX];
        std::memcpy(key, k.data(), k.size());
        key[k.size()] = '\0';
        const Sent r = send_key(0, std::string_view(key, k.size()), ep, nullptr, 0);
        out[0].status = r.status;
        if (r.made_ct && std::strncmp(key, "color_temp", 10) == 0) out[0].ct_mireds = ct(*r.def, items[0].value);
        if (level_key(key)) out[0].level = r.level;
        return;
    }

    // The message's keys as the converters see them, grouped by endpoint: one heap block (~1.4 KB on 32-bit), never
    // on the caller's stack.
    struct Work {
        std::uint8_t  order[kMaxKeys];
        std::uint8_t  ep[kMaxKeys];
        std::uint8_t  len[kMaxKeys];        // the key as the converter sees it
        std::uint8_t  slot[kMaxKeys];       // item -> its place in msg
        std::uint8_t  group[kMaxKeys];      // msg place of the item's group's first key
        std::uint8_t  group_n[kMaxKeys];    // keys in that group
        std::uint8_t  off_by[kMaxKeys];     // 1 + the OFF state whose message makes this brightness void; 0 none
        bool          done[kMaxKeys];
        char          keys[kMaxKeys][ATTR_KEY_MAX];
        alignas(zhc::KeyValue) unsigned char msg_mem[kMaxKeys * sizeof(zhc::KeyValue)];   // zhc::Value has no default
        zhc::KeyValue* msg() { return reinterpret_cast<zhc::KeyValue*>(msg_mem); }
    };
    std::unique_ptr<Work> w(new (std::nothrow) Work{});
    if (!w) {
        for (std::size_t i = 0; i < n; ++i) out[i].status = Status::NoMemory;
        return;
    }
    z2m_order(items, n, w->order);
    for (std::size_t i = 0; i < n; ++i) {
        std::string_view k(items[i].key);
        w->ep[i] = route(k);
        if (k.empty() || k.size() >= ATTR_KEY_MAX) { w->done[i] = true; continue; }   // Failed
        std::memcpy(w->keys[i], k.data(), k.size());
        w->keys[i][k.size()] = '\0';
        w->len[i] = static_cast<std::uint8_t>(k.size());
    }
    // OFF + brightness on one endpoint is Off and nothing else (z2m light_onoff_brightness turns off and ignores the
    // level). Interim, until the library's state converter carries brightness / brightness_percent itself (W6-T2 fix
    // round 1 I2): a level command first would switch the light on before it goes off.
    for (std::size_t s = 0; s < n; ++s) {
        if (w->len[s] == 0 || std::strcmp(w->keys[s], "state") != 0 || !is_off(items[s].value)) continue;
        for (std::size_t b = 0; b < n; ++b) {
            if (b == s || w->done[b] || w->ep[b] != w->ep[s]) continue;
            if (std::strcmp(w->keys[b], "brightness") != 0 && std::strcmp(w->keys[b], "brightness_percent") != 0) continue;
            w->done[b] = true;
            w->off_by[b] = static_cast<std::uint8_t>(s + 1);
        }
    }
    // Groups in order of first appearance, keys in message order inside each.
    std::size_t placed = 0;
    for (std::size_t a = 0; a < n; ++a) {
        const std::size_t first = w->order[a];
        if (w->done[first]) continue;
        bool seen = false;
        for (std::size_t b = 0; b < a && !seen; ++b) {
            const std::size_t j = w->order[b];
            seen = !w->done[j] && w->ep[j] == w->ep[first];
        }
        if (seen) continue;
        const std::size_t start = placed;
        for (std::size_t b = a; b < n; ++b) {
            const std::size_t j = w->order[b];
            if (w->done[j] || w->ep[j] != w->ep[first]) continue;
            w->slot[j] = static_cast<std::uint8_t>(placed);
            w->group[j] = static_cast<std::uint8_t>(start);
            new (&w->msg()[placed++]) zhc::KeyValue{w->keys[j], items[j].value};
        }
        for (std::size_t b = a; b < n; ++b) {
            const std::size_t j = w->order[b];
            if (!w->done[j] && w->ep[j] == w->ep[first]) w->group_n[j] = static_cast<std::uint8_t>(placed - start);
        }
    }

    for (std::size_t a = 0; a < n; ++a) {
        const std::size_t i = w->order[a];
        if (w->done[i]) continue;
        w->done[i] = true;
        const Sent r = send_key(i, std::string_view(w->keys[i], w->len[i]), w->ep[i], &w->msg()[w->group[i]],
                                w->group_n[i]);
        out[i].status = r.status;
        if (r.status == Status::Failed && !r.def) continue;   // no converter: it carried nothing
        if (level_key(w->keys[i])) out[i].level = r.level;

        // The siblings this frame carried: not sent on their own, and they share its fate.
        const std::size_t g = w->group[i];
        std::size_t ct_item = n;   // the key whose value set the colour temperature
        if (std::strncmp(w->keys[i], "color_temp", 10) == 0) ct_item = i;
        for (std::size_t b = 0; b < n; ++b) {
            if (b == i || w->ep[b] != w->ep[i] || w->len[b] == 0 || w->off_by[b]) continue;
            const std::size_t bit = w->slot[b] - g;
            if (bit >= 32 || !(r.consumed & (std::uint32_t{1} << bit))) continue;
            if (std::strcmp(w->keys[b], "color_temp") == 0) ct_item = b;
            // Already sent on its own (an earlier key): stays as it went. One that failed earlier is carried now
            // (brightness_percent before state: no writer of its own, state's frame takes it, as z2m's
            // light_onoff_brightness answers for either key).
            if (w->done[b] && out[b].status != Status::Failed) continue;
            w->done[b] = true;
            out[b].status = r.status == Status::Sent ? Status::Carried : r.status;
            // State ON and a level in one frame (z2m light_onoff_brightness): the level is reported as the light got
            // it, whichever key's converter made the frame (phase C, library review I1/I2): read from a genLevelCtrl
            // frame (W6-B9), else (a Tuya datapoint dimmer) derived from the value.
            if (r.status != Status::Sent) continue;
            if (level_key(w->keys[b]) && r.level >= 0) { out[b].level = r.level; continue; }
            const bool lb = level_key(w->keys[b]) && std::strcmp(w->keys[i], "state") == 0;
            const bool li = level_key(w->keys[i]) && std::strcmp(w->keys[b], "state") == 0;
            if (!lb && !li) continue;
            const std::size_t lv = lb ? b : i;
            if (r.level < 0 && is_on(items[lb ? i : b].value)) out[lv].level = on_level(w->keys[lv], items[lv].value);
        }
        if (r.made_ct && ct_item < n) out[ct_item].ct_mireds = ct(*r.def, items[ct_item].value);
    }
    // A brightness an OFF voided: no effect of its own when the Off went (or was kept), else the Off's failure.
    for (std::size_t b = 0; b < n; ++b) {
        if (!w->off_by[b]) continue;
        const Status st = out[w->off_by[b] - 1].status;
        out[b].status = (st == Status::Sent || st == Status::Kept || st == Status::Carried) ? Status::Ignored : st;
    }
}

}  // namespace zhac_tz
