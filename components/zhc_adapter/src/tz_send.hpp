// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// One set message (several keys of one device) through the definition's converters, as embedded-zhc's sender
// contract asks (zhc/runtime/dispatch.hpp, dispatch_to_zigbee; round 2026-12-07 W6):
//   * keys in z2m's order (publish.ts: `state` and `color_mode` first, last when state is "OFF"), grouped by the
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

namespace zhac_tz {

constexpr std::size_t kMaxKeys  = 16;   // keys one message may carry (ZHAC_SET_MAX_KEYS)
constexpr std::size_t kFrameMax = 64;   // one encoded frame

enum class Status : std::uint8_t { Failed = 0, Sent, Kept, Carried };

struct Item {
    const char* key = nullptr;      // as the caller named it, endpoint suffix included
    zhc::Value  value = zhc::Value{};
};

struct Outcome {
    Status       status = Status::Failed;
    std::int32_t ct_mireds = -1;   // a moveToColorTemp went out for this key: the mireds the light holds now
};

// z2m sorts a message before it walks it: `state` / `color_mode` first, or last when state is "off" (so a light
// takes its brightness before it goes off). Stable otherwise. Fills order[0..n).
inline void z2m_order(const Item* items, std::size_t n, std::uint8_t* order) {
    bool off = false;
    for (std::size_t i = 0; i < n; ++i) {
        if (!items[i].key || std::strcmp(items[i].key, "state") != 0) continue;
        const zhc::Value& v = items[i].value;
        if (v.type == zhc::ValueType::StringRef && v.str) {
            const char* s = v.str;
            off = (s[0] | 0x20) == 'o' && (s[1] | 0x20) == 'f' && (s[2] | 0x20) == 'f' && s[3] == '\0';
        }
    }
    auto lead = [](const char* k) { return k && (std::strcmp(k, "state") == 0 || std::strcmp(k, "color_mode") == 0); };
    std::size_t at = 0;
    for (int pass = 0; pass < 2; ++pass) {
        const bool want_lead = (pass == 0) != off;
        for (std::size_t i = 0; i < n; ++i)
            if (lead(items[i].key) == want_lead) order[at++] = static_cast<std::uint8_t>(i);
    }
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
//   send(std::size_t i, std::uint8_t ep, const zhc::TzDispatchResult&, std::uint8_t* frame, bool main) -> bool
//            main: the key's main frame (frame_size 0 = kept, nothing on air; wake hold, read-back); else an extra
//            frame, best effort
//   ct(const zhc::PreparedDefinition&, const zhc::Value&) -> std::int32_t   mireds a colour-temperature value sends
// out[0..n) gets each key's outcome. More than kMaxKeys keys: all Failed, nothing sent.
template <class Route, class Prep, class Dispatch, class Send, class Ct>
void send_message(const Item* items, std::size_t n, Outcome* out, Route&& route, Prep&& prep, Dispatch&& dispatch,
                  Send&& send, Ct&& ct) {
    for (std::size_t i = 0; i < n; ++i) out[i] = Outcome{};
    if (n == 0 || n > kMaxKeys) return;

    // The message's keys as the converters see them, grouped by endpoint. One heap block for a message of several
    // keys (~1.4 KB on 32-bit, never on the caller's stack); a single key needs none (no siblings to offer).
    struct Work {
        std::uint8_t  order[kMaxKeys];
        std::uint8_t  ep[kMaxKeys];
        std::uint8_t  len[kMaxKeys];        // the key as the converter sees it
        std::uint8_t  slot[kMaxKeys];       // item -> its place in msg
        std::uint8_t  group[kMaxKeys];      // msg place of the item's group's first key
        std::uint8_t  group_n[kMaxKeys];    // keys in that group
        bool          done[kMaxKeys];
        char          keys[kMaxKeys][ATTR_KEY_MAX];
        alignas(zhc::KeyValue) unsigned char msg_mem[kMaxKeys * sizeof(zhc::KeyValue)];   // zhc::Value has no default
        zhc::KeyValue* msg() { return reinterpret_cast<zhc::KeyValue*>(msg_mem); }
    };
    std::unique_ptr<Work> w(new (std::nothrow) Work{});
    if (!w) return;
    z2m_order(items, n, w->order);
    for (std::size_t i = 0; i < n; ++i) {
        if (!items[i].key) return;
        std::string_view k(items[i].key);
        w->ep[i] = route(k);
        if (k.empty() || k.size() >= ATTR_KEY_MAX) { w->done[i] = true; continue; }   // Failed
        std::memcpy(w->keys[i], k.data(), k.size());
        w->keys[i][k.size()] = '\0';
        w->len[i] = static_cast<std::uint8_t>(k.size());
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
        const std::string_view key(w->keys[i], w->len[i]);
        zhc::RuntimeContext ctx{};
        prep(ctx);
        ctx.tz_endpoint = w->ep[i];
        if (n > 1) {
            ctx.tz_message       = &w->msg()[w->group[i]];
            ctx.tz_message_count = w->group_n[i];
        }
        std::uint8_t main[kFrameMax] = {};
        const zhc::PreparedDefinition* def = nullptr;
        ctx.tz_frame = 0;
        const zhc::TzDispatchResult r = dispatch(def, key, items[i].value, ctx, std::span<std::uint8_t>(main, sizeof(main)));
        if (!r.ok || !def) continue;   // Failed
        // A write z2m makes on a fixed endpoint goes there whatever the key named (the converter's endpoint).
        const std::uint8_t ep = r.endpoint ? r.endpoint : w->ep[i];
        const std::uint8_t total = static_cast<std::uint8_t>(r.frames_before + r.frames_after);
        auto extra = [&](std::uint8_t f) {
            std::uint8_t frame[kFrameMax] = {};
            ctx.tz_frame = f;
            const zhc::TzDispatchResult e = dispatch(def, key, items[i].value, ctx, std::span<std::uint8_t>(frame, sizeof(frame)));
            if (e.ok && e.frame_size) (void)send(i, ep, e, frame, false);
        };
        const bool kept = r.frame_size == 0;
        if (!kept) for (std::uint8_t f = 1; f <= r.frames_before && f <= total; ++f) extra(f);
        const bool ok = send(i, ep, r, main, true);
        if (!kept) for (std::uint8_t f = r.frames_before + 1; f <= total; ++f) extra(f);
        const Status st = !ok ? Status::Failed : kept ? Status::Kept : Status::Sent;
        out[i].status = st;

        // The siblings this frame carried: not sent on their own, and they share its fate.
        const std::size_t g = w->group[i];
        std::size_t ct_item = n;   // the key whose value set the colour temperature
        if (std::strncmp(w->keys[i], "color_temp", 10) == 0) ct_item = i;
        for (std::size_t b = 0; b < n; ++b) {
            if (b == i || w->ep[b] != w->ep[i] || w->len[b] == 0) continue;
            const std::size_t bit = w->slot[b] - g;
            if (bit >= 32 || !(r.consumed & (std::uint32_t{1} << bit))) continue;
            if (std::strcmp(w->keys[b], "color_temp") == 0) ct_item = b;
            if (w->done[b]) continue;   // already sent on its own (an earlier key): stays as it went
            w->done[b] = true;
            out[b].status = st == Status::Sent ? Status::Carried : st;
        }
        if (ok && !kept && ct_item < n && is_move_to_color_temp(r, main))
            out[ct_item].ct_mireds = ct(*def, items[ct_item].value);
    }
}

}  // namespace zhac_tz
