// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "wake_queue.hpp"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <strings.h>

namespace zhac_wake {

bool holdable(std::uint16_t cluster, const std::uint8_t* zcl, std::size_t len) {
    if (!zcl || len < 3) return false;
    const bool cluster_specific = (zcl[0] & 0x03) == 0x01;
    const std::size_t hdr = (zcl[0] & 0x04) ? 5 : 3;   // manufacturer code adds two bytes
    if (len < hdr) return false;
    const std::uint8_t cmd = zcl[hdr - 1];
    if (cluster == 0xEF00 && cluster_specific) return cmd == 0x00 || cmd == 0x03 || cmd == 0x04;
    if ((zcl[0] & 0x03) == 0x00) return cmd == 0x02 || cmd == 0x03;   // global Write Attributes, Undivided (WT-A03E)
    return false;   // cluster-specific, or a reserved frame type (wake03 review M1)
}

namespace {
std::uint32_t fnv(const void* data, std::size_t n) {
    std::uint32_t h = 2166136261u;
    for (std::size_t i = 0; i < n; ++i) h = (h ^ static_cast<const std::uint8_t*>(data)[i]) * 16777619u;
    return h > kNewValue ? h : kNewValue + 1;
}
}  // namespace

std::uint32_t number_mark(double v) {
    const long long hundredths = std::llround(v * 100);
    return fnv(&hundredths, sizeof(hundredths));
}

std::uint32_t text_mark(const char* s) {
    if (!strcasecmp(s, "on") || !strcasecmp(s, "true")) return number_mark(1);
    if (!strcasecmp(s, "off") || !strcasecmp(s, "false")) return number_mark(0);
    char* end = nullptr;
    const double v = std::strtod(s, &end);
    if (end != s && !*end && std::fabs(v) < 1e12) return number_mark(v);
    return fnv(s, std::strlen(s));
}

bool Queue::hold(std::uint64_t ieee, const char* key, bool query, std::uint8_t ep,
                 std::uint16_t cluster, const std::uint8_t* bytes, std::size_t len,
                 std::uint32_t now_ms, std::uint8_t sent_tsn, std::uint16_t profile,
                 std::uint8_t src_ep, std::uint8_t part, std::uint16_t gap_ms, std::uint32_t msg,
                 std::uint32_t shown, std::uint32_t wanted, Frame* gone) {
    if (!key || len > kFrameMax) return false;
    if (!query && (!bytes || len == 0)) return false;

    Frame* slot = nullptr;
    std::uint32_t before[4] = {shown, shown, 0, 0};
    for (auto& e : slots_) {
        if (!e.used || e.ieee != ieee || std::strncmp(e.key, key, kKeyMax) != 0) continue;
        if (msg && e.msg == msg) {                      // its first frame knows: the hub may show the new value by now
            std::memcpy(before, e.before, sizeof(before));
        } else if (shown) {                             // an unconfirmed write this one replaces
            if (e.before[0]) before[0] = e.before[0];
            before[2] = e.before[1];
            before[3] = e.before[2];
        }
        if (msg && e.msg != msg) { e = Frame{}; continue; }   // a frame of an older write of the key
        if (e.part == part && !slot) slot = &e;
    }
    if (!slot) {
        for (auto& e : slots_) {
            if (!e.used) { slot = &e; break; }
        }
    }
    if (!slot) {                                        // full: the oldest goes
        slot = &slots_[0];
        for (auto& e : slots_) {
            if (now_ms - e.born_ms > now_ms - slot->born_ms) slot = &e;
        }
        if (gone && now_ms - slot->born_ms <= kMaxAgeMs) *gone = *slot;   // an expired one is no loss
    }
    *slot = Frame{};
    slot->used    = true;
    slot->query   = query;
    slot->ieee    = ieee;
    std::strncpy(slot->key, key, kKeyMax);
    slot->key[kKeyMax] = '\0';
    slot->ep      = ep;
    slot->cluster = cluster;
    slot->len     = static_cast<std::uint8_t>(len);
    if (len) std::memcpy(slot->bytes, bytes, len);
    slot->born_ms = now_ms;
    slot->last_ms = now_ms;                             // the first copy went out just now
    slot->sent_tsn[0] = sent_tsn;
    slot->profile = profile;
    slot->src_ep  = src_ep;
    slot->part    = part;
    slot->gap_ms  = gap_ms;
    slot->msg     = msg;
    slot->seq     = ++seq_;
    for (int i = 0; i < 4; ++i) slot->before[i] = before[i] == wanted ? 0 : before[i];
    return true;
}

void Queue::note_resend(const Frame& taken, std::uint8_t tsn) {
    if (tsn == 0) return;                               // the send failed: nothing is on the air
    for (auto& e : slots_) {
        // `tries` tells the entry take_due copied from one a newer hold replaced under the same key (tries 0).
        if (!e.used || e.query || e.ieee != taken.ieee || e.tries != taken.tries || e.part != taken.part ||
            std::strncmp(e.key, taken.key, kKeyMax) != 0) continue;
        e.sent_tsn[1] = e.sent_tsn[0];
        e.sent_tsn[0] = tsn;
        return;
    }
}

bool Queue::on_write_rsp(std::uint64_t ieee, std::uint16_t cluster, std::uint8_t tsn) {
    if (tsn == 0) return false;                         // 0 is the placeholder and "nothing sent", never a reply's TSN
    for (auto& e : slots_) {
        if (!e.used || e.query || e.ieee != ieee || e.cluster != cluster) continue;
        if (e.sent_tsn[0] != tsn && e.sent_tsn[1] != tsn) continue;
        // The held frame must be a global (frame type 0) Write Attributes (0x02) or Write Attributes Undivided
        // (0x03): the Write Attributes Response answers both (ZCL 2.5.6.4). Same header idiom as holdable():
        // a manufacturer code adds two bytes, so the command id sits at byte 4 instead of byte 2. Its TSN byte is
        // the library's placeholder; the numbers sent are in sent_tsn.
        if (e.len < 3 || (e.bytes[0] & 0x03) != 0x00) continue;
        const std::size_t hdr = (e.bytes[0] & 0x04) ? 5 : 3;
        if (e.len < hdr || (e.bytes[hdr - 1] != 0x02 && e.bytes[hdr - 1] != 0x03)) continue;
        e = Frame{};
        return true;
    }
    return false;
}

bool Queue::take_due(std::uint32_t now_ms, Frame& out) {
    Frame* first = nullptr;   // the frames of one write go in the order they were sent (W6-H4)
    for (auto& e : slots_)
        if (e.used && e.due && (!first || e.seq - first->seq > 0x7FFFFFFFu)) first = &e;
    if (!first) return false;
    first->due     = false;
    first->tries  += 1;
    first->last_ms = now_ms;
    out = *first;
    return true;
}

std::size_t Queue::drop(std::uint64_t ieee) {
    std::size_t n = 0;
    for (auto& e : slots_)
        if (e.used && e.ieee == ieee) { e = Frame{}; ++n; }
    return n;
}

std::size_t Queue::pending(std::uint64_t ieee) const {
    std::size_t n = 0;
    for (const auto& e : slots_) {
        if (e.used && e.ieee == ieee) ++n;
    }
    return n;
}

// ── HeldQueue ──
namespace {
bool fits(const char* s, std::size_t max) { return s && std::strlen(s) <= max; }
bool older(std::uint32_t a, std::uint32_t b) { return b - a < 0x80000000u && a != b; }   // a was taken before b
}  // namespace

bool HeldQueue::put(const Held& h, bool* pushed_out, Held* evicted) {
    if (pushed_out) *pushed_out = false;
    if (!fits(h.qkey, kQueueKeyMax) || !fits(h.key, kKeyMax) || std::strlen(h.text) > kTextMax) return false;
    Held* slot = nullptr;
    for (auto& e : slots_)
        if (e.used && e.ieee == h.ieee && std::strcmp(e.qkey, h.qkey) == 0) { slot = &e; break; }
    std::uint32_t seq = 0;
    if (slot) {
        seq = slot->seq;   // z2m: {...queue, [key]: send} keeps the key's place
    } else {
        for (auto& e : slots_)
            if (!e.used) { slot = &e; break; }
        if (!slot) {
            slot = &slots_[0];
            for (auto& e : slots_)
                if (older(e.seq, slot->seq)) slot = &e;
            if (pushed_out) *pushed_out = true;
            if (evicted) *evicted = *slot;
        }
        seq = ++seq_;
    }
    *slot = h;
    slot->used = true;
    slot->due  = false;
    slot->seq  = seq;
    return true;
}

std::size_t HeldQueue::drop(std::uint64_t ieee) {
    std::size_t n = 0;
    for (auto& e : slots_)
        if (e.used && e.ieee == ieee) { e = Held{}; ++n; }
    return n;
}

std::size_t HeldQueue::flush(std::uint64_t ieee, std::uint16_t nwk) {
    std::size_t n = 0;
    for (auto& e : slots_) {
        if (!e.used || e.ieee != ieee) continue;
        e.due = true;
        e.nwk = nwk;
        ++n;
    }
    return n;
}

bool HeldQueue::take_due(Held& out) {
    Held* first = nullptr;
    for (auto& e : slots_)
        if (e.used && e.due && (!first || older(e.seq, first->seq))) first = &e;
    if (!first) return false;
    out = *first;
    *first = Held{};
    return true;
}

std::size_t HeldQueue::pending(std::uint64_t ieee) const {
    std::size_t n = 0;
    for (const auto& e : slots_)
        if (e.used && e.ieee == ieee) ++n;
    return n;
}

// ── LaterQueue ──
bool LaterQueue::push(const Later& l) {
    if (l.len == 0 || l.len > kFrameMax) return false;
    for (auto& e : slots_) {
        if (e.used) continue;
        e = l;
        e.used = true;
        e.seq  = ++seq_;
        return true;
    }
    return false;
}

bool LaterQueue::take_due(std::uint32_t now_ms, Later& out) {
    Later* first = nullptr;
    for (auto& e : slots_) {
        if (!e.used || static_cast<std::int32_t>(now_ms - e.due_ms) < 0) continue;
        if (!first || older(e.seq, first->seq)) first = &e;
    }
    if (!first) return false;
    out = *first;
    *first = Later{};
    return true;
}

std::uint32_t LaterQueue::wait_ms(std::uint32_t now_ms, std::uint32_t cap_ms) const {
    std::uint32_t w = cap_ms;
    for (const auto& e : slots_) {
        if (!e.used) continue;
        const auto left = static_cast<std::int32_t>(e.due_ms - now_ms);
        const std::uint32_t l = left > 0 ? static_cast<std::uint32_t>(left) : 0;
        if (l < w) w = l;
    }
    return w;
}

}  // namespace zhac_wake
