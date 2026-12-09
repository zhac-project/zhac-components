// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// The values embedded-zhc keeps for a device across a restart (src/attr_store.hpp): a meter's multiplier /
// divisor pairs per device, endpoint, cluster and attribute; written to flash only when one changes; read back
// from the device's blob after a restart; dropped with the device.
#include <cassert>
#include <cstdint>
#include <cstdio>

#include "attr_store.hpp"

using namespace zhac_attr;

static void test_get_put() {
    Table<4, 8> t;
    std::uint32_t v = 0;
    assert(!t.get(0, 1, 0x0B04, 0x0605, &v));
    assert(t.put(0, 1, 0x0B04, 0x0605, 10) == 1);           // new: write the blob
    assert(t.get(0, 1, 0x0B04, 0x0605, &v) && v == 10);
    assert(t.put(0, 1, 0x0B04, 0x0605, 10) == 0);           // same value: no flash write
    assert(t.put(0, 1, 0x0B04, 0x0605, 100) == 1);          // changed
    assert(t.get(0, 1, 0x0B04, 0x0605, &v) && v == 100);
    // Endpoint, cluster, attribute and device each tell records apart (slot 0 is a device too).
    assert(!t.get(0, 2, 0x0B04, 0x0605, &v) && !t.get(0, 1, 0x0702, 0x0605, &v) &&
           !t.get(0, 1, 0x0B04, 0x0604, &v) && !t.get(1, 1, 0x0B04, 0x0605, &v));
}

static void test_restart_reads_the_blob_back() {
    Table<8, 16> t;
    t.put(3, 1, 0x0B04, 0x0605, 10);
    t.put(3, 1, 0x0B04, 0x0604, 1);
    t.put(3, 2, 0x0702, 0x0302, 1000000);    // a uint24 divisor
    t.put(4, 1, 0x0702, 0x0302, 100);        // another device: not in device 3's blob
    std::uint8_t blob[64];
    const std::size_t n = t.encode(3, blob, sizeof blob);
    assert(n == 3 * kRecBytes);

    Table<8, 16> after;                        // the hub after a restart: an empty table, the blob from flash
    assert(after.decode(3, blob, n));
    std::uint32_t v = 0;
    assert(after.get(3, 1, 0x0B04, 0x0605, &v) && v == 10);
    assert(after.get(3, 1, 0x0B04, 0x0604, &v) && v == 1);
    assert(after.get(3, 2, 0x0702, 0x0302, &v) && v == 1000000);
    assert(!after.get(4, 1, 0x0702, 0x0302, &v));
    assert(after.decode(5, blob, n - 1));    // a cut last record is ignored, the others taken
    assert(after.get(5, 1, 0x0B04, 0x0605, &v) && !after.get(5, 2, 0x0702, 0x0302, &v));
}

static void test_encode_whole_records_only() {
    Table<1, 8> t;
    t.put(0, 1, 0x0B04, 0x0605, 10);
    t.put(0, 1, 0x0B04, 0x0604, 1);
    std::uint8_t blob[kRecBytes + 4];
    assert(t.encode(0, blob, sizeof blob) == kRecBytes);
}

// W6-B3 (W6-T3b M-8): each device has its own PerDev records. A device past them keeps no more (its blob could not
// hold them either); the others are never starved; a removed device frees its records.
static void test_forget_and_full() {
    Table<3, 2> t;
    assert(t.put(0, 1, 0x0B04, 0x0605, 10) == 1 && t.put(0, 1, 0x0B04, 0x0604, 1) == 1);
    assert(t.put(0, 2, 0x0B04, 0x0605, 10) == -1);           // device 0 full: not kept
    assert(t.put(0, 1, 0x0B04, 0x0605, 20) == 1);            // a value it holds still changes
    assert(t.put(1, 1, 0x0B04, 0x0605, 10) == 1 && t.put(2, 1, 0x0B04, 0x0605, 10) == 1);   // the others: room
    assert(t.put(3, 1, 0x0B04, 0x0605, 10) == -1);           // no such slot
    t.forget(0);                                              // a removed device frees its records
    std::uint32_t v = 0;
    assert(!t.get(0, 1, 0x0B04, 0x0605, &v) && t.get(1, 1, 0x0B04, 0x0605, &v));
    assert(t.put(0, 2, 0x0B04, 0x0605, 10) == 1);
    std::uint8_t blob[kRecBytes * 2];
    t.forget(0);
    assert(t.encode(0, blob, sizeof blob) == 0);              // its blob: empty (the platform drops it)
}

// W6-B3: the hub's table (kSlots devices x kPerDevice records, in PSRAM) never fills for the review's worst case:
// every device a 4-endpoint meter that keeps 2 x 5 pairs per endpoint (S4PL-00416EU, ~40 records); and a device's
// whole blob (kPerDevice records) reads back after a restart.
static Kept<200, kPerDevice> g_hub;
static void test_hub_capacity() {
    for (std::uint16_t d = 0; d < 200; ++d) {
        g_hub.loaded(d, true, nullptr, 0);
        for (std::uint8_t ep = 1; ep <= 4; ++ep)
            for (std::uint16_t a = 0; a < 10; ++a)
                assert(g_hub.put(d, ep, a < 5 ? 0x0B04 : 0x0702, static_cast<std::uint16_t>(0x0600 + a), a) == 1);
    }
    assert(!g_hub.take_full());
    std::uint32_t v = 0;
    assert(g_hub.get(199, 4, 0x0702, 0x0609, &v) && v == 9);
    static std::uint8_t blob[kPerDevice * kRecBytes];
    for (std::uint16_t a = 0; a < kPerDevice; ++a) {
        blob[a * kRecBytes] = 7;
        blob[a * kRecBytes + 1] = 0x04; blob[a * kRecBytes + 2] = 0x0B;
        blob[a * kRecBytes + 3] = static_cast<std::uint8_t>(a); blob[a * kRecBytes + 4] = 0x02;
        for (int b = 5; b < 9; ++b) blob[a * kRecBytes + b] = 0;
    }
    static Kept<200, kPerDevice> after;
    after.loaded(5, true, blob, sizeof blob);
    assert(!after.take_full() && after.get(5, 7, 0x0B04, 0x0200 + kPerDevice - 1, &v));
    std::printf("attr_store: hub table %zu bytes (%zu per record)\n", sizeof(g_hub), sizeof(Table<1, 1>));
}

// Kept (D2 fix round 1, I2): put() only marks the device; one blob per changed device at the tick; a removed
// device's blob is written empty (dropped) there too; a value already held wins over an older blob.
static void test_kept_writes_once_per_device() {
    Kept<4, 16> k;
    std::uint8_t blob[64];
    std::uint16_t idx = 0;
    std::size_t len = 0;
    k.loaded(1, true, nullptr, 0);
    for (std::uint16_t a = 0x0600; a <= 0x0605; ++a) k.put(1, 1, 0x0B04, a, a);
    assert(k.take_dirty(&idx, blob, sizeof blob, &len) && idx == 1 && len == 6 * kRecBytes);
    assert(!k.take_dirty(&idx, blob, sizeof blob, &len));          // one write for six values
    k.put(1, 1, 0x0B04, 0x0605, 0x0605);                          // unchanged
    assert(!k.take_dirty(&idx, blob, sizeof blob, &len));

    k.put(2, 1, 0x0702, 0x0302, 1000);                            // never read back: not written yet
    assert(!k.take_dirty(&idx, blob, sizeof blob, &len));
    const std::uint8_t older[kRecBytes] = {1, 0x02, 0x07, 0x02, 0x03, 100, 0, 0, 0};   // flash: divisor 100
    k.loaded(2, true, older, sizeof older);
    std::uint32_t v = 0;
    assert(k.get(2, 1, 0x0702, 0x0302, &v) && v == 1000);         // the newer value stays
    assert(k.take_dirty(&idx, blob, sizeof blob, &len) && idx == 2);

    k.loaded(3, false, nullptr, 0);                                // flash not readable
    assert(k.needs_load(3));

    k.forget(1);
    assert(k.take_dirty(&idx, blob, sizeof blob, &len) && idx == 1 && len == 0);   // dropped at the tick
    assert(!k.get(1, 1, 0x0B04, 0x0605, &v));
}

// D2 fix round 2. N1: a refused write leaves the device due. N2: a device whose first lookup found nothing kept is
// read again once, after the delay, unless its values arrived meanwhile.
static void test_kept_retry_and_reread() {
    Kept<4, 16> k;
    std::uint8_t blob[64];
    std::uint16_t idx = 0;
    std::size_t len = 0;
    k.loaded(1, true, nullptr, 0);
    k.put(1, 1, 0x0B04, 0x0605, 10);
    assert(k.take_dirty(&idx, blob, sizeof blob, &len) && idx == 1);
    k.mark_dirty(1);                                            // the write was refused
    assert(k.take_dirty(&idx, blob, sizeof blob, &len) && idx == 1 && len == kRecBytes);
    assert(!k.take_dirty(&idx, blob, sizeof blob, &len));

    k.note_missing(2, 1000, 60000);
    assert(!k.take_reread(1000 + 59999, &idx));                 // not yet
    assert(k.take_reread(1000 + 60000, &idx) && idx == 2);      // due, nothing kept: read again
    assert(!k.take_reread(1000 + 999999, &idx));                // once
    k.note_missing(3, 0, 60000);
    k.loaded(3, true, nullptr, 0);
    k.put(3, 1, 0x0702, 0x0302, 1000);                          // configure stored the pair meanwhile
    assert(!k.take_reread(60000, &idx));
    k.note_missing(0, 0xFFFFF000u, 60000);                      // the clock wraps
    assert(!k.take_reread(0xFFFFF000u + 100, &idx) && k.take_reread(0xFFFFF000u + 60000, &idx) && idx == 0);
}

// W6-B2 H6: the device's Basic applicationVersion is kept here too (genBasic 0x0001, endpoint 0), persisted with
// the blob; it is not a meter pair, so a meter that has only it is still read again for its pairs.
static void test_app_version_is_not_a_pair() {
    Kept<4, 16> k;
    std::uint16_t idx = 9;
    k.loaded(1, true, nullptr, 0);
    assert(k.put(1, 0, 0x0000, 0x0001, 145) == 1);
    std::uint32_t v = 0;
    assert(k.get(1, 0, 0x0000, 0x0001, &v) && v == 145);
    k.note_missing(1, 0, 60000);
    assert(k.take_reread(60000, &idx) && idx == 1);
    std::uint8_t blob[64];
    std::size_t len = 0;
    assert(k.take_dirty(&idx, blob, sizeof blob, &len) && idx == 1 && len == kRecBytes);   // persisted
}

int main() {
    test_app_version_is_not_a_pair();
    test_get_put();
    test_kept_retry_and_reread();
    test_kept_writes_once_per_device();
    test_restart_reads_the_blob_back();
    test_encode_whole_records_only();
    test_forget_and_full();
    test_hub_capacity();
    std::puts("attr_store: all passed");
    return 0;
}
