// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The attribute values embedded-zhc keeps for each device across a restart (zhc::g_cluster_attr_store, its
// attr_store.hpp): today a meter's multiplier / divisor pairs, which z2m keeps in its database and scales every
// reading by, and the hub's own record of the device's Basic applicationVersion (genBasic 0x0001, endpoint 0). One
// table for every device, records keyed by device slot, endpoint, cluster and attribute, and the blob a device's
// records are kept in flash as. Pure C++, no ESP-IDF, so it has a host test (test/host); the
// adapter adds the lock, the read-once per boot and the flash.
#pragma once

#include <cstddef>
#include <cstdint>

namespace zhac_attr {

// A record in a device's blob: endpoint u8, cluster u16, attribute u16, value u32, little-endian.
constexpr std::size_t kRecBytes = 9;
// Records one device keeps: its blob's size in flash too. A 4-endpoint meter that keeps 2 x 5 pairs per endpoint
// (S4PL-00416EU) needs ~40.
constexpr std::size_t kPerDevice = 64;

// Each device slot has its own PerDev records (round 2026-12-07 W6-B3, W6-T3b review M-8): the table never fills for
// the other devices, and a lookup walks one device's records, not the whole table. A device past PerDev keeps no
// more (its blob could not hold them either).
template <std::size_t Slots, std::size_t PerDev>
class Table {
public:
    bool get(std::uint16_t idx, std::uint8_t ep, std::uint16_t cluster, std::uint16_t attr,
             std::uint32_t* out) const {
        if (idx >= Slots) return false;
        for (const Rec& r : recs_[idx])
            if (r.used && r.ep == ep && r.cluster == cluster && r.attr == attr) {
                *out = r.value;
                return true;
            }
        return false;
    }

    // 1 = kept anew or changed (the device's blob needs writing), 0 = the same value already kept,
    // -1 = the device's records are full, or no such slot (not kept).
    int put(std::uint16_t idx, std::uint8_t ep, std::uint16_t cluster, std::uint16_t attr, std::uint32_t value) {
        if (idx >= Slots) return -1;
        Rec* free_rec = nullptr;
        for (Rec& r : recs_[idx]) {
            if (r.used && r.ep == ep && r.cluster == cluster && r.attr == attr) {
                if (r.value == value) return 0;
                r.value = value;
                return 1;
            }
            if (!r.used && !free_rec) free_rec = &r;
        }
        if (!free_rec) return -1;
        *free_rec = Rec{value, cluster, attr, ep, true};
        return 1;
    }

    void forget(std::uint16_t idx) {
        if (idx >= Slots) return;
        for (Rec& r : recs_[idx]) r = Rec{};
    }

    // Whether the device has a meter pair kept: genBasic records (cluster 0: its applicationVersion, W6-B2 H6) are
    // not pairs, so a meter that has only those is still read again for its pairs (take_reread).
    bool has(std::uint16_t idx) const {
        if (idx >= Slots) return false;
        for (const Rec& r : recs_[idx])
            if (r.used && r.cluster != 0x0000) return true;
        return false;
    }

    // The device's records as its blob, whole records only; the length written.
    std::size_t encode(std::uint16_t idx, std::uint8_t* out, std::size_t cap) const {
        std::size_t n = 0;
        if (idx >= Slots) return 0;
        for (const Rec& r : recs_[idx]) {
            if (!r.used || n + kRecBytes > cap) continue;
            out[n++] = r.ep;
            out[n++] = static_cast<std::uint8_t>(r.cluster);
            out[n++] = static_cast<std::uint8_t>(r.cluster >> 8);
            out[n++] = static_cast<std::uint8_t>(r.attr);
            out[n++] = static_cast<std::uint8_t>(r.attr >> 8);
            for (int b = 0; b < 4; ++b) out[n++] = static_cast<std::uint8_t>(r.value >> (8 * b));
        }
        return n;
    }

    // Takes a device's blob back into the table (a trailing partial record is ignored); a value the table already
    // holds is newer and stays. False when the device's records filled up before the blob's last record.
    bool decode(std::uint16_t idx, const std::uint8_t* in, std::size_t len) {
        for (std::size_t o = 0; o + kRecBytes <= len; o += kRecBytes) {
            const std::uint32_t v = static_cast<std::uint32_t>(in[o + 5]) | static_cast<std::uint32_t>(in[o + 6]) << 8 |
                                    static_cast<std::uint32_t>(in[o + 7]) << 16 |
                                    static_cast<std::uint32_t>(in[o + 8]) << 24;
            const auto cluster = static_cast<std::uint16_t>(in[o + 1] | in[o + 2] << 8);
            const auto attr = static_cast<std::uint16_t>(in[o + 3] | in[o + 4] << 8);
            std::uint32_t held = 0;
            if (get(idx, in[o], cluster, attr, &held)) continue;
            if (put(idx, in[o], cluster, attr, v) < 0) return false;
        }
        return true;
    }

private:
    struct Rec {   // 12 bytes
        std::uint32_t value;
        std::uint16_t cluster;
        std::uint16_t attr;
        std::uint8_t  ep;
        bool          used;
    };
    Rec recs_[Slots][PerDev] = {};
};

// The table plus, per device slot, whether its blob was read back this boot and whether its values changed since
// they were last written. The decode path (the Zigbee stack task) only touches RAM: put() marks the device dirty;
// the wake task's tick writes each dirty device's blob once (take_dirty), so the radio task never waits on flash.
// The adapter holds its lock around every call and does the flash I/O itself.
template <std::size_t Slots, std::size_t PerDev>
class Kept {
public:
    bool needs_load(std::uint16_t idx) const { return idx < Slots && !loaded_[idx]; }
    // The platform's answer for the device's blob: its bytes (len 0 = none kept), or `ok` false when flash could
    // not be read -- then the next call tries again, and nothing is written for the device until it was read.
    void loaded(std::uint16_t idx, bool ok, const std::uint8_t* blob, std::size_t len) {
        if (idx >= Slots || !ok) return;
        loaded_[idx] = true;
        if (len && !table_.decode(idx, blob, len)) full_ = true;
    }
    bool get(std::uint16_t idx, std::uint8_t ep, std::uint16_t cluster, std::uint16_t attr,
             std::uint32_t* out) const {
        return idx < Slots && table_.get(idx, ep, cluster, attr, out);
    }
    // A meter pair kept for the device (Table::has).
    bool has(std::uint16_t idx) const { return idx < Slots && table_.has(idx); }
    // As Table::put; a change marks the device for the next write.
    int put(std::uint16_t idx, std::uint8_t ep, std::uint16_t cluster, std::uint16_t attr, std::uint32_t value) {
        if (idx >= Slots) return -1;
        const int r = table_.put(idx, ep, cluster, attr, value);
        if (r > 0) dirty_[idx] = true;
        if (r < 0) full_ = true;
        return r;
    }
    // A removed device: its values go, and its blob is written empty (dropped) at the next write.
    void forget(std::uint16_t idx) {
        if (idx >= Slots) return;
        table_.forget(idx);
        loaded_[idx] = true;
        dirty_[idx] = true;
    }
    // The next device to write: its blob into out[0..cap), *len its length (0 = drop it); the device is clean again.
    // A device whose blob was never read back is left for later (writing it now would lose what flash holds).
    bool take_dirty(std::uint16_t* idx, std::uint8_t* out, std::size_t cap, std::size_t* len) {
        for (std::size_t i = 0; i < Slots; ++i) {
            if (!dirty_[i] || !loaded_[i]) continue;
            dirty_[i] = false;
            *idx = static_cast<std::uint16_t>(i);
            *len = table_.encode(*idx, out, cap);
            return true;
        }
        return false;
    }
    // The write of take_dirty's blob failed: the device is due again (the next tick tries again).
    void mark_dirty(std::uint16_t idx) {
        if (idx < Slots) dirty_[idx] = true;
    }
    // The device's first lookup after boot found nothing kept: its values are read again from the device at
    // `now` + `delay_ms` unless they arrive before (its configure stores them: a join).
    void note_missing(std::uint16_t idx, std::uint32_t now, std::uint32_t delay_ms) {
        if (idx >= Slots) return;
        reread_[idx] = true;
        reread_at_[idx] = now + delay_ms;
    }
    // The next device due for that read, once per note_missing; one that has values by then is dropped.
    bool take_reread(std::uint32_t now, std::uint16_t* idx) {
        for (std::size_t i = 0; i < Slots; ++i) {
            if (!reread_[i] || static_cast<std::int32_t>(now - reread_at_[i]) < 0) continue;
            reread_[i] = false;
            if (table_.has(static_cast<std::uint16_t>(i))) continue;
            *idx = static_cast<std::uint16_t>(i);
            return true;
        }
        return false;
    }
    // True once, when a value could not be kept (a device's records full) since the last call: the caller logs it.
    bool take_full() {
        const bool f = full_;
        full_ = false;
        return f;
    }

private:
    Table<Slots, PerDev> table_;
    bool loaded_[Slots] = {};
    bool dirty_[Slots] = {};
    bool reread_[Slots] = {};
    std::uint32_t reread_at_[Slots] = {};
    bool full_ = false;
};

}  // namespace zhac_attr
