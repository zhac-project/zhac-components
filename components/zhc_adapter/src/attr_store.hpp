// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The attribute values embedded-zhc keeps for each device across a restart (zhc::g_cluster_attr_store, its
// attr_store.hpp): today a meter's multiplier / divisor pairs, which z2m keeps in its database and scales every
// reading by. One table for every device, records keyed by device slot, endpoint, cluster and attribute, and the
// blob a device's records are kept in flash as. Pure C++, no ESP-IDF, so it has a host test (test/host); the
// adapter adds the lock, the read-once per boot and the flash.
#pragma once

#include <cstddef>
#include <cstdint>

namespace zhac_attr {

// A record in a device's blob: endpoint u8, cluster u16, attribute u16, value u32, little-endian.
constexpr std::size_t kRecBytes = 9;

template <std::size_t N>
class Table {
public:
    bool get(std::uint16_t idx, std::uint8_t ep, std::uint16_t cluster, std::uint16_t attr,
             std::uint32_t* out) const {
        for (const Rec& r : recs_)
            if (r.slot == idx + 1u && r.ep == ep && r.cluster == cluster && r.attr == attr) {
                *out = r.value;
                return true;
            }
        return false;
    }

    // 1 = kept anew or changed (the device's blob needs writing), 0 = the same value already kept,
    // -1 = the table is full (not kept).
    int put(std::uint16_t idx, std::uint8_t ep, std::uint16_t cluster, std::uint16_t attr, std::uint32_t value) {
        Rec* free_rec = nullptr;
        for (Rec& r : recs_) {
            if (r.slot == idx + 1u && r.ep == ep && r.cluster == cluster && r.attr == attr) {
                if (r.value == value) return 0;
                r.value = value;
                return 1;
            }
            if (!r.slot && !free_rec) free_rec = &r;
        }
        if (!free_rec) return -1;
        *free_rec = Rec{static_cast<std::uint16_t>(idx + 1u), ep, cluster, attr, value};
        return 1;
    }

    void forget(std::uint16_t idx) {
        for (Rec& r : recs_)
            if (r.slot == idx + 1u) r = Rec{};
    }

    // The device's records as its blob, whole records only; the length written.
    std::size_t encode(std::uint16_t idx, std::uint8_t* out, std::size_t cap) const {
        std::size_t n = 0;
        for (const Rec& r : recs_) {
            if (r.slot != idx + 1u || n + kRecBytes > cap) continue;
            out[n++] = r.ep;
            out[n++] = static_cast<std::uint8_t>(r.cluster);
            out[n++] = static_cast<std::uint8_t>(r.cluster >> 8);
            out[n++] = static_cast<std::uint8_t>(r.attr);
            out[n++] = static_cast<std::uint8_t>(r.attr >> 8);
            for (int b = 0; b < 4; ++b) out[n++] = static_cast<std::uint8_t>(r.value >> (8 * b));
        }
        return n;
    }

    // Takes a device's blob back into the table (a trailing partial record is ignored). False when the table
    // filled up before the blob's last record.
    bool decode(std::uint16_t idx, const std::uint8_t* in, std::size_t len) {
        for (std::size_t o = 0; o + kRecBytes <= len; o += kRecBytes) {
            const std::uint32_t v = static_cast<std::uint32_t>(in[o + 5]) | static_cast<std::uint32_t>(in[o + 6]) << 8 |
                                    static_cast<std::uint32_t>(in[o + 7]) << 16 |
                                    static_cast<std::uint32_t>(in[o + 8]) << 24;
            const auto cluster = static_cast<std::uint16_t>(in[o + 1] | in[o + 2] << 8);
            const auto attr = static_cast<std::uint16_t>(in[o + 3] | in[o + 4] << 8);
            if (put(idx, in[o], cluster, attr, v) < 0) return false;
        }
        return true;
    }

private:
    struct Rec {
        std::uint16_t slot;   // device slot + 1; 0 = free
        std::uint8_t  ep;
        std::uint16_t cluster;
        std::uint16_t attr;
        std::uint32_t value;
    };
    Rec recs_[N] = {};
};

}  // namespace zhac_attr
