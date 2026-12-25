// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// Meter polling policy (src/meter_poll.hpp): which devices are read, which
// attributes, how often, staggered, capped, and when polling stops. Then the
// availability pings: who is pinged, when, and how they back off.
#include <cassert>
#include <cstdint>
#include <cstdio>

#include "meter_poll.hpp"

using namespace zhac_meter;

static const std::uint64_t kPlug  = 0xA4C1380000000001ull;
static const std::uint64_t kPlug2 = 0xA4C1380000000002ull;
static const std::uint32_t kMin   = 60u * 1000u;
static const std::uint8_t  kBoth  = kElectrical | kMetering;

// Collect everything due at `now` (up to the cap) and ack it as sent.
static std::size_t poll(Scheduler& s, std::uint32_t now, Due* out = nullptr) {
    Due tmp[kMaxPerTick];
    Due* d = out ? out : tmp;
    const std::size_t n = s.take_due(now, d, kMaxPerTick);
    for (std::size_t i = 0; i < n; ++i) s.polled(d[i].ieee, now, kMin);
    return n;
}

static void test_reads_carry_z2m_attrs() {
    Read r[2];
    assert(reads_for(kElectrical, r) == 1);
    assert(r[0].cluster == 0x0B04 && r[0].count == 3);
    const std::uint8_t em[] = {0x05, 0x05, 0x08, 0x05, 0x0B, 0x05};  // 0x0505 0x0508 0x050B LE
    for (int i = 0; i < 6; ++i) assert(r[0].attrs_le[i] == em[i]);

    assert(reads_for(kBoth, r) == 2);
    assert(r[1].cluster == 0x0702 && r[1].count == 1);
    assert(r[1].attrs_le[0] == 0x00 && r[1].attrs_le[1] == 0x00);    // currentSummDelivered

    assert(reads_for(kMetering, r) == 1 && r[0].cluster == 0x0702);
    assert(reads_for(0, r) == 0);
}

// A poll reads the cluster on the endpoint the node lists it on (ubisys S2: seMetering on 5, z2m
// pollCurrentSummDelivered(5)); endpoint 1 (tuya electricityMeasurementPoll's) when none is known.
static void test_poll_endpoint_is_the_clusters() {
    const std::uint8_t s2[] = {5};
    assert(poll_endpoint(s2, 1) == 5);
    const std::uint8_t two[] = {3, 4};
    assert(poll_endpoint(two, 2) == 3);       // the first the descriptors list
    assert(poll_endpoint(two, 0) == 1);       // no endpoint lists it
    assert(poll_endpoint(two, -1) == 1);      // descriptors not known
    assert(poll_endpoint(nullptr, -1) == 1);
}

// z2m's "active" devices: a router not on battery, or single-phase mains.
static void test_who_stays_awake() {
    assert(stays_awake(0x01, 2) && stays_awake(0x81, 0));    // single-phase mains, also with a backup battery
    assert(stays_awake(0x00, 1) && stays_awake(0x04, 1));    // a router: power source unknown, DC
    assert(!stays_awake(0x03, 1) && !stays_awake(0x83, 1));  // battery, even as a router
    assert(!stays_awake(0x00, 2));                           // end device, power source unknown (HOBEIAN ZG-102ZA)
    assert(!stays_awake(0x00, 0));                           // the interview learnt neither
    assert(!stays_awake(0x04, 2) && !stays_awake(0x02, 0));  // DC, 3-phase: only as a router
}

static void test_polls_every_interval() {
    Scheduler s;
    s.add(kPlug, 0x1234, kBoth, 0, kMin);
    const std::uint32_t first = stagger(kPlug, kMin);
    assert(first < kMin);
    if (first > 0) assert(poll(s, first - 1) == 0);
    Due d[kMaxPerTick];
    assert(poll(s, first, d) == 1);
    assert(d[0].ieee == kPlug && d[0].nwk == 0x1234 && d[0].flags == kBoth);
    assert(poll(s, first + 1) == 0);
    assert(poll(s, first + kMin - 1) == 0);
    assert(poll(s, first + kMin) == 1);
    assert(poll(s, first + 2 * kMin) == 1);
}

// I-2: a failed read backs off to the full interval, same as a successful
// one, instead of retrying every kTickMs. The caller (zhc_adapter's
// meter_tick) always calls polled(..., ok) whether the send succeeded or
// not -- this pins that behaviour at the Scheduler level.
static void test_failed_poll_backs_off_to_interval() {
    Scheduler s;
    s.add(kPlug, 1, kBoth, 0, kMin);
    Due d[kMaxPerTick];
    const std::uint32_t t = stagger(kPlug, kMin);
    assert(s.take_due(t, d, kMaxPerTick) == 1);
    assert(s.polled(kPlug, t, kMin, false) == true);      // first failure: log once
    assert(s.take_due(t + kTickMs, d, kMaxPerTick) == 0);  // no retry next 5 s tick
    assert(s.take_due(t + kMin - 1, d, kMaxPerTick) == 0);
    assert(s.take_due(t + kMin, d, kMaxPerTick) == 1);     // retried after the interval
}

// Warn once per failure streak; a success resets it so the next failure
// warns again.
static void test_failure_streak_warns_once() {
    Scheduler s;
    s.add(kPlug, 1, kBoth, 0, kMin);
    std::uint32_t t = stagger(kPlug, kMin);
    assert(s.polled(kPlug, t, kMin, false) == true);    // 1st failure in streak: warn
    assert(s.polled(kPlug, t, kMin, false) == false);   // still in streak: silent
    assert(s.polled(kPlug, t, kMin, false) == false);   // still in streak: silent
    assert(s.polled(kPlug, t, kMin, true)  == false);   // success resets the streak
    assert(s.polled(kPlug, t, kMin, false) == true);    // new streak: warn again
}

static void test_stagger_spreads_devices() {
    // Distinct devices land on distinct offsets inside one interval.
    int same = 0;
    for (std::uint64_t i = 1; i <= 20; ++i) {
        for (std::uint64_t j = i + 1; j <= 20; ++j) {
            if (stagger(0xA4C1380000000000ull + i, kMin) == stagger(0xA4C1380000000000ull + j, kMin)) ++same;
        }
    }
    assert(same == 0);
    assert(stagger(kPlug, kMin) != stagger(kPlug2, kMin));
}

static void test_flagless_or_battery_never_polled() {
    Scheduler s;
    s.add(kPlug, 1, 0, 0, kMin);                   // no meter_poll in its def
    assert(s.known(kPlug));                        // tracked, so no re-lookup
    for (std::uint32_t t = 0; t < 3 * kMin; t += kTickMs) assert(poll(s, t) == 0);
}

static void test_removed_device_stops() {
    Scheduler s;
    s.add(kPlug, 1, kBoth, 0, kMin);
    s.add(kPlug2, 2, kBoth, 0, kMin);
    s.forget(kPlug);
    assert(!s.known(kPlug));
    Due d[kMaxPerTick];
    assert(poll(s, 2 * kMin, d) == 1 && d[0].ieee == kPlug2);
    assert(poll(s, 4 * kMin, d) == 1 && d[0].ieee == kPlug2);
    s.forget(kPlug2);
    assert(poll(s, 6 * kMin) == 0);
}

static void test_scan_sweeps_devices_gone_from_pool() {
    Scheduler s;
    s.add(kPlug, 1, kBoth, 0, kMin);
    s.add(kPlug2, 2, kBoth, 0, kMin);
    s.begin_scan();
    assert(s.refresh(kPlug2, 0x9999, false));      // still in the pool, new nwk
    assert(!s.refresh(0xDEADull, 1, false));       // never added
    s.end_scan();
    assert(!s.known(kPlug) && s.known(kPlug2));
    Due d[kMaxPerTick];
    assert(poll(s, kMin, d) == 1 && d[0].ieee == kPlug2 && d[0].nwk == 0x9999);
}

static void test_in_flight_cap() {
    Scheduler s;
    for (std::uint64_t i = 1; i <= 10; ++i) s.add(i, static_cast<std::uint16_t>(i), kBoth, 0, kMin);
    // All due at once (well past every stagger): at most kMaxPerTick per tick,
    // the rest wait for the next ticks, none is lost.
    std::uint32_t t = kMin;
    std::size_t total = 0;
    for (int tick = 0; tick < 10; ++tick, t += kTickMs) {
        const std::size_t n = poll(s, t);
        assert(n <= kMaxPerTick);
        total += n;
    }
    assert(total == 10);
}

// More plugs than one interval has room for (24 at 2 a tick): all are read, each a little less often.
static void test_more_plugs_than_the_budget() {
    Scheduler s;
    for (std::uint64_t i = 1; i <= 40; ++i) s.add(i, static_cast<std::uint16_t>(i), kBoth, 0, kMin);
    int reads[41] = {};
    Due d[kMaxPerTick];
    for (std::uint32_t t = 0; t < 60 * kMin; t += kTickMs) {
        const std::size_t n = poll(s, t, d);
        assert(n < 2 || d[0].ieee != d[1].ieee);
        for (std::size_t i = 0; i < n; ++i) ++reads[d[i].ieee];
    }
    for (int i = 1; i <= 40; ++i) assert(reads[i] >= 34 && reads[i] <= 37);   // 1440 reads an hour / 40
}

static void test_table_full() {
    Scheduler s;
    for (std::uint64_t i = 1; i <= kSlots; ++i) assert(s.add(i, 1, kBoth, 0, kMin));
    assert(!s.add(kSlots + 1, 1, kBoth, 0, kMin));
    assert(s.add(1, 7, kBoth, 0, kMin));           // re-add of a known one is fine
}

static void test_wraparound() {
    Scheduler s;
    const std::uint32_t now = 0xFFFFFFFFu - 1000u;
    s.add(kPlug, 1, kBoth, now, kMin);
    assert(poll(s, now + stagger(kPlug, kMin)) == 1);   // crosses 2^32 fine
}

// ── Availability pings (z2m availability.active) ─────────────────────

static const std::uint32_t kPing = 10u * kMin;   // z2m availability.active.timeout

// Take the pings due at `now` (one per tick, as meter_tick does) and ack them as sent.
static std::size_t ping(Scheduler& s, std::uint32_t now, Due* out = nullptr) {
    Due tmp[1];
    Due* d = out ? out : tmp;
    const std::size_t n = s.take_ping_due(now, d, 1);
    for (std::size_t i = 0; i < n; ++i) s.pinged(d[i].ieee, now, kPing);
    return n;
}

static void add_awake(Scheduler& s, std::uint64_t ieee, std::uint32_t now = 0, std::uint8_t ep = 1) {
    assert(s.add(ieee, 0x1234, 0, now, kMin, true, ep, kPing));
}

static void test_quiet_device_is_pinged() {
    Scheduler s;
    add_awake(s, kPlug, 0, 11);
    const std::uint32_t at = kPing + stagger(kPlug, kPingJitterMs);
    assert(ping(s, at - 1) == 0);
    Due d[1];
    assert(ping(s, at, d) == 1);
    assert(d[0].ieee == kPlug && d[0].nwk == 0x1234 && d[0].ep == 11);
    assert(poll(s, at) == 0);                      // no meter read: its def has no meter_poll
}

static void test_heard_device_is_not_pinged() {
    Scheduler s;
    add_awake(s, kPlug);
    const std::uint32_t j = stagger(kPlug, kPingJitterMs);
    for (std::uint32_t t = 0; t < 5 * kPing; t += kMin) {   // reports every minute
        s.heard(kPlug, t, kPing);
        assert(ping(s, t) == 0);
    }
    const std::uint32_t last = 5 * kPing - kMin;
    assert(ping(s, last + kPing + j - 1) == 0);
    assert(ping(s, last + kPing + j) == 1);        // quiet since the last report
}

// A re-interview that learns the device's class applies at the next pool scan, without a restart (review
// 2026-11-27): a router whose node descriptor the join missed is pinged once it is known.
static void test_refresh_takes_the_class_again() {
    Scheduler s;
    assert(s.add(kPlug, 1, 0, 0, kMin, false, 1, kPing));             // class unknown: not pinged
    assert(ping(s, 2 * kPing + kPingJitterMs) == 0);
    s.begin_scan();
    assert(s.refresh(kPlug, 1, true));                                 // a router after all
    s.end_scan();
    assert(ping(s, 2 * kPing + kPingJitterMs) == 1);                   // pinged from now on
    s.begin_scan();
    assert(s.refresh(kPlug, 1, false));                                // and an end device again
    s.end_scan();
    assert(ping(s, 10 * kPing) == 0);
    Scheduler off;                                                     // availability off: never pinged
    assert(off.add(kPlug2, 2, 0, 0, kMin, false, 1, 0));
    assert(off.refresh(kPlug2, 2, true) && ping(off, 10 * kPing) == 0);
}

static void test_sleepy_device_is_never_pinged() {
    Scheduler s;
    assert(s.add(kPlug, 1, 0, 0, kMin, false, 1, kPing));
    assert(s.add(kPlug2, 2, 0, 0, kMin, true, 1, 0));     // pings off (interval 0)
    for (std::uint32_t t = 0; t < 48u * 60u * kMin; t += kMin) assert(ping(s, t) == 0);
}

// z2m's backoff: an unanswered ping is tried again after 1.5x the timeout,
// then twice as long each time (10, 15, 30, 60, 120 min ...), up to a day.
static void test_unanswered_pings_back_off() {
    Scheduler s;
    add_awake(s, kPlug);
    const std::uint32_t j = stagger(kPlug, kPingJitterMs);
    std::uint32_t t = kPing + j;
    assert(ping(s, t) == 1);
    const std::uint32_t gaps_min[] = {15, 30, 60, 120, 240, 480, 960, 1440, 1440};
    for (const std::uint32_t gap : gaps_min) {
        const std::uint32_t next = t + gap * kMin + j;
        assert(ping(s, next - 1) == 0);
        assert(ping(s, next) == 1);
        t = next;
    }
}

static void test_answer_resets_the_backoff() {
    Scheduler s;
    add_awake(s, kPlug);
    const std::uint32_t j = stagger(kPlug, kPingJitterMs);
    std::uint32_t t = kPing + j;
    assert(ping(s, t) == 1);                       // unanswered
    t += 15 * kMin + j;
    assert(ping(s, t) == 1);                       // this one is answered:
    s.heard(kPlug, t + 2000, kPing);
    assert(ping(s, t + 2000 + kPing + j - 1) == 0);
    assert(ping(s, t + 2000 + kPing + j) == 1);    // back to the plain timeout
}

// pinged() says true when the ping before went unanswered, once per silence.
static void test_unanswered_ping_warns_once() {
    Scheduler s;
    add_awake(s, kPlug);
    assert(!s.pinged(kPlug, 0, kPing));            // first ping: nothing missed yet
    assert(s.pinged(kPlug, 0, kPing));             // the one before got no answer
    assert(!s.pinged(kPlug, 0, kPing));            // still silent: said already
    s.heard(kPlug, 0, kPing);
    assert(!s.pinged(kPlug, 0, kPing));
    assert(s.pinged(kPlug, 0, kPing));             // a new silence warns again
}

// A pinged device is offline once it has sent nothing for kActiveOfflineMs (an hour) and left its last ping
// unanswered for kOfflineMs -- said once per silence -- and anything heard from it brings it back, as z2m's
// availability (research 2026-11-18 B7; the hour: owner, 2026-11-27).
static void test_unanswered_ping_marks_offline() {
    const std::uint32_t hour = kActiveOfflineMs;
    Scheduler s;
    add_awake(s, kPlug);                                             // heard (made) at 0
    std::uint64_t out[4];
    s.pinged(kPlug, kPing, kPing);                                   // the first ping, never answered
    assert(s.take_offline(kPing + kOfflineMs, out, 4) == 0);         // silent for 10 min only
    assert(s.take_offline(hour - 1, out, 4) == 0 && !s.offline(kPlug));
    assert(s.take_offline(hour, out, 4) == 1 && out[0] == kPlug);    // an hour of silence
    assert(s.offline(kPlug));
    assert(s.take_offline(10 * hour, out, 4) == 0);                  // once per silence
    s.pinged(kPlug, 11 * hour, kPing);                               // the next, backed-off ping
    assert(s.take_offline(11 * hour + kOfflineMs, out, 4) == 0);     // still the same silence
    s.heard(kPlug, 11 * hour + kOfflineMs + 1000, kPing);
    assert(!s.offline(kPlug));                                       // back

    const std::uint32_t t = 12 * hour;
    s.pinged(kPlug, t, kPing);
    s.heard(kPlug, t + 5000, kPing);                                 // answered in time
    assert(s.take_offline(t + 2 * hour, out, 4) == 0 && !s.offline(kPlug));   // silent, not pinged since
    s.pinged(kPlug, t + 2 * hour, kPing);                            // a silence two hours old by now
    assert(s.take_offline(t + 2 * hour + kOfflineMs - 1, out, 4) == 0);       // the ping's answer window
    assert(s.take_offline(t + 2 * hour + kOfflineMs, out, 4) == 1 && s.offline(kPlug));

    assert(s.add(kPlug2, 0x2222, 0, 0, kMin));                       // availability off: never offline
    s.pinged(kPlug2, t, kPing);
    assert(s.take_offline(t + 100 * hour, out, 4) == 0 && !s.offline(kPlug2));
    s.forget(kPlug);
    assert(!s.offline(kPlug));
}

// A command the device took neither at its address nor after the hub looked the address up again, with no answer to
// the lookup, counts as an unanswered ping (research 2026-11-18 B1): offline once the device has been silent for the
// hour as well, once per silence.
static void test_unreachable_counts_as_an_unanswered_ping() {
    const std::uint32_t hour = kActiveOfflineMs;
    Scheduler s;
    add_awake(s, kPlug);
    std::uint64_t out[4];
    s.unreachable(kPlug, 5000);
    assert(s.take_offline(5000, out, 4) == 0);                       // heard (made) 5 s ago
    assert(s.take_offline(hour, out, 4) == 1 && out[0] == kPlug && s.offline(kPlug));
    s.unreachable(kPlug, hour + 1000);                               // the same silence
    assert(s.take_offline(hour + 1000, out, 4) == 0);
    s.heard(kPlug, hour + 2000, kPing);
    assert(!s.offline(kPlug));
    assert(s.add(kPlug2, 0x2222, 0, 0, kMin, false, 1, kPing));      // sleeps: unreachable says nothing of it
    s.unreachable(kPlug2, hour + 3000);
    s.unreachable(0xA4C13800000000FFull, hour + 4000);               // unknown device: nothing
    assert(s.take_offline(2 * hour, out, 4) == 0 && !s.offline(kPlug2));
}

// A device back from offline always reports the end of its silence, also at the longest ping interval, where the
// backoff cannot grow -- else it would stay offline in Home Assistant and on the hub page (research 2026-11-18 B7).
static void test_back_from_offline_is_reported_at_the_longest_interval() {
    Scheduler s;
    add_awake(s, kPlug);
    std::uint64_t out[4];
    s.pinged(kPlug, kActiveOfflineMs, kPingMaxMs);
    assert(s.take_offline(kActiveOfflineMs + kOfflineMs, out, 4) == 1);
    assert(s.heard(kPlug, kActiveOfflineMs + kOfflineMs + 5000, kPingMaxMs));
    assert(!s.offline(kPlug));
}

// A device that is not pinged (battery, asleep between its own reports) is offline once it has sent nothing for
// kPassiveOfflineMs, 48 h (owner, 2026-11-27). Its next frame brings it back, and heard() says so, once.
static void test_sleepy_device_is_offline_after_two_days() {
    const std::uint32_t days2 = kPassiveOfflineMs;
    Scheduler s;
    assert(s.add(kPlug, 1, 0, 0, kMin, false, 1, kPing));
    std::uint64_t out[4];
    assert(!s.heard(kPlug, kMin, kPing));                            // reports, online: nothing to say
    s.unreachable(kPlug, 2 * kMin);                                  // no ping verdicts for it
    assert(s.take_offline(kMin + days2 - 1, out, 4) == 0 && !s.offline(kPlug));
    assert(s.take_offline(kMin + days2, out, 4) == 1 && out[0] == kPlug && s.offline(kPlug));
    assert(s.take_offline(kMin + 2 * days2, out, 4) == 0);           // once per silence
    assert(s.heard(kPlug, kMin + 2 * days2, kPing));                 // back, and said so
    assert(!s.offline(kPlug));
    assert(!s.heard(kPlug, kMin + 2 * days2 + 1000, kPing));
    assert(ping(s, kMin + 3 * days2) == 0);                          // and never pinged

    Scheduler off;                                                   // availability off: never offline
    assert(off.add(kPlug2, 2, 0, 0, kMin, false, 1, 0));
    assert(off.take_offline(3 * days2, out, 4) == 0 && !off.offline(kPlug2));
}

// heard() says true for the frame that ends a silence of a ping interval or
// more (in practice the answer to a ping), so the hub can tell the cloud the
// device's last_seen moved although no state changed. Once per silence.
static void test_heard_reports_the_end_of_a_silence() {
    Scheduler s;
    add_awake(s, kPlug);
    assert(!s.heard(kPlug, kMin, kPing));                 // talking: nothing to report
    assert(!s.heard(kPlug, 2 * kMin, kPing));
    const std::uint32_t due = 2 * kMin + kPing + stagger(kPlug, kPingJitterMs);
    assert(!s.heard(kPlug, due - 1, kPing));             // just under the interval
    assert(ping(s, due - 1 + kPing + kPingJitterMs) == 1);  // silent: pinged
    assert(s.heard(kPlug, due + kPing + kPingJitterMs, kPing));  // the answer ends the silence
    assert(!s.heard(kPlug, due + kPing + kPingJitterMs + 1000, kPing));
    // Quiet past the due time but not pinged yet (the queue was busy): still a silence.
    s.add(kPlug2, 2, 0, 0, kMin, true, 1, kPing);
    assert(s.heard(kPlug2, kPing + kPingJitterMs, kPing));
    assert(!s.heard(0xDEADull, kPing, kPing));           // unknown device
}

static void test_pings_go_one_per_tick() {
    Scheduler s;
    for (std::uint64_t i = 1; i <= 5; ++i) add_awake(s, i);
    std::size_t total = 0;
    for (std::uint32_t t = kPing + kPingJitterMs; t < kPing + kPingJitterMs + 5 * kTickMs; t += kTickMs) {
        total += ping(s, t);
    }
    assert(total == 5);                            // none lost, none twice
}

// More quiet devices than pings in one interval (120): a dead one is found wherever it stands in the table.
static void test_dead_device_among_many_quiet_ones() {
    Scheduler s;
    const std::uint64_t dead = 150;
    for (std::uint64_t i = 1; i <= dead; ++i) add_awake(s, i);
    std::uint64_t gone[4];
    std::uint32_t t = 0;
    for (; t < 2 * kActiveOfflineMs && !s.offline(dead); t += kTickMs) {
        Due d[1];
        if (ping(s, t, d) && d[0].ieee != dead) s.heard(d[0].ieee, t + 1000, kPing);   // the others answer
        for (std::size_t i = s.take_offline(t, gone, 4); i > 0; --i) assert(gone[i - 1] == dead);
    }
    assert(s.offline(dead) && t <= kActiveOfflineMs + kMin);
}

static void test_ping_wraparound() {
    Scheduler s;
    const std::uint32_t now = 0xFFFFFFFFu - 1000u;
    add_awake(s, kPlug, now);
    assert(ping(s, now + kPing + stagger(kPlug, kPingJitterMs)) == 1);
}


// ── Definition polls (z2m m.poll, round 2026-12-07 C10) ──────────────────
// A definition's poll rows, each on its own interval, the first at the device's offset inside it; a device with none,
// or an unknown one, gets none; a row goes again one interval after it went (sent or not); forget / end_scan end them.
static const int kDefTag = 0;   // the definition pointer the scheduler hands back

static std::size_t take_rows(Scheduler& s, std::uint32_t now, RowDue* out, std::size_t max = kMaxPerTick) {
    const std::size_t n = s.take_rows_due(now, out, max);
    for (std::size_t i = 0; i < n; ++i) s.row_polled(out[i].ieee, out[i].step, now);
    return n;
}

static void test_def_rows_poll_on_their_own_interval() {
    Scheduler s;
    assert(s.add(kPlug, 0x1234, 0, 0, kMin));
    const PollRow rows[2] = {{3, 60}, {5, 300}};   // config_steps[3] every 60 s, [5] every 5 min
    assert(s.set_rows(kPlug, &kDefTag, rows, 2, 0));
    assert(!s.set_rows(kPlug2, &kDefTag, rows, 2, 0));   // unknown device
    // One tick a second for 11 minutes: when did each row go?
    std::uint32_t went3[16] = {}, went5[4] = {};
    std::size_t n3 = 0, n5 = 0;
    RowDue d[kMaxPerTick];
    for (std::uint32_t t = 0; t <= 660000; t += 1000) {
        const std::size_t n = take_rows(s, t, d);
        for (std::size_t i = 0; i < n; ++i) {
            assert(d[i].ieee == kPlug && d[i].nwk == 0x1234 && d[i].def == &kDefTag);
            if (d[i].step == 3 && n3 < 16) went3[n3++] = t;
            if (d[i].step == 5 && n5 < 4) went5[n5++] = t;
        }
    }
    const std::uint32_t s3 = stagger(kPlug, 60000), s5 = stagger(kPlug, 300000);
    assert(n3 >= 10 && went3[0] == (s3 + 999) / 1000 * 1000);   // the first tick at or after its offset
    for (std::size_t i = 1; i < n3; ++i) assert(went3[i] - went3[i - 1] == 60000);
    assert(n5 >= 2 && went5[0] == (s5 + 999) / 1000 * 1000 && went5[1] - went5[0] == 300000);
}

static void test_def_rows_capped_and_dropped() {
    Scheduler s;
    assert(s.add(kPlug, 1, 0, 0, kMin) && s.add(kPlug2, 2, 0, 0, kMin));
    const PollRow many[6] = {{0, 10}, {1, 10}, {2, 10}, {3, 10}, {4, 10}, {5, 10}};
    assert(s.set_rows(kPlug, &kDefTag, many, 6, 0));         // only the first kPollRows are kept
    assert(s.set_rows(kPlug2, &kDefTag, many, 1, 0));
    RowDue d[16];
    const std::size_t n = s.take_rows_due(10000, d, 16);
    assert(n == kPollRows + 1);
    for (std::size_t i = 0; i < n; ++i) assert(d[i].step < kPollRows);
    assert(s.take_rows_due(10000, d, kMaxPerTick) == kMaxPerTick);   // the per-tick cap
    const PollRow none[1] = {{0, 0}};
    assert(s.set_rows(kPlug2, nullptr, none, 0, 0));          // no rows any more
    s.forget(kPlug);
    assert(s.take_rows_due(20000, d, 16) == 0);
}

static void test_def_rows_default_interval() {
    Scheduler s;
    assert(s.add(kPlug, 1, 0, 0, kMin));
    const PollRow row[1] = {{7, 0}};                          // 0 = the hub's default (60 s, z2m's)
    assert(s.set_rows(kPlug, &kDefTag, row, 1, 0));
    RowDue d[kMaxPerTick];
    std::uint32_t t = 0;
    while (take_rows(s, t, d) == 0) t += 1000;
    assert(take_rows(s, t + kDefaultPollMs - 1000, d) == 0 && take_rows(s, t + kDefaultPollMs, d) == 1);
}

// Fix round 1 (review I1): more rows due than a tick runs -- 13 devices x 2 rows at 60 s = 26 a minute against 24 --
// every row still runs, most overdue first, within two intervals of its last run; the over-budget count is told.
static void test_def_rows_fair_over_budget() {
    Scheduler s;
    const PollRow rows[2] = {{1, 60}, {2, 60}};
    for (std::uint64_t i = 0; i < 13; ++i) {
        assert(s.add(0x1000 + i, static_cast<std::uint16_t>(i), 0, 0, kMin));
        assert(s.set_rows(0x1000 + i, &kDefTag, rows, 2, 0));
    }
    std::uint32_t last[13][3] = {}, worst = 0;
    bool told = false;
    RowDue d[kMaxPerTick];
    for (std::uint32_t t = 0; t <= 30u * 60u * 1000u; t += kTickMs) {
        std::size_t due = 0;
        const std::size_t n = s.take_rows_due(t, d, kMaxPerTick, &due);
        told |= due > kMaxPerTick;
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t dev = static_cast<std::size_t>(d[i].ieee - 0x1000);
            if (last[dev][d[i].step] && t - last[dev][d[i].step] > worst) worst = t - last[dev][d[i].step];
            last[dev][d[i].step] = t ? t : 1;
            s.row_polled(d[i].ieee, d[i].step, t);
        }
    }
    for (int dev = 0; dev < 13; ++dev) assert(last[dev][1] > 25u * 60u * 1000u && last[dev][2] > 25u * 60u * 1000u);
    assert(worst <= 2 * 60000u);
    assert(told);
}

// Review M3: an interval under kMinPollS runs at kMinPollS, not every tick.
static void test_def_rows_interval_floor() {
    Scheduler s;
    assert(s.add(kPlug, 1, 0, 0, kMin));
    const PollRow row[1] = {{4, 1}};
    assert(s.set_rows(kPlug, &kDefTag, row, 1, 0));
    RowDue d[kMaxPerTick];
    std::uint32_t first = 0, second = 0;
    for (std::uint32_t t = 0; t <= 60000 && !second; t += 1000) {
        if (take_rows(s, t, d)) (first ? second : first) = t ? t : 1;
    }
    assert(first && second && second - first == kMinPollS * 1000u);
}

int main() {
    test_reads_carry_z2m_attrs();
    test_poll_endpoint_is_the_clusters();
    test_who_stays_awake();
    test_polls_every_interval();
    test_failed_poll_backs_off_to_interval();
    test_failure_streak_warns_once();
    test_stagger_spreads_devices();
    test_flagless_or_battery_never_polled();
    test_removed_device_stops();
    test_scan_sweeps_devices_gone_from_pool();
    test_in_flight_cap();
    test_more_plugs_than_the_budget();
    test_table_full();
    test_wraparound();
    test_quiet_device_is_pinged();
    test_heard_device_is_not_pinged();
    test_sleepy_device_is_never_pinged();
    test_refresh_takes_the_class_again();
    test_unanswered_pings_back_off();
    test_answer_resets_the_backoff();
    test_unanswered_ping_warns_once();
    test_heard_reports_the_end_of_a_silence();
    test_unanswered_ping_marks_offline();
    test_back_from_offline_is_reported_at_the_longest_interval();
    test_unreachable_counts_as_an_unanswered_ping();
    test_sleepy_device_is_offline_after_two_days();
    test_pings_go_one_per_tick();
    test_dead_device_among_many_quiet_ones();
    test_ping_wraparound();
    test_def_rows_poll_on_their_own_interval();
    test_def_rows_capped_and_dropped();
    test_def_rows_default_interval();
    test_def_rows_fair_over_budget();
    test_def_rows_interval_floor();
    std::puts("meter_poll: all passed");
    return 0;
}
