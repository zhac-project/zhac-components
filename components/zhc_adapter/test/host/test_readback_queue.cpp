// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// Attribute read-back queue policy (src/readback_queue.hpp): what merges, when an entry is due, and what is
// dropped when the table is full.
#include <cassert>
#include <cstdint>
#include <cstdio>

#include "readback_queue.hpp"

using namespace zhac_readback;

static const std::uint64_t kLight = 0x00124B0001AAAA01ull;
static const std::uint64_t kOther = 0x00124B0001BBBB02ull;

// A merge keeps one entry per (device, endpoint, cluster): two attributes of one cluster leave in one frame
// (R-8b), a later request for the same key moves the due time to the later of the two (R-8a).
static void test_merge_and_later_due() {
    Queue q;
    Entry e{};
    assert(q.add(kLight, 0x1234, 1, 0x0300, 0x0000, 1100) == Add::Queued);   // hue, due at 1100
    assert(q.add(kLight, 0x1234, 1, 0x0300, 0x0008, 1500) == Add::Merged);   // colorMode, later
    assert(q.add(kLight, 0x1234, 1, 0x0300, 0x0000, 1200) == Add::Merged);   // same attr again, earlier due
    assert(q.size() == 1);
    assert(!q.take_due(1499, e));                       // the later due time wins
    assert(q.take_due(1500, e));
    assert(e.ieee == kLight && e.ep == 1 && e.cluster == 0x0300 && e.due_ms == 1500);
    assert(e.count == 2 && e.attrs[0] == 0x0000 && e.attrs[1] == 0x0008);   // the repeat is not listed twice
    assert(q.size() == 0 && !q.take_due(9999, e));
}

// One frame per distinct cluster: the same cluster on another endpoint or another device is another entry.
static void test_one_entry_per_cluster() {
    Queue q;
    Entry e{};
    assert(q.add(kLight, 0x1234, 1, 0x0006, 0x0000, 500) == Add::Queued);
    assert(q.add(kLight, 0x1234, 1, 0x0008, 0x0000, 500) == Add::Queued);    // another cluster
    assert(q.add(kLight, 0x1234, 2, 0x0008, 0x0000, 500) == Add::Queued);    // another endpoint
    assert(q.add(kOther, 0x4321, 1, 0x0008, 0x0000, 500) == Add::Queued);    // another device
    assert(q.size() == 4);
    int n = 0;
    while (q.take_due(500, e)) ++n;
    assert(n == 4 && q.size() == 0);
}

// Due is a wrap-safe comparison, earliest first, and wait_ms says how long the wake task may sleep.
static void test_due_order_and_wait() {
    Queue q;
    Entry e{};
    assert(q.wait_ms(0, 5000) == 5000);                                       // empty: the caller's cap
    assert(q.add(kLight, 1, 1, 0x0008, 0x0000, 900) == Add::Queued);
    assert(q.add(kOther, 2, 1, 0x0008, 0x0000, 700) == Add::Queued);
    assert(q.wait_ms(600, 5000) == 100);                                      // 700 - 600
    assert(q.wait_ms(600, 50) == 50);                                         // capped
    assert(q.wait_ms(800, 5000) == 0);                                        // already due
    assert(!q.take_due(699, e));
    assert(q.take_due(1000, e) && e.ieee == kOther);                          // the earlier due first
    assert(q.take_due(1000, e) && e.ieee == kLight);
    // The 32-bit clock wraps after 49 days: due 0x00000010 is after now 0xFFFFFFF0.
    assert(q.add(kLight, 1, 1, 0x0008, 0x0000, 0x00000010u) == Add::Queued);
    assert(!q.take_due(0xFFFFFFF0u, e));
    assert(q.wait_ms(0xFFFFFFF0u, 5000) == 0x20);
    assert(q.take_due(0x00000010u, e));
}

// R-8a: full, a new key drops the OLDEST request (not the earliest due) and says so once per drop.
static void test_readback_queue_due_and_overflow() {
    Queue q;
    Entry e{};
    for (std::uint16_t i = 0; i < kSlots; ++i) {
        // device i, due later the older it is: the oldest request is also the latest due.
        assert(q.add(0x1000 + i, static_cast<std::uint16_t>(i), 1, 0x0008, 0x0000, 2000 - i) == Add::Queued);
    }
    assert(q.size() == kSlots);
    // A merge into a queued key never drops anything.
    assert(q.add(0x1000 + 3, 3, 1, 0x0008, 0x0001, 2000) == Add::Merged);
    assert(q.size() == kSlots);
    // The merge counts as a fresh request, so device 0 is the oldest now.
    assert(q.add(0x2000, 0x2000, 1, 0x0008, 0x0000, 2500) == Add::DroppedOldest);
    assert(q.size() == kSlots);
    int seen_new = 0, seen_old0 = 0;
    std::uint32_t last_due = 0;
    while (q.take_due(3000, e)) {
        if (e.ieee == 0x2000) ++seen_new;
        if (e.ieee == 0x1000) ++seen_old0;
        assert(e.due_ms >= last_due);                  // taken in due order
        last_due = e.due_ms;
    }
    assert(seen_new == 1 && seen_old0 == 0);           // the newcomer is in, device 0 is gone
    assert(q.size() == 0);
}

// A merge that would list more attributes than an entry holds drops the extra ones, never the entry.
static void test_attr_capacity() {
    Queue q;
    Entry e{};
    for (std::uint16_t a = 0; a < kMaxAttrs + 2; ++a) {
        const Add r = q.add(kLight, 1, 1, 0x0300, a, 100);
        assert(r == (a == 0 ? Add::Queued : Add::Merged));
    }
    assert(q.take_due(100, e) && e.count == kMaxAttrs && e.attrs[kMaxAttrs - 1] == kMaxAttrs - 1);
}

// W6-T2: a manufacturer-specific read (Hue's effect, 0xFC03 attr 0x0002 with code 0x100B, 1 s after the command)
// carries its code into the frame; it is another frame than a profile-wide read of the same cluster.
static void test_manufacturer_code() {
    Queue q;
    Entry e{};
    assert(q.add(kLight, 1, 11, 0xFC03, 0x0002, 1000, 0x100B) == Add::Queued);
    assert(q.add(kLight, 1, 11, 0xFC03, 0x0002, 1000) == Add::Queued);           // profile-wide: its own frame
    assert(q.add(kLight, 1, 11, 0xFC03, 0x0003, 1000, 0x100B) == Add::Merged);   // same code: same frame
    assert(q.size() == 2);
    int coded = 0, plain = 0;
    while (q.take_due(1000, e)) {
        if (e.manu == 0x100B) { ++coded; assert(e.count == 2); }
        if (e.manu == 0) { ++plain; assert(e.count == 1); }
    }
    assert(coded == 1 && plain == 1);
}

int main() {
    test_manufacturer_code();
    test_merge_and_later_due();
    test_one_entry_per_cluster();
    test_due_order_and_wait();
    test_readback_queue_due_and_overflow();
    test_attr_capacity();
    std::puts("readback_queue: ok");
    return 0;
}
