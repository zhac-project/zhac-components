// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// The hub's answers to a Tuya MCU's own requests on 0xEF00 (src/tuya_mcu.hpp):
// fed the frames the device sends, checked byte for byte against what z2m's
// tuyaBase sends back (zigbee-herdsman-converters v26.105.0 lib/tuya.ts).
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "tuya_mcu.hpp"

// Device -> hub (herdsman manuSpecificTuya commandsResponse): frame control
// 0x09 = cluster-specific, server to client; TSN; command; payloadSize u16 LE.
static const std::uint8_t kSyncTimeReq[]      = {0x09, 0x05, 0x24, 0x08, 0x00};  // mcuSyncTime
static const std::uint8_t kGatewayStatusReq[] = {0x09, 0x06, 0x25, 0x01, 0x00};  // mcuGatewayConnectionStatus

static const std::time_t kSummer = 1782907200;   // 2026-07-01 12:00:00 UTC
static const std::time_t kWinter = 1768478400;   // 2026-01-15 12:00:00 UTC
static const char* kKyiv = "EET-2EEST,M3.5.0/3,M10.5.0/4";

static void tz(const char* zone) {
    setenv("TZ", zone, 1);
    tzset();
}

template <std::size_t N>
static bool answers(const std::uint8_t (&req)[N], std::uint8_t time_start, std::time_t now,
                    std::uint8_t cmd, const std::uint8_t* want, std::size_t want_len) {
    std::uint8_t out[10];
    std::size_t n = 99;
    const std::uint8_t got = tuya_mcu::reply(req, N, time_start, now, out, n);
    return got == cmd && n == want_len && (want_len == 0 || std::memcmp(out, want, n) == 0);
}

static void test_gateway_status_is_connected() {
    // z2m: {payloadSize: 1, payload: 1} -> 01 00 01, whatever the time settings.
    const std::uint8_t want[] = {0x01, 0x00, 0x01};
    assert(answers(kGatewayStatusReq, 0, 0, 0x25, want, 3));
    assert(answers(kGatewayStatusReq, 1, kSummer, 0x25, want, 3));
}

static void test_sync_time_utc_and_local() {
    // payloadSize 8 (u16 LE), then UTC and local seconds, big-endian.
    tz(kKyiv);   // EEST, UTC+3
    const std::uint8_t s1970[] = {0x08, 0x00, 0x6A, 0x45, 0x01, 0x40, 0x6A, 0x45, 0x2B, 0x70};
    assert(answers(kSyncTimeReq, 1, kSummer, 0x24, s1970, 10));
    const std::uint8_t s2000[] = {0x08, 0x00, 0x31, 0xD7, 0xBD, 0xC0, 0x31, 0xD7, 0xE7, 0xF0};
    assert(answers(kSyncTimeReq, 2, kSummer, 0x24, s2000, 10));
    const std::uint8_t w1970[] = {0x08, 0x00, 0x69, 0x68, 0xD6, 0xC0, 0x69, 0x68, 0xF2, 0xE0};
    assert(answers(kSyncTimeReq, 1, kWinter, 0x24, w1970, 10));   // EET, UTC+2
    tz("UTC0");  // no timezone set: local == UTC
    const std::uint8_t utc[] = {0x08, 0x00, 0x69, 0x68, 0xD6, 0xC0, 0x69, 0x68, 0xD6, 0xC0};
    assert(answers(kSyncTimeReq, 1, kWinter, 0x24, utc, 10));
}

static void test_sync_time_not_answered() {
    assert(answers(kSyncTimeReq, 0, kSummer, 0, nullptr, 0));       // z2m timeStart "off"
    assert(answers(kSyncTimeReq, 1, 1000, 0, nullptr, 0));          // our clock not set yet
}

static void test_other_frames_ignored() {
    const std::uint8_t report[] = {0x09, 0x07, 0x02, 0x00, 0x10, 0x01, 0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0xE6};
    assert(answers(report, 1, kSummer, 0, nullptr, 0));             // dataReport
    const std::uint8_t dflt[] = {0x18, 0x05, 0x0B, 0x25, 0x00};
    assert(answers(dflt, 1, kSummer, 0, nullptr, 0));               // global Default Response
    const std::uint8_t cut[] = {0x09, 0x05};
    assert(answers(cut, 1, kSummer, 0, nullptr, 0));
    // A manufacturer code moves the command id two bytes on.
    const std::uint8_t manu[] = {0x0D, 0x02, 0x10, 0x07, 0x25, 0x01, 0x00};
    const std::uint8_t want[] = {0x01, 0x00, 0x01};
    assert(answers(manu, 0, 0, 0x25, want, 3));
}

// ── z2m forceTimeUpdates: the unsolicited push, at most once an hour ──────────

static const std::uint32_t kHour = 3600000;   // ms

static void gate_first_frame_due() {
    tuya_mcu::TimePushGate g;
    assert(g.take(0xA1, 5000));    // no push since boot
    assert(g.take(0xA2, 5000));    // another device has its own slot
    assert(!g.take(0xA1, 5001));   // and A1 is now held
}

static void gate_within_hour_not_due() {
    tuya_mcu::TimePushGate g;
    assert(g.take(0xA1, 1000));
    assert(!g.take(0xA1, 1000 + kHour - 1));   // +3 599 999 ms
    assert(g.take(0xA1, 1000 + kHour));        // the refusal recorded nothing: still due at +1 h
}

static void gate_after_hour_due() {
    tuya_mcu::TimePushGate g;
    assert(g.take(0xA1, 1000));
    assert(g.take(0xA1, 1000 + kHour));            // +3 600 000 ms
    assert(!g.take(0xA1, 1000 + kHour + 1));       // the push re-armed the hour
    assert(g.take(0xA1, 1000 + 2 * kHour));
    // The millisecond counter wraps after 49.7 days; the hour is measured across it.
    tuya_mcu::TimePushGate w;
    const std::uint32_t late = 0xFFFFFFFFu - 1000;
    assert(w.take(0xB1, late));
    assert(!w.take(0xB1, late + kHour - 1));       // wrapped past 0, 3 599 999 ms on
    assert(w.take(0xB1, late + kHour));
}

static void gate_full_evicts_oldest() {
    tuya_mcu::TimePushGate g;
    for (std::uint64_t i = 1; i <= 16; ++i) assert(g.take(i, static_cast<std::uint32_t>(i)));   // 16 slots full
    assert(g.take(17, 100));              // the 17th evicts device 1 (pushed at 1 ms, the oldest)
    assert(!g.take(2, 101));              // device 2 is still held
    assert(g.take(1, 102));               // device 1 lost its slot: an early push, harmless
    assert(!g.take(17, 103));             // the newcomer stays held
}

static void forced_push_waits_for_clock() {
    tuya_mcu::TimePushGate g;
    // Boot without NTP: no push and the gate is left alone ...
    assert(!tuya_mcu::forced_push_due(g, 0xA1, 1, 1000, 5000));
    assert(!tuya_mcu::forced_push_due(g, 0xA1, 2, 0, 5001));
    // ... so the first frame after the clock syncs pushes at once, not an hour later.
    assert(tuya_mcu::forced_push_due(g, 0xA1, 1, kSummer, 5002));
    assert(!tuya_mcu::forced_push_due(g, 0xA1, 1, kSummer + 1, 5003));   // then hourly
    assert(tuya_mcu::forced_push_due(g, 0xA1, 1, kSummer + 3600, 5002 + kHour));
}

static void forced_push_off_without_time_start() {
    tuya_mcu::TimePushGate g;
    // z2m pushes only for a timeStart other than "off"; the gate is left alone here too.
    assert(!tuya_mcu::forced_push_due(g, 0xA1, 0, kSummer, 5000));
    assert(tuya_mcu::forced_push_due(g, 0xA1, 1, kSummer, 5001));
}

static void sync_frame_matches_reply_body() {
    tz(kKyiv);
    const std::uint8_t epochs[] = {1, 2};
    for (std::uint8_t ts : epochs) {
        std::uint8_t want[10];
        std::size_t want_n = 0;
        assert(tuya_mcu::reply(kSyncTimeReq, sizeof kSyncTimeReq, ts, kSummer, want, want_n) == 0x24);
        std::uint8_t got[10] = {};
        assert(tuya_mcu::sync_frame(ts, kSummer, got) == want_n);
        assert(want_n == 10 && std::memcmp(got, want, want_n) == 0);
    }
    // The same checks as the answer: no timeStart, or a clock that is not set, builds nothing.
    std::uint8_t out[10];
    assert(tuya_mcu::sync_frame(0, kSummer, out) == 0);
    assert(tuya_mcu::sync_frame(1, 1000, out) == 0);
}

int main() {
    test_gateway_status_is_connected();
    test_sync_time_utc_and_local();
    test_sync_time_not_answered();
    test_other_frames_ignored();
    gate_first_frame_due();
    gate_within_hour_not_due();
    gate_after_hour_due();
    gate_full_evicts_oldest();
    forced_push_waits_for_clock();
    forced_push_off_without_time_start();
    sync_frame_matches_reply_body();
    return 0;
}
