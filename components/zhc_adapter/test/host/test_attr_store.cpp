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
    Table<8> t;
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
    Table<16> t;
    t.put(3, 1, 0x0B04, 0x0605, 10);
    t.put(3, 1, 0x0B04, 0x0604, 1);
    t.put(3, 2, 0x0702, 0x0302, 1000000);    // a uint24 divisor
    t.put(4, 1, 0x0702, 0x0302, 100);        // another device: not in device 3's blob
    std::uint8_t blob[64];
    const std::size_t n = t.encode(3, blob, sizeof blob);
    assert(n == 3 * kRecBytes);

    Table<16> after;                         // the hub after a restart: an empty table, the blob from flash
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
    Table<8> t;
    t.put(0, 1, 0x0B04, 0x0605, 10);
    t.put(0, 1, 0x0B04, 0x0604, 1);
    std::uint8_t blob[kRecBytes + 4];
    assert(t.encode(0, blob, sizeof blob) == kRecBytes);
}

static void test_forget_and_full() {
    Table<2> t;
    assert(t.put(0, 1, 0x0B04, 0x0605, 10) == 1 && t.put(1, 1, 0x0B04, 0x0605, 10) == 1);
    assert(t.put(2, 1, 0x0B04, 0x0605, 10) == -1);           // full: not kept
    t.forget(0);                                              // a removed device frees its records
    std::uint32_t v = 0;
    assert(!t.get(0, 1, 0x0B04, 0x0605, &v) && t.get(1, 1, 0x0B04, 0x0605, &v));
    assert(t.put(2, 1, 0x0B04, 0x0605, 10) == 1);
    std::uint8_t blob[kRecBytes * 2];
    assert(t.encode(0, blob, sizeof blob) == 0);              // its blob: empty (the platform drops it)
}

int main() {
    test_get_put();
    test_restart_reads_the_blob_back();
    test_encode_whole_records_only();
    test_forget_and_full();
    std::puts("attr_store: all passed");
    return 0;
}
