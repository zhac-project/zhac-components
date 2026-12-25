// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// Send-when-awake policy (src/wake_queue.hpp): what is held, when it is resent,
// and when it is dropped.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "wake_queue.hpp"

using namespace zhac_wake;

static const std::uint64_t kTrv = 0xEC1BBDFFFE2DAD79ull;
static const std::uint64_t kOther = 0x00158D000231E632ull;
// Tuya setData for DP 109 (Saswell schedule write), 27 bytes.
static const std::uint8_t kTuyaSet[27] = {0x01, 0x00, 0x00, 0x00, 0x01, 109, 0x00, 0x00, 18, 0x02, 0x04,
                                           0x01, 0x68, 0x00, 0xC8, 0x01, 0xE0, 0x00, 0x96,
                                           0x03, 0xFC, 0x00, 0xD2, 0x05, 0x28, 0x00, 0x96};
static auto none = [](const char*) { return false; };

static void test_holdable() {
    assert(holdable(0xEF00, kTuyaSet, sizeof(kTuyaSet)));                   // Tuya setData
    const std::uint8_t query[3] = {0x01, 0x00, 0x03};
    assert(holdable(0xEF00, query, 3));                                      // Tuya dataQuery
    const std::uint8_t sync[13] = {0x09, 0x05, 0x24, 0x08, 0x00};
    assert(!holdable(0xEF00, sync, sizeof(sync)));                           // our time answer
    const std::uint8_t write_attr[8] = {0x00, 0x00, 0x02, 0x00, 0x40, 0x30, 0x01, 0x00};
    assert(holdable(0x0201, write_attr, sizeof(write_attr)));                // ZCL Write Attributes
    const std::uint8_t mfg_write[10] = {0x04, 0x5F, 0x11, 0x00, 0x02, 0x00, 0x40, 0x30, 0x01, 0x00};
    assert(holdable(0xFCC0, mfg_write, sizeof(mfg_write)));                  // manufacturer-specific write
    const std::uint8_t toggle[3] = {0x01, 0x00, 0x02};
    assert(!holdable(0x0006, toggle, 3));                                    // On/Off toggle: acts twice
    const std::uint8_t dflt[5] = {0x18, 0x00, 0x0B, 0x02, 0x00};
    assert(!holdable(0x0006, dflt, 5));                                      // default response
    assert(!holdable(0xEF00, nullptr, 0));
}

static void test_report_of_the_key_confirms() {
    Queue q;
    assert(q.hold(kTrv, "schedule_monday", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1000));
    assert(q.pending(kTrv) == 1);
    // The valve reports schedule_monday: applied (or changed on the valve) -- drop it.
    const auto n = q.on_wake(kTrv, 0x12EC, 60000, [](const char* k) { return std::strcmp(k, "schedule_monday") == 0; });
    assert(n == 0 && q.pending(kTrv) == 0);
}

// A report is proof only when it says something new: a sleeping valve's hourly report repeats the value it had before
// the write it has not heard.
static bool keep(Queue& q, std::uint32_t t, std::uint32_t reported) {   // still held after this report?
    q.on_wake(kTrv, 0x12EC, t, [reported](const char*) { return reported; });
    return q.pending(kTrv) != 0;
}
static void write(Queue& q, std::uint32_t t, double shown, double wanted) {
    assert(q.hold(kTrv, "setpoint", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), t, 0, 0, 0, 0, 0, 0,
                  number_mark(shown), number_mark(wanted)));
}
static void test_report_of_the_old_value_keeps_the_write() {
    Queue q;
    Frame f{};
    write(q, 1000, 17, 21);
    assert(keep(q, 60000, number_mark(17)) && q.take_due(60000, f) && f.tries == 1);   // sent again
    assert(!keep(q, 61000, number_mark(21)));                       // applied
    write(q, 1000, 17, 21);
    assert(!keep(q, 60000, number_mark(19)));                       // turned by hand: newer than the write
    write(q, 1000, 21, 21);
    assert(!keep(q, 60000, number_mark(21)));                       // written again as it was: nothing to wait for
    // Two writes before the valve woke: it may still report what it had, or the first one.
    write(q, 1000, 17, 21);
    write(q, 2000, 21, 22);
    assert(keep(q, 60000, number_mark(17)) && keep(q, 61000, number_mark(21)) && !keep(q, 62000, number_mark(22)));
    // Quick presses: the valve may have heard any of them.
    write(q, 1000, 17, 17.5);
    write(q, 2000, 17.5, 18);
    write(q, 3000, 18, 18.5);
    write(q, 4000, 18.5, 19);
    assert(keep(q, 60000, number_mark(17.5)) && keep(q, 61000, number_mark(18)) && keep(q, 62000, number_mark(18.5)) &&
           keep(q, 63000, number_mark(17)) && !keep(q, 64000, number_mark(19)));
    write(q, 1000, 17, 21);
    write(q, 2000, 21, 17);                                         // and back
    assert(keep(q, 60000, number_mark(21)) && !keep(q, 61000, number_mark(17)));
    // Without a shown value any report ends the write, also when it replaces one that had some.
    write(q, 1000, 21, 17);
    assert(q.hold(kTrv, "setpoint", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 2000, 0, 0, 0, 0, 0, 0, 0, number_mark(19)));
    assert(!keep(q, 60000, number_mark(21)));
    // A write of two frames, the second held once the page showed the new value already (it went after a pause).
    assert(q.hold(kTrv, "setpoint", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1000, 0, 0, 0, 0, 0, 7,
                  number_mark(17), number_mark(21)));
    assert(q.hold(kTrv, "setpoint", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1500, 0, 0, 0, 1, 500, 7));
    assert(keep(q, 60000, number_mark(17)) && q.pending(kTrv) == 2 && !keep(q, 61000, number_mark(21)));
}

static void test_marks() {
    assert(number_mark(21) == number_mark(21.0f) && number_mark(21) == text_mark("21") && number_mark(21.3f) == text_mark("21.3"));
    assert(number_mark(17) != number_mark(21) && number_mark(-1) != number_mark(1));
    assert(text_mark("ON") == number_mark(1) && text_mark("true") == text_mark("on") && text_mark("OFF") == number_mark(0));
    assert(text_mark("heat") == text_mark("heat") && text_mark("heat") != text_mark("auto") && text_mark("21:00") != text_mark("21"));
    assert(number_mark(0) && text_mark("") && text_mark("") != text_mark("0"));   // 0 stands for "no value"
}

// z2m keys reach 47 characters (z2m parity C2): two that share their first 28
// are two settings, and the report of one confirms only that one.
static void test_long_keys_are_whole() {
    Queue q;
    const char* k1 = "allow_the_use_of_an_external_temperature_sensor";   // 47
    const char* k2 = "allow_the_use_of_an_external_sensor_mode";          // same first 28
    assert(q.hold(kTrv, k1, false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1000));
    assert(q.hold(kTrv, k2, false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1000));
    assert(q.pending(kTrv) == 2);
    const auto n = q.on_wake(kTrv, 0x12EC, 60000, [k1](const char* k) { return std::strcmp(k, k1) == 0; });
    assert(n == 1 && q.pending(kTrv) == 1);
    Frame f{};
    assert(q.take_due(60000, f) && std::strcmp(f.key, k2) == 0);
}

static void test_resend_on_wake_then_give_up() {
    Queue q;
    Frame f{};
    assert(q.hold(kTrv, "schedule_monday", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1000));
    // Talking again inside the gap: the first copy may still sit in the parent's queue.
    assert(q.on_wake(kTrv, 0x12EC, 5000, none) == 0);
    // Next wake-up: due once, with the address it spoke from.
    assert(q.on_wake(kTrv, 0x12EC, 20 * 60 * 1000, none) == 1);
    assert(q.take_due(20 * 60 * 1000, f));
    assert(f.ieee == kTrv && f.nwk == 0x12EC && f.ep == 1 && f.cluster == 0xEF00 && f.tries == 1);
    assert(f.len == sizeof(kTuyaSet) && std::memcmp(f.bytes, kTuyaSet, sizeof(kTuyaSet)) == 0);
    assert(!q.take_due(20 * 60 * 1000, f));                        // one copy per wake-up
    assert(q.on_wake(kTrv, 0x12EC, 20 * 60 * 1000 + 500, none) == 0);   // same burst
    // Two more wake-ups, two more copies, then it gives up.
    assert(q.on_wake(kTrv, 0x12EC, 40 * 60 * 1000, none) == 1 && q.take_due(40 * 60 * 1000, f) && f.tries == 2);
    assert(q.on_wake(kTrv, 0x12EC, 55 * 60 * 1000, none) == 1 && q.take_due(55 * 60 * 1000, f) && f.tries == 3);
    assert(q.on_wake(kTrv, 0x12EC, 58 * 60 * 1000, none) == 0 && q.pending(kTrv) == 0);
}

static void test_expires_after_an_hour() {
    Queue q;
    assert(q.hold(kTrv, "current_heating_setpoint", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1000));
    assert(q.on_wake(kTrv, 0x12EC, 1000 + 61u * 60u * 1000u, none) == 0);
    assert(q.pending(kTrv) == 0);
}

static void test_query_is_resent_once() {
    Queue q;
    Frame f{};
    assert(q.hold(kTrv, "#query", true, 1, 0xEF00, nullptr, 0, 1000));
    // Any report is no proof the dump arrived: a query is not confirmed by keys.
    assert(q.on_wake(kTrv, 0x12EC, 60000, [](const char*) { return true; }) == 1);
    assert(q.take_due(60000, f) && f.query && f.tries == 1);
    assert(q.on_wake(kTrv, 0x12EC, 30 * 60 * 1000, none) == 0 && q.pending(kTrv) == 0);
}

static void test_latest_write_wins_and_devices_are_separate() {
    Queue q;
    std::uint8_t newer[27];
    std::memcpy(newer, kTuyaSet, sizeof(newer));
    newer[14] = 0xD2;
    assert(q.hold(kTrv, "schedule_monday", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1000));
    assert(q.hold(kTrv, "schedule_monday", false, 1, 0xEF00, newer, sizeof(newer), 2000));
    assert(q.hold(kTrv, "schedule_tuesday", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 2000));
    assert(q.pending(kTrv) == 2);
    assert(q.on_wake(kOther, 0x1111, 60000, none) == 0);           // another device woke
    assert(q.on_wake(kTrv, 0x12EC, 60000, none) == 2);
    Frame f{};
    int monday = 0;
    while (q.take_due(60000, f)) {
        if (std::strcmp(f.key, "schedule_monday") == 0) { ++monday; assert(f.bytes[14] == 0xD2); }
    }
    assert(monday == 1);
}

// The device was deleted: paired again within the hour, it must not get the old writes.
static void test_removed_device_takes_its_writes_along() {
    Queue q;
    assert(q.hold(kTrv, "setpoint", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1000));
    assert(q.hold(kTrv, "schedule_monday", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1000));
    assert(q.hold(kOther, "setpoint", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1000));
    assert(q.on_wake(kTrv, 0x12EC, 60000, none) == 2);             // also those already marked for a resend
    assert(q.drop(kTrv) == 2 && q.pending(kTrv) == 0 && q.pending(kOther) == 1);
    Frame f{};
    assert(!q.take_due(60000, f) && q.on_wake(kTrv, 0x12EC, 120000, none) == 0);
}

static void test_full_queue_drops_the_oldest() {
    Queue q;
    char key[16];
    for (unsigned i = 0; i < kSlots + 1; ++i) {
        std::snprintf(key, sizeof(key), "k%u", i);
        assert(q.hold(kTrv, key, false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1000 + i));
    }
    assert(q.pending(kTrv) == kSlots);
    bool k0 = false;
    assert(q.on_wake(kTrv, 0x12EC, 60000, [&k0](const char* k) { if (std::strcmp(k, "k0") == 0) k0 = true; return false; }) == kSlots);
    assert(!k0);                                                    // k0 was the oldest
}

// One rule sets the night temperature on 24 valves, three of them a week's schedule: all kept. Past the last place
// the oldest goes, and the caller is told whose it was.
static void test_a_house_of_valves_fits() {
    Queue q;
    Frame gone{};
    char key[16];
    for (unsigned v = 0; v < 24; ++v)
        assert(q.hold(kTrv + v, "setpoint", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1000 + v, 0, 0, 0, 0, 0, 0, 0, 0, &gone));
    for (unsigned d = 0; d < 21; ++d) {
        std::snprintf(key, sizeof(key), "day%u", d % 7);
        assert(q.hold(kTrv + d / 7, key, false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 2000 + d, 0, 0, 0, 0, 0, 0, 0, 0, &gone));
    }
    assert(!gone.used && q.pending(kTrv) == 8 && q.pending(kTrv + 23) == 1);
    for (unsigned i = 45; i < kSlots; ++i) {
        std::snprintf(key, sizeof(key), "k%u", i);
        assert(q.hold(kOther, key, false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 3000, 0, 0, 0, 0, 0, 0, 0, 0, &gone));
    }
    assert(!gone.used);
    assert(q.hold(kOther, "late", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 4000, 0, 0, 0, 0, 0, 0, 0, 0, &gone));
    assert(gone.used && gone.ieee == kTrv && std::strcmp(gone.key, "setpoint") == 0 && q.pending(kTrv) == 7);
    // The place of one that waited for more than an hour is free: nothing is lost with it.
    gone = Frame{};
    assert(q.hold(kOther, "later", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1001 + kMaxAgeMs + 1, 0, 0, 0, 0, 0, 0, 0, 0, &gone));
    assert(!gone.used);
}

static void test_refuses_what_does_not_fit() {
    Queue q;
    std::uint8_t big[kFrameMax + 1] = {0x01, 0x00, 0x00};
    assert(!q.hold(kTrv, "big", false, 1, 0xEF00, big, sizeof(big), 1000));
    assert(!q.hold(kTrv, nullptr, false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1000));
    assert(!q.hold(kTrv, "empty", false, 1, 0xEF00, nullptr, 0, 1000));
    assert(q.pending(kTrv) == 0);
}

// A global Write Attributes (0x02) on thermostat 0x0201, built the way the library does: TSN byte 0. The radio hook
// numbers the copy it puts on the air; the adapter holds the unpatched bytes and tells the queue the number sent.
static const std::uint8_t kWrite[7] = {0x00, 0x00, 0x02, 0x00, 0x40, 0x30, 0x01};
// The same kind of write, manufacturer-specific (code 0x115F, Aqara) on 0xFCC0: the command id moves to byte 4.
static const std::uint8_t kMfgWrite[8] = {0x04, 0x5F, 0x11, 0x00, 0x02, 0x00, 0x40, 0x20};

static void test_write_rsp_drops_matching_entry() {
    Queue q;
    assert(q.hold(kTrv, "mode", false, 1, 0x0201, kWrite, sizeof(kWrite), 1000, 0x31));
    assert(q.pending(kTrv) == 1);
    assert(q.on_write_rsp(kTrv, 0x0201, 0x31));
    assert(q.pending(kTrv) == 0);
    assert(!q.on_write_rsp(kTrv, 0x0201, 0x31));                     // gone: nothing left to drop
}

static void test_write_rsp_other_tsn_keeps_entry() {
    Queue q;
    assert(q.hold(kTrv, "mode", false, 1, 0x0201, kWrite, sizeof(kWrite), 1000, 0x31));
    assert(!q.on_write_rsp(kTrv, 0x0201, 0x32));                     // a response to another write
    assert(!q.on_write_rsp(kOther, 0x0201, 0x31));                   // another device
    assert(q.pending(kTrv) == 1);
}

static void test_write_rsp_other_cluster_keeps_entry() {
    Queue q;
    assert(q.hold(kTrv, "mode", false, 1, 0x0201, kWrite, sizeof(kWrite), 1000, 0x31));
    assert(!q.on_write_rsp(kTrv, 0x0006, 0x31));
    assert(q.pending(kTrv) == 1);
}

static void test_write_rsp_ignores_non_write_entry() {
    Queue q;
    // A held Tuya setData that went out as TSN 0x31: the response asks for 0x31, and only the frame type keeps it.
    assert(q.hold(kTrv, "schedule_monday", false, 1, 0xEF00, kTuyaSet, sizeof(kTuyaSet), 1000, 0x31));
    assert(!q.on_write_rsp(kTrv, 0xEF00, 0x31));
    // A held query is never answered by a write response.
    assert(q.hold(kTrv, "#query", true, 1, 0xEF00, nullptr, 0, 1000, 0x31));
    assert(!q.on_write_rsp(kTrv, 0xEF00, 0x31));
    // A global frame that is not a write (Read Attributes, 0x00), and frames too short for their header.
    const std::uint8_t read_attr[5] = {0x00, 0x00, 0x00, 0x00, 0x00};
    const std::uint8_t cut[2]       = {0x00, 0x00};
    const std::uint8_t cut_mfg[4]   = {0x04, 0x5F, 0x11, 0x00};
    assert(q.hold(kTrv, "read", false, 1, 0x0201, read_attr, sizeof(read_attr), 1000, 0x31));
    assert(q.hold(kTrv, "cut", false, 1, 0x0201, cut, sizeof(cut), 1000, 0x31));
    assert(q.hold(kTrv, "cut_mfg", false, 1, 0x0201, cut_mfg, sizeof(cut_mfg), 1000, 0x31));
    assert(!q.on_write_rsp(kTrv, 0x0201, 0x31));
    assert(q.pending(kTrv) == 5);
}

static void test_write_rsp_manuf_specific_tsn() {
    Queue q;
    // The command id of a manufacturer-specific frame is byte 4; byte 2 (0x02 here) is the manufacturer code.
    const std::uint8_t not_write[8] = {0x04, 0x5F, 0x02, 0x00, 0x01, 0x00, 0x40, 0x20};
    assert(q.hold(kTrv, "other", false, 1, 0xFCC0, not_write, sizeof(not_write), 1000, 0x7A));
    assert(!q.on_write_rsp(kTrv, 0xFCC0, 0x7A));
    assert(q.hold(kTrv, "self_test", false, 1, 0xFCC0, kMfgWrite, sizeof(kMfgWrite), 1000, 0x7A));
    assert(!q.on_write_rsp(kTrv, 0xFCC0, 0x5F));                     // the manufacturer code is not a TSN
    assert(!q.on_write_rsp(kTrv, 0xFCC0, 0x11));
    assert(q.pending(kTrv) == 2);
    assert(q.on_write_rsp(kTrv, 0xFCC0, 0x7A));
    assert(q.pending(kTrv) == 1);
}

static void test_answered_write_not_resent_on_wake() {
    Queue q;
    Frame f{};
    assert(q.hold(kTrv, "mode", false, 1, 0x0201, kWrite, sizeof(kWrite), 1000, 0x31));
    assert(q.on_write_rsp(kTrv, 0x0201, 0x31));
    // The device wakes after the gap: the answered write is not due again.
    assert(q.on_wake(kTrv, 0x12EC, 1000 + kMinGapMs + 1, none) == 0);
    assert(!q.take_due(1000 + kMinGapMs + 1, f));
    assert(q.pending(kTrv) == 0);
}

static void test_write_rsp_matches_sent_tsn() {
    Queue q;
    // The bytes the adapter holds carry TSN 0; the response echoes the number the hook put on the air.
    assert(q.hold(kTrv, "mode", false, 1, 0x0201, kWrite, sizeof(kWrite), 1000, 0x31));
    assert(!q.on_write_rsp(kTrv, 0x0201, kWrite[1]));                // 0: the placeholder byte matches nothing
    assert(q.pending(kTrv) == 1);
    assert(q.on_write_rsp(kTrv, 0x0201, 0x31));
    assert(q.pending(kTrv) == 0);
}

static void test_write_rsp_matches_resend_tsn() {
    Queue q;
    Frame f{};
    assert(q.hold(kTrv, "mode", false, 1, 0x0201, kWrite, sizeof(kWrite), 1000, 0x31));
    const std::uint32_t t1 = 1000 + kMinGapMs + 1;
    assert(q.on_wake(kTrv, 0x12EC, t1, none) == 1 && q.take_due(t1, f));
    q.note_resend(f, 0x32);                                          // the resend went out as 0x32
    assert(!q.on_write_rsp(kTrv, 0x0201, 0x33));
    assert(q.on_write_rsp(kTrv, 0x0201, 0x32));                      // answered
    assert(q.pending(kTrv) == 0);

    // The first copy may be the one the device answers, late: both numbers are kept.
    assert(q.hold(kTrv, "mode", false, 1, 0x0201, kWrite, sizeof(kWrite), 2000, 0x31));
    const std::uint32_t t2 = 2000 + kMinGapMs + 1;
    assert(q.on_wake(kTrv, 0x12EC, t2, none) == 1 && q.take_due(t2, f));
    q.note_resend(f, 0x32);
    assert(q.on_write_rsp(kTrv, 0x0201, 0x31));
    assert(q.pending(kTrv) == 0);

    // Only the last two are kept: after a second resend the first number is forgotten.
    assert(q.hold(kTrv, "mode", false, 1, 0x0201, kWrite, sizeof(kWrite), 3000, 0x31));
    const std::uint32_t t3 = 3000 + kMinGapMs + 1, t4 = t3 + kMinGapMs + 1;
    assert(q.on_wake(kTrv, 0x12EC, t3, none) == 1 && q.take_due(t3, f));
    q.note_resend(f, 0x32);
    assert(q.on_wake(kTrv, 0x12EC, t4, none) == 1 && q.take_due(t4, f));
    q.note_resend(f, 0x33);
    assert(!q.on_write_rsp(kTrv, 0x0201, 0x31));
    assert(q.on_write_rsp(kTrv, 0x0201, 0x32));
    assert(q.pending(kTrv) == 0);
}

static void test_write_rsp_resend_tsn_of_replaced_entry_is_ignored() {
    Queue q;
    Frame f{};
    assert(q.hold(kTrv, "mode", false, 1, 0x0201, kWrite, sizeof(kWrite), 1000, 0x31));
    const std::uint32_t t1 = 1000 + kMinGapMs + 1;
    assert(q.on_wake(kTrv, 0x12EC, t1, none) == 1 && q.take_due(t1, f));
    // While the resend is on the air the user writes the key again: that is another write.
    assert(q.hold(kTrv, "mode", false, 1, 0x0201, kWrite, sizeof(kWrite), t1 + 1, 0x40));
    q.note_resend(f, 0x32);                                          // belongs to the replaced write
    assert(!q.on_write_rsp(kTrv, 0x0201, 0x32));
    assert(!q.on_write_rsp(kTrv, 0x0201, 0x31));
    assert(q.pending(kTrv) == 1);
    assert(q.on_write_rsp(kTrv, 0x0201, 0x40));
}

static void test_write_rsp_tsn_zero_never_matches() {
    Queue q;
    Frame f{};
    // Nothing went out at hold time (the hook returned 0): no number is recorded, and 0 is not one.
    assert(q.hold(kTrv, "mode", false, 1, 0x0201, kWrite, sizeof(kWrite), 1000, 0));
    assert(!q.on_write_rsp(kTrv, 0x0201, 0));
    // A resend that failed notes nothing either.
    const std::uint32_t t1 = 1000 + kMinGapMs + 1;
    assert(q.on_wake(kTrv, 0x12EC, t1, none) == 1 && q.take_due(t1, f));
    q.note_resend(f, 0);
    assert(!q.on_write_rsp(kTrv, 0x0201, 0));
    assert(q.pending(kTrv) == 1);
    // A held write that did go out is not matched by 0 either.
    assert(q.hold(kTrv, "other", false, 1, 0x0201, kWrite, sizeof(kWrite), 2000, 0x31));
    assert(!q.on_write_rsp(kTrv, 0x0201, 0));
    assert(q.pending(kTrv) == 2);
}

// Write Attributes Undivided (global 0x03; the library sends Aqara WT-A03E temperature_setpoint_hold_duration this
// way, as z2m): held like a 0x02 write and answered by the same Write Attributes Response (0x04, ZCL 2.5.6.4).
// z2m sends writeUndiv with disable-default-response set, so zigbee-herdsman waits for no answer at all; a device
// that answers anyway sends 0x04 with the request's TSN, and that is what the queue matches.
static const std::uint8_t kUndiv[9] = {0x04, 0x5F, 0x11, 0x00, 0x03, 0x2E, 0x04, 0x21, 0x3C};

static void test_write_undivided() {
    assert(holdable(0xFCC0, kUndiv, sizeof(kUndiv)));
    const std::uint8_t plain[7] = {0x00, 0x00, 0x03, 0x00, 0x40, 0x30, 0x01};
    assert(holdable(0x0201, plain, sizeof(plain)));
    const std::uint8_t level_stop[3] = {0x01, 0x00, 0x03};
    assert(!holdable(0x0008, level_stop, sizeof(level_stop)));          // cluster command 0x03 (Stop): never held
    Queue q;
    Frame f{};
    assert(q.hold(kTrv, "temperature_setpoint_hold_duration", false, 1, 0xFCC0, kUndiv, sizeof(kUndiv), 1000, 0x41));
    const std::uint32_t t = 1000 + kMinGapMs + 1;
    assert(q.on_wake(kTrv, 0x12EC, t, none) == 1 && q.take_due(t, f));   // sent again when the valve wakes
    assert(f.len == sizeof(kUndiv) && std::memcmp(f.bytes, kUndiv, sizeof(kUndiv)) == 0 && f.cluster == 0xFCC0);
    q.note_resend(f, 0x42);
    assert(!q.on_write_rsp(kTrv, 0xFCC0, 0x43));
    assert(q.on_write_rsp(kTrv, 0xFCC0, 0x42));                      // its Write Attributes Response clears it
    assert(q.pending(kTrv) == 0);
}

// wake03 review M4: the valve's real frame -- plain header, thermostat 0x0201, attribute 0x0024 uint16 60 -- is
// held, resent when the valve wakes, and cleared by its Write Attributes Response.
static void test_write_undivided_wt_a03e_frame() {
    const std::uint8_t wt[8] = {0x10, 0x00, 0x03, 0x24, 0x00, 0x21, 0x3C, 0x00};
    assert(holdable(0x0201, wt, sizeof(wt)));
    Queue q;
    Frame f{};
    assert(q.hold(kTrv, "temperature_setpoint_hold_duration", false, 1, 0x0201, wt, sizeof(wt), 1000, 0x51));
    const std::uint32_t t = 1000 + kMinGapMs + 1;
    assert(q.on_wake(kTrv, 0x12EC, t, none) == 1 && q.take_due(t, f));
    assert(f.len == sizeof(wt) && std::memcmp(f.bytes, wt, sizeof(wt)) == 0 && f.cluster == 0x0201 && f.ep == 1);
    q.note_resend(f, 0x52);
    assert(!q.on_write_rsp(kTrv, 0x0201, 0x53));
    assert(q.on_write_rsp(kTrv, 0x0201, 0x52));
    assert(q.pending(kTrv) == 0);
}

// wake03 review M2: a 0x03 in a manufacturer code byte is not the command (the command sits at byte 4).
static void test_undivided_byte_in_manufacturer_code() {
    const std::uint8_t read_mfg[7] = {0x04, 0x03, 0x11, 0x00, 0x00, 0x2E, 0x04};   // code 0x1103, Read Attributes
    assert(!holdable(0xFCC0, read_mfg, sizeof(read_mfg)));
    const std::uint8_t read_mfg2[7] = {0x04, 0x5F, 0x03, 0x00, 0x00, 0x2E, 0x04};  // code 0x035F
    assert(!holdable(0xFCC0, read_mfg2, sizeof(read_mfg2)));
    Queue q;
    assert(q.hold(kTrv, "read", false, 1, 0xFCC0, read_mfg, sizeof(read_mfg), 1000, 0x61));
    assert(!q.on_write_rsp(kTrv, 0xFCC0, 0x61));
    // Fix round 1 (review m-1): 0x03 at byte 2, where a header that ignored the manufacturer bit would read the
    // command, is not taken for a Write Attributes Undivided either.
    assert(q.hold(kTrv, "read2", false, 1, 0xFCC0, read_mfg2, sizeof(read_mfg2), 1000, 0x62));
    assert(!q.on_write_rsp(kTrv, 0xFCC0, 0x62));
    assert(q.pending(kTrv) == 2);
}

// wake03 review M1: only frame type 0 is a global command; the reserved frame types 2 and 3 are not, whatever the
// command byte (as on_write_rsp already judges them).
static void test_reserved_frame_types_not_held() {
    for (std::uint8_t ft = 2; ft <= 3; ++ft) {
        const std::uint8_t w2[7] = {ft, 0x00, 0x02, 0x00, 0x40, 0x30, 0x01};
        const std::uint8_t w3[7] = {ft, 0x00, 0x03, 0x00, 0x40, 0x30, 0x01};
        assert(!holdable(0x0201, w2, sizeof(w2)) && !holdable(0x0201, w3, sizeof(w3)));
    }
}

// Round 2026-12-07 W6-B1: a Slacky thermostat's 10-transition heat + cool schedule is one 66-byte Tuya setData
// (z2m sends it whole, unfragmented). It is held and resent whole; the queue takes any frame up to the largest ZCL
// frame one unfragmented APS frame carries (82 bytes).
static void test_holds_a_66_byte_schedule() {
    std::uint8_t sched[66] = {0x01, 0x00, 0x00, 0x00, 0x01, 0x65, 0x00, 0x00, 57};
    for (std::size_t i = 9; i < sizeof(sched); ++i) sched[i] = static_cast<std::uint8_t>(i);
    assert(holdable(0xEF00, sched, sizeof(sched)));
    Queue q;
    Frame f{};
    assert(q.hold(kTrv, "schedule", false, 1, 0xEF00, sched, sizeof(sched), 1000, 0x21));
    const std::uint32_t t = 1000 + kMinGapMs + 1;
    assert(q.on_wake(kTrv, 0x12EC, t, none) == 1 && q.take_due(t, f));
    assert(f.len == sizeof(sched) && std::memcmp(f.bytes, sched, sizeof(sched)) == 0);
    std::uint8_t aps_max[82] = {0x00, 0x00, 0x02};
    assert(kFrameMax == sizeof(aps_max) && q.hold(kTrv, "max", false, 1, 0x0201, aps_max, sizeof(aps_max), 1000));
    std::printf("wake_queue: Frame %zu bytes, queue %zu bytes\n", sizeof(Frame), sizeof(Queue));
}

// W6-B2 H3: a held frame keeps the APS profile it went with (Shelly Gen4 RPC 0xC001), for its resend; 0 = default.
static void test_profile_kept() {
    Queue q;
    Frame f{};
    const std::uint8_t w[7] = {0x14, 0x90, 0x14, 0x00, 0x02, 0x01, 0x00};
    assert(q.hold(kTrv, "switch_type_sw1", false, 239, 0xFC01, w, sizeof(w), 1000, 0x11, 0xC001));
    assert(q.hold(kTrv, "mode", false, 1, 0x0201, kWrite, sizeof(kWrite), 1000, 0x12));
    const std::uint32_t t = 1000 + kMinGapMs + 1;
    assert(q.on_wake(kTrv, 0x12EC, t, none) == 2);
    std::uint16_t seen[2] = {};
    for (int k = 0; k < 2; ++k) {
        assert(q.take_due(t, f));
        seen[k] = f.profile;
    }
    assert((seen[0] == 0xC001 && seen[1] == 0) || (seen[0] == 0 && seen[1] == 0xC001));
    assert(sizeof(Frame) == 200);   // 64 slots in PSRAM: 12.5 KB
}

// W6-H4: every frame of a write is held, the frames go again in the order they went, each with its pause; a newer
// write of the key replaces all of an older one's frames; the source endpoint is kept.
static void test_write_of_several_frames() {
    Queue q;
    const std::uint8_t dp1[7] = {0x01, 0x00, 0x00, 0x00, 0x01, 1, 0x01};
    const std::uint8_t dp4[7] = {0x01, 0x00, 0x00, 0x00, 0x02, 4, 0x04};
    assert(q.hold(kTrv, "system_mode", false, 1, 0xEF00, dp1, sizeof(dp1), 1000, 0x11, 0, 0, 0, 0, 7));
    assert(q.hold(kTrv, "system_mode", false, 1, 0xEF00, dp4, sizeof(dp4), 1000, 0x12, 0, 11, 1, 500, 7));
    assert(q.pending(kTrv) == 2);
    const std::uint32_t t = 1000 + kMinGapMs + 1;
    assert(q.on_wake(kTrv, 0x12EC, t, none) == 2);
    Frame f{};
    assert(q.take_due(t, f) && f.part == 0 && f.gap_ms == 0 && f.bytes[5] == 1);
    assert(q.take_due(t, f) && f.part == 1 && f.gap_ms == 500 && f.bytes[5] == 4 && f.src_ep == 11);
    assert(!q.take_due(t, f));
    // A newer write of the key with one frame: the older write's two frames go.
    assert(q.hold(kTrv, "system_mode", false, 1, 0xEF00, dp1, sizeof(dp1), 2000, 0x13, 0, 0, 0, 0, 8));
    assert(q.pending(kTrv) == 1);
    // A report of the key confirms every frame of its write.
    assert(q.hold(kTrv, "system_mode", false, 1, 0xEF00, dp4, sizeof(dp4), 2000, 0x14, 0, 0, 1, 500, 8));
    assert(q.on_wake(kTrv, 0x12EC, 2000 + kMinGapMs + 1, [](const char* k) { return std::strcmp(k, "system_mode") == 0; }) == 0);
    assert(q.pending(kTrv) == 0);
    // The answer to a resent frame is matched by its part: frame 1's TSN.
    assert(q.hold(kTrv, "mode", false, 1, 0x0201, kWrite, sizeof(kWrite), 3000, 0x21, 0, 0, 0, 0, 9));
    assert(q.hold(kTrv, "mode", false, 1, 0x0201, kWrite, sizeof(kWrite), 3000, 0x22, 0, 0, 1, 0, 9));
    assert(q.on_wake(kTrv, 0x12EC, 3000 + kMinGapMs + 1, none) == 2);
    assert(q.take_due(3000 + kMinGapMs + 1, f) && f.part == 0);
    q.note_resend(f, 0x31);
    assert(q.take_due(3000 + kMinGapMs + 1, f) && f.part == 1);
    q.note_resend(f, 0x32);
    assert(q.on_write_rsp(kTrv, 0x0201, 0x32) && q.pending(kTrv) == 1);   // part 1 answered
    assert(q.on_write_rsp(kTrv, 0x0201, 0x31) && q.pending(kTrv) == 0);   // part 0 answered
}

// W6-H4: z2m's per-device queue (wiserVactQueue): one entry per queue key, a newer one in the older one's place,
// sent in order when the device reports; other devices' entries stay.
static Held held(std::uint64_t ieee, const char* qkey, const char* key, std::uint64_t u) {
    Held h{};
    h.ieee = ieee;
    std::strcpy(h.qkey, qkey);
    std::strcpy(h.key, key);
    h.kind = 1;
    h.u = u;
    h.ep = 11;
    return h;
}
static void test_held_queue() {
    HeldQueue q;
    assert(q.put(held(kTrv, "keypad_lockout", "keypad_lockout", 1)));
    assert(q.put(held(kTrv, "setpoint", "occupied_heating_setpoint", 22)));
    assert(q.put(held(kTrv, "open_window_detection", "open_window_detection", 1)));
    assert(q.put(held(kTrv, "setpoint", "zone_mode", 3)));   // replaces the setpoint entry in its place
    assert(q.put(held(kOther, "setpoint", "occupied_heating_setpoint", 18)));
    assert(q.pending(kTrv) == 3 && q.pending(kOther) == 1);
    Held h{};
    assert(!q.take_due(h));                    // nothing until the device reports
    assert(q.flush(kTrv, 0x4242) == 3);
    assert(q.take_due(h) && std::strcmp(h.key, "keypad_lockout") == 0 && h.nwk == 0x4242 && h.ep == 11);
    assert(q.take_due(h) && std::strcmp(h.key, "zone_mode") == 0 && h.u == 3);
    assert(q.take_due(h) && std::strcmp(h.key, "open_window_detection") == 0);
    assert(!q.take_due(h) && q.pending(kTrv) == 0 && q.pending(kOther) == 1);
    // Too long: refused, nothing kept. Text kept whole.
    Held t = held(kTrv, "calibrate_valve", "calibrate_valve", 0);
    std::strcpy(t.text, "calibrate");
    assert(q.put(t));
    Held big = held(kTrv, "x", "x", 0);
    std::memset(big.qkey, 'q', kQueueKeyMax + 1);
    big.qkey[kQueueKeyMax + 1] = '\0';
    assert(!q.put(big));
    // Full: the oldest goes.
    HeldQueue f;
    char k[8];
    for (unsigned i = 0; i < kHeldSlots; ++i) {
        std::snprintf(k, sizeof k, "k%u", i);
        bool out = true;
        assert(f.put(held(kTrv, k, k, i), &out) && !out);
    }
    bool out = false;
    assert(f.put(held(kTrv, "late", "late", 99), &out) && out);
    assert(f.flush(kTrv, 1) == kHeldSlots);
    assert(f.take_due(h) && std::strcmp(h.key, "k1") == 0);   // k0 went
    // W6-H4 fix 1 (M2): the evicted setting is handed back, so the hub can say whose it was.
    HeldQueue e;
    for (unsigned i = 0; i < kHeldSlots; ++i) {
        std::snprintf(k, sizeof k, "k%u", i);
        assert(e.put(held(i == 0 ? kOther : kTrv, k, k, i)));
    }
    Held gone{};
    out = false;
    assert(e.put(held(kTrv, "late", "late", 99), &out, &gone) && out);
    assert(gone.ieee == kOther && std::strcmp(gone.qkey, "k0") == 0 && std::strcmp(gone.key, "k0") == 0);
    // A removed device's settings go with it; the others stay, in their order.
    HeldQueue r;
    assert(r.put(held(kTrv, "setpoint", "occupied_heating_setpoint", 22)));
    assert(r.put(held(kOther, "setpoint", "occupied_heating_setpoint", 18)));
    assert(r.put(held(kTrv, "keypad_lockout", "keypad_lockout", 1)));
    assert(r.drop(kTrv) == 2 && r.pending(kTrv) == 0 && r.pending(kOther) == 1);
    assert(r.drop(kTrv) == 0);
    assert(r.flush(kOther, 7) == 1 && r.take_due(h) && h.ieee == kOther && h.u == 18);
}

// W6-H4: a frame after its pause (Immax 07703L 500 ms): due at its time, in the order kept; the wait is the nearest.
static void test_later_queue() {
    LaterQueue q;
    Later l{};
    l.len = 7;
    l.due_ms = 1500;
    std::strcpy(l.key, "system_mode");
    assert(q.push(l));
    l.due_ms = 1500;
    l.part = 2;
    assert(q.push(l));
    assert(q.wait_ms(1000, 10000) == 500 && q.wait_ms(2000, 10000) == 0);
    Later o{};
    assert(!q.take_due(1499, o));
    assert(q.take_due(1500, o) && o.part == 0);
    assert(q.take_due(1500, o) && o.part == 2);
    assert(!q.take_due(5000, o) && q.wait_ms(5000, 10000) == 10000);
    l.len = 0;
    assert(!q.push(l));                       // no frame
    l.len = 7;
    for (std::size_t i = 0; i < kLaterSlots; ++i) assert(q.push(l));
    assert(!q.push(l));                       // full: the caller sends it at once
    l.due_ms = 0xFFFFFF00u;                   // the clock wraps
    LaterQueue w;
    assert(w.push(l) && w.wait_ms(0xFFFFFE00u, 10000) == 256 && w.take_due(0x10u, o));
}

int main() {
    test_holdable();
    test_report_of_the_key_confirms();
    test_report_of_the_old_value_keeps_the_write();
    test_marks();
    test_a_house_of_valves_fits();
    test_long_keys_are_whole();
    test_resend_on_wake_then_give_up();
    test_expires_after_an_hour();
    test_query_is_resent_once();
    test_latest_write_wins_and_devices_are_separate();
    test_removed_device_takes_its_writes_along();
    test_full_queue_drops_the_oldest();
    test_refuses_what_does_not_fit();
    test_write_rsp_drops_matching_entry();
    test_write_rsp_other_tsn_keeps_entry();
    test_write_rsp_other_cluster_keeps_entry();
    test_write_rsp_ignores_non_write_entry();
    test_write_rsp_manuf_specific_tsn();
    test_answered_write_not_resent_on_wake();
    test_write_rsp_matches_sent_tsn();
    test_write_rsp_matches_resend_tsn();
    test_write_rsp_resend_tsn_of_replaced_entry_is_ignored();
    test_write_rsp_tsn_zero_never_matches();
    test_write_undivided();
    test_write_undivided_wt_a03e_frame();
    test_undivided_byte_in_manufacturer_code();
    test_reserved_frame_types_not_held();
    test_holds_a_66_byte_schedule();
    test_profile_kept();
    test_write_of_several_frames();
    test_held_queue();
    test_later_queue();
    std::printf("wake_queue host tests: ok\n");
    return 0;
}
