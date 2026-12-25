// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "meter_poll.hpp"

namespace zhac_meter {

bool stays_awake(std::uint8_t power_source, std::uint8_t logical_type) {
    const std::uint8_t ps = power_source & 0x7F;
    return ps != 0x03 && (logical_type == 1 || ps == 0x01);
}

std::size_t reads_for(std::uint8_t flags, Read out[2]) {
    std::size_t n = 0;
    if (flags & kElectrical) {
        // rmsVoltage 0x0505, rmsCurrent 0x0508, activePower 0x050B
        out[n++] = Read{0x0B04, 3, {0x05, 0x05, 0x08, 0x05, 0x0B, 0x05}};
    }
    if (flags & kMetering) {
        out[n++] = Read{0x0702, 1, {0x00, 0x00, 0, 0, 0, 0}};   // currentSummDelivered
    }
    return n;
}

std::uint8_t poll_endpoint(const std::uint8_t* eps, int n) {
    return eps && n > 0 && eps[0] ? eps[0] : 1;
}

std::uint32_t stagger(std::uint64_t ieee, std::uint32_t interval_ms) {
    if (interval_ms == 0) return 0;
    const std::uint64_t h = ieee * 0x9E3779B97F4A7C15ull;   // Fibonacci hash
    return static_cast<std::uint32_t>((h >> 32) % interval_ms);
}

namespace {

// The interval times the backoff, capped, plus the device's own jitter.
std::uint32_t ping_wait(std::uint64_t ieee, std::uint32_t interval_ms, std::uint32_t backoff_x2) {
    const std::uint64_t ms = static_cast<std::uint64_t>(interval_ms) * backoff_x2 / 2;
    return static_cast<std::uint32_t>(ms < kPingMaxMs ? ms : kPingMaxMs) + stagger(ieee, kPingJitterMs);
}

// The slot longest past its time, leaving out taken[0..n); nullptr when none is due. `late`: ms past the slot's
// time, negative when it is not due. Not the first due one: over budget, the front of the table is due again before
// its end was ever reached.
template <class Slot, std::size_t N, class Late>
const Slot* most_overdue(const Slot (&slots)[N], const Due* taken, std::size_t n, Late late) {
    const Slot* best = nullptr;
    std::int32_t best_late = -1;
    for (const auto& s : slots) {
        const std::int32_t l = late(s);
        if (l <= best_late) continue;
        bool out = false;
        for (std::size_t i = 0; i < n; ++i) out |= taken[i].ieee == s.ieee;
        if (out) continue;
        best = &s;
        best_late = l;
    }
    return best;
}

}  // namespace

Scheduler::Slot* Scheduler::find(std::uint64_t ieee) {
    for (auto& s : slots_) if (s.ieee == ieee) return &s;
    return nullptr;
}

bool Scheduler::add(std::uint64_t ieee, std::uint16_t nwk, std::uint8_t flags,
                    std::uint32_t now_ms, std::uint32_t interval_ms,
                    bool awake, std::uint8_t ping_ep, std::uint32_t ping_interval_ms) {
    if (ieee == 0) return false;
    Slot* s = find(ieee);
    if (!s) {
        s = find(0);
        if (!s) return false;
        *s = Slot{};
        s->ieee        = ieee;
        s->due_ms      = now_ms + stagger(ieee, interval_ms);
        s->backoff_x2  = 2;
        s->ping_due_ms = now_ms + ping_wait(ieee, ping_interval_ms, 2);
        s->heard_ms    = now_ms;
    }
    s->nwk = nwk;
    s->flags = flags;
    s->watched = ping_interval_ms != 0;
    s->awake = awake && s->watched;
    s->ping_ep = ping_ep ? ping_ep : 1;
    s->seen = true;
    return true;
}

bool Scheduler::known(std::uint64_t ieee) const {
    if (ieee == 0) return false;
    for (const auto& s : slots_) if (s.ieee == ieee) return true;
    return false;
}

void Scheduler::forget(std::uint64_t ieee) {
    if (ieee == 0) return;
    if (Slot* s = find(ieee)) *s = Slot{};
}

void Scheduler::begin_scan() {
    for (auto& s : slots_) s.seen = false;
}

bool Scheduler::refresh(std::uint64_t ieee, std::uint16_t nwk, bool awake) {
    Slot* s = ieee ? find(ieee) : nullptr;
    if (!s) return false;
    s->nwk = nwk;
    s->seen = true;
    awake = awake && s->watched;
    if (s->awake != awake) {   // pinged from now on, or no longer: a new start for the ping
        s->awake = awake;
        s->waiting = false;
        s->backoff_x2 = 2;
    }
    return true;
}

void Scheduler::end_scan() {
    for (auto& s : slots_) if (s.ieee && !s.seen) s = Slot{};
}

std::size_t Scheduler::take_due(std::uint32_t now_ms, Due* out, std::size_t max) {
    const auto late = [now_ms](const Slot& s) {
        return s.ieee && s.flags ? static_cast<std::int32_t>(now_ms - s.due_ms) : -1;
    };
    std::size_t n = 0;
    while (n < max) {
        const Slot* s = most_overdue(slots_, out, n, late);
        if (!s) break;
        out[n++] = Due{s->ieee, s->nwk, s->flags, 0};
    }
    return n;
}

bool Scheduler::polled(std::uint64_t ieee, std::uint32_t now_ms, std::uint32_t interval_ms,
                       bool ok) {
    Slot* s = find(ieee);
    if (!s) return false;
    s->due_ms = now_ms + interval_ms;
    if (ok) { s->warned = false; return false; }
    if (s->warned) return false;
    s->warned = true;
    return true;
}

bool Scheduler::heard(std::uint64_t ieee, std::uint32_t now_ms, std::uint32_t interval_ms) {
    Slot* s = ieee ? find(ieee) : nullptr;
    if (!s) return false;
    s->heard_ms = now_ms;
    if (!s->awake) {   // not pinged: only an offline verdict to take back
        const bool back = s->offline;
        s->offline = false;
        return back;
    }
    // Offline, pinged already, or due and still waiting for its turn. Offline counts on its own: at the longest
    // interval the backoff cannot grow, and a device back from offline must be reported (research 2026-11-18 B7).
    const bool silence = s->offline || s->backoff_x2 > 2 || static_cast<std::int32_t>(now_ms - s->ping_due_ms) >= 0;
    s->waiting = s->offline = false;
    s->backoff_x2 = 2;
    s->ping_due_ms = now_ms + ping_wait(ieee, interval_ms, 2);
    return silence;
}

std::size_t Scheduler::take_ping_due(std::uint32_t now_ms, Due* out, std::size_t max) {
    const auto late = [now_ms](const Slot& s) {
        return s.ieee && s.awake ? static_cast<std::int32_t>(now_ms - s.ping_due_ms) : -1;
    };
    std::size_t n = 0;
    while (n < max) {
        const Slot* s = most_overdue(slots_, out, n, late);
        if (!s) break;
        out[n++] = Due{s->ieee, s->nwk, s->flags, s->ping_ep};
    }
    return n;
}

bool Scheduler::pinged(std::uint64_t ieee, std::uint32_t now_ms, std::uint32_t interval_ms) {
    Slot* s = find(ieee);
    if (!s || !s->awake) return false;
    const bool missed = s->backoff_x2 == 3;   // set by the previous ping, not reset by an answer
    if (static_cast<std::uint64_t>(interval_ms) * s->backoff_x2 / 2 < kPingMaxMs) {
        s->backoff_x2 = s->backoff_x2 == 2 ? 3 : s->backoff_x2 * 2;
    }
    s->ping_due_ms = now_ms + ping_wait(ieee, interval_ms, s->backoff_x2);
    s->ping_sent_ms = now_ms;
    s->waiting = true;
    return missed;
}

std::size_t Scheduler::take_offline(std::uint32_t now_ms, std::uint64_t* out, std::size_t max) {
    std::size_t n = 0;
    for (auto& s : slots_) {
        if (n >= max) break;
        if (!s.ieee || !s.watched || s.offline) continue;
        const std::uint32_t quiet = now_ms - s.heard_ms;
        const bool gone = s.awake ? s.waiting && now_ms - s.ping_sent_ms >= kOfflineMs && quiet >= kActiveOfflineMs
                                  : quiet >= kPassiveOfflineMs;
        if (!gone) continue;
        s.offline = true;
        out[n++] = s.ieee;
    }
    return n;
}

void Scheduler::not_sent(std::uint64_t ieee) {
    if (Slot* s = find(ieee)) s->waiting = false;
}

void Scheduler::unreachable(std::uint64_t ieee, std::uint32_t now_ms) {
    Slot* s = ieee ? find(ieee) : nullptr;
    if (!s || !s->awake || s->offline) return;
    s->waiting = true;
    s->ping_sent_ms = now_ms - kOfflineMs;   // as if pinged long enough ago
}

bool Scheduler::offline(std::uint64_t ieee) const {
    for (const auto& s : slots_) {
        if (s.ieee == ieee) return ieee && s.offline;
    }
    return false;
}

namespace {
std::uint32_t row_every_ms(std::uint16_t every_s) {
    if (!every_s) return kDefaultPollMs;
    return static_cast<std::uint32_t>(every_s < kMinPollS ? kMinPollS : every_s) * 1000u;
}
}  // namespace

bool Scheduler::set_rows(std::uint64_t ieee, const void* def, const PollRow* rows, std::size_t n,
                         std::uint32_t now_ms) {
    Slot* s = ieee ? find(ieee) : nullptr;
    if (!s) return false;
    s->def  = def;
    s->rows = 0;
    for (std::size_t i = 0; rows && i < n && s->rows < kPollRows; ++i) {
        const std::uint8_t r = s->rows++;
        s->row_step[r]    = rows[i].step;
        s->row_every_s[r] = rows[i].every_s;
        s->row_due_ms[r]  = now_ms + stagger(ieee, row_every_ms(rows[i].every_s));
    }
    return true;
}

std::size_t Scheduler::take_rows_due(std::uint32_t now_ms, RowDue* out, std::size_t max, std::size_t* due) {
    // ponytail: one scan of the table per row handed out (max is kMaxPerTick, 2): 2 x 800 row checks a tick.
    std::size_t n = 0, total = 0;
    for (const auto& s : slots_)
        for (std::uint8_t r = 0; s.ieee && r < s.rows; ++r)
            total += static_cast<std::int32_t>(now_ms - s.row_due_ms[r]) >= 0;
    if (due) *due = total;
    while (n < max && n < total) {
        const Slot*  best = nullptr;
        std::uint8_t best_r = 0;
        std::uint32_t best_late = 0;
        for (const auto& s : slots_) {
            for (std::uint8_t r = 0; s.ieee && r < s.rows; ++r) {
                const std::int32_t late = static_cast<std::int32_t>(now_ms - s.row_due_ms[r]);
                if (late < 0) continue;
                bool taken = false;   // handed out already this call
                for (std::size_t i = 0; i < n && !taken; ++i) taken = out[i].ieee == s.ieee && out[i].step == s.row_step[r];
                if (taken || (best && static_cast<std::uint32_t>(late) <= best_late)) continue;
                best = &s;
                best_r = r;
                best_late = static_cast<std::uint32_t>(late);
            }
        }
        if (!best) break;
        out[n++] = RowDue{best->ieee, best->nwk, best->def, best->row_step[best_r]};
    }
    return n;
}

void Scheduler::row_polled(std::uint64_t ieee, std::uint8_t step, std::uint32_t now_ms) {
    Slot* s = ieee ? find(ieee) : nullptr;
    for (std::uint8_t r = 0; s && r < s->rows; ++r) {
        if (s->row_step[r] == step) s->row_due_ms[r] = now_ms + row_every_ms(s->row_every_s[r]);
    }
}

}  // namespace zhac_meter
