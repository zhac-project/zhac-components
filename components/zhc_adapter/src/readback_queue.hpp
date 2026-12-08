// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Attribute reads a converter asked for after its command (embedded-zhc
// `TzReadBack`: z2m's read-back after a move stop, a step, a colour command).
//
// A light that moves or fades reports nothing when it stops, so the hub asks
// for the attribute a moment later. The adapter queues one entry per (device,
// endpoint, cluster, manufacturer code) and the wake task sends it when it is due. A second
// request for a queued key adds its attributes and takes the later due time,
// so two attributes of one cluster (and two commands in a row) leave in ONE
// read frame. When the table is full the oldest request is dropped. Pure C++,
// no ESP-IDF, so the policy has a host test (test/host); the adapter adds the
// lock, the wake task and the read hook.
#pragma once

#include <cstddef>
#include <cstdint>

namespace zhac_readback {

constexpr std::size_t kSlots    = 8;
constexpr std::size_t kMaxAttrs = 6;   // the widest cluster read back is lightingColorCtrl

struct Entry {
    std::uint64_t ieee;
    std::uint16_t nwk;
    std::uint8_t  ep;
    std::uint16_t cluster;
    std::uint16_t manu;                // 0 = profile-wide; else the manufacturer code the read frame carries
    std::uint8_t  count;               // attribute ids in attrs
    std::uint16_t attrs[kMaxAttrs];
    std::uint32_t due_ms;
};

enum class Add : std::uint8_t { Queued, Merged, DroppedOldest };

class Queue {
public:
    // Ask for `attr` of `cluster` at `due_ms`, manufacturer-specific with code `manu` when non-zero (Hue 0xFC03,
    // 0x100B): another frame than a profile-wide read of that cluster. DroppedOldest: the table was full and the least
    // recently requested entry went to make room (the caller logs it). An attribute beyond kMaxAttrs is dropped, not
    // the entry.
    Add add(std::uint64_t ieee, std::uint16_t nwk, std::uint8_t ep, std::uint16_t cluster,
            std::uint16_t attr, std::uint32_t due_ms, std::uint16_t manu = 0) {
        Slot* hit = nullptr;
        Slot* free_slot = nullptr;
        Slot* oldest = nullptr;
        for (auto& s : slots_) {
            if (!s.used) { if (!free_slot) free_slot = &s; continue; }
            if (s.e.ieee == ieee && s.e.ep == ep && s.e.cluster == cluster && s.e.manu == manu) hit = &s;
            if (!oldest || static_cast<std::int32_t>(oldest->seq - s.seq) > 0) oldest = &s;
        }
        if (hit) {
            Entry& e = hit->e;
            bool have = false;
            for (std::uint8_t i = 0; i < e.count; ++i) have = have || e.attrs[i] == attr;
            if (!have && e.count < kMaxAttrs) e.attrs[e.count++] = attr;
            if (later(due_ms, e.due_ms)) e.due_ms = due_ms;
            e.nwk = nwk;
            hit->seq = ++seq_;
            return Add::Merged;
        }
        Add r = Add::Queued;
        Slot* s = free_slot;
        if (!s) { s = oldest; r = Add::DroppedOldest; }
        *s = Slot{};
        s->used = true;
        s->seq = ++seq_;
        s->e = Entry{ieee, nwk, ep, cluster, manu, 1, {attr}, due_ms};
        return r;
    }

    // Take the entry that has been due the longest. False when none is due at `now_ms`.
    bool take_due(std::uint32_t now_ms, Entry& out) {
        Slot* best = nullptr;
        for (auto& s : slots_) {
            if (!s.used || later(s.e.due_ms, now_ms)) continue;
            if (!best || later(best->e.due_ms, s.e.due_ms)) best = &s;
        }
        if (!best) return false;
        out = best->e;
        *best = Slot{};
        return true;
    }

    // How long the wake task may sleep: until the next entry is due (0 = one already is), at most `max_ms`.
    std::uint32_t wait_ms(std::uint32_t now_ms, std::uint32_t max_ms) const {
        std::uint32_t w = max_ms;
        for (const auto& s : slots_) {
            if (!s.used) continue;
            const std::uint32_t d = later(s.e.due_ms, now_ms) ? s.e.due_ms - now_ms : 0;
            if (d < w) w = d;
        }
        return w;
    }

    std::size_t size() const {
        std::size_t n = 0;
        for (const auto& s : slots_) n += s.used ? 1 : 0;
        return n;
    }

private:
    struct Slot {
        bool          used = false;
        std::uint32_t seq = 0;    // when it was last requested; the smallest is the oldest
        Entry         e{};
    };
    // a after b on the wrapping 32-bit ms clock
    static bool later(std::uint32_t a, std::uint32_t b) { return static_cast<std::int32_t>(a - b) > 0; }

    Slot          slots_[kSlots] = {};
    std::uint32_t seq_ = 0;
};

}  // namespace zhac_readback
