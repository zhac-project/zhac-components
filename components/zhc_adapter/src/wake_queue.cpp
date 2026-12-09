// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "wake_queue.hpp"

#include <cstring>

namespace zhac_wake {

bool holdable(std::uint16_t cluster, const std::uint8_t* zcl, std::size_t len) {
    if (!zcl || len < 3) return false;
    const bool cluster_specific = (zcl[0] & 0x03) == 0x01;
    const std::size_t hdr = (zcl[0] & 0x04) ? 5 : 3;   // manufacturer code adds two bytes
    if (len < hdr) return false;
    const std::uint8_t cmd = zcl[hdr - 1];
    if (cluster == 0xEF00 && cluster_specific) return cmd == 0x00 || cmd == 0x03 || cmd == 0x04;
    if ((zcl[0] & 0x03) == 0x00) return cmd == 0x02 || cmd == 0x03;   // global Write Attributes, Undivided (WT-A03E)
    return false;   // cluster-specific, or a reserved frame type (wake03 review M1)
}

bool Queue::hold(std::uint64_t ieee, const char* key, bool query, std::uint8_t ep,
                 std::uint16_t cluster, const std::uint8_t* bytes, std::size_t len,
                 std::uint32_t now_ms, std::uint8_t sent_tsn, std::uint16_t profile) {
    if (!key || len > kFrameMax) return false;
    if (!query && (!bytes || len == 0)) return false;

    Frame* slot = nullptr;
    for (auto& e : slots_) {
        if (e.used && e.ieee == ieee && std::strncmp(e.key, key, kKeyMax) == 0) { slot = &e; break; }
    }
    if (!slot) {
        for (auto& e : slots_) {
            if (!e.used) { slot = &e; break; }
        }
    }
    if (!slot) {                                        // full: the oldest goes
        slot = &slots_[0];
        for (auto& e : slots_) {
            if (now_ms - e.born_ms > now_ms - slot->born_ms) slot = &e;
        }
    }
    *slot = Frame{};
    slot->used    = true;
    slot->query   = query;
    slot->ieee    = ieee;
    std::strncpy(slot->key, key, kKeyMax);
    slot->key[kKeyMax] = '\0';
    slot->ep      = ep;
    slot->cluster = cluster;
    slot->len     = static_cast<std::uint8_t>(len);
    if (len) std::memcpy(slot->bytes, bytes, len);
    slot->born_ms = now_ms;
    slot->last_ms = now_ms;                             // the first copy went out just now
    slot->sent_tsn[0] = sent_tsn;
    slot->profile = profile;
    return true;
}

void Queue::note_resend(const Frame& taken, std::uint8_t tsn) {
    if (tsn == 0) return;                               // the send failed: nothing is on the air
    for (auto& e : slots_) {
        // `tries` tells the entry take_due copied from one a newer hold replaced under the same key (tries 0).
        if (!e.used || e.query || e.ieee != taken.ieee || e.tries != taken.tries ||
            std::strncmp(e.key, taken.key, kKeyMax) != 0) continue;
        e.sent_tsn[1] = e.sent_tsn[0];
        e.sent_tsn[0] = tsn;
        return;
    }
}

bool Queue::on_write_rsp(std::uint64_t ieee, std::uint16_t cluster, std::uint8_t tsn) {
    if (tsn == 0) return false;                         // 0 is the placeholder and "nothing sent", never a reply's TSN
    for (auto& e : slots_) {
        if (!e.used || e.query || e.ieee != ieee || e.cluster != cluster) continue;
        if (e.sent_tsn[0] != tsn && e.sent_tsn[1] != tsn) continue;
        // The held frame must be a global (frame type 0) Write Attributes (0x02) or Write Attributes Undivided
        // (0x03): the Write Attributes Response answers both (ZCL 2.5.6.4). Same header idiom as holdable():
        // a manufacturer code adds two bytes, so the command id sits at byte 4 instead of byte 2. Its TSN byte is
        // the library's placeholder; the numbers sent are in sent_tsn.
        if (e.len < 3 || (e.bytes[0] & 0x03) != 0x00) continue;
        const std::size_t hdr = (e.bytes[0] & 0x04) ? 5 : 3;
        if (e.len < hdr || (e.bytes[hdr - 1] != 0x02 && e.bytes[hdr - 1] != 0x03)) continue;
        e = Frame{};
        return true;
    }
    return false;
}

bool Queue::take_due(std::uint32_t now_ms, Frame& out) {
    for (auto& e : slots_) {
        if (!e.used || !e.due) continue;
        e.due     = false;
        e.tries  += 1;
        e.last_ms = now_ms;
        out = e;
        return true;
    }
    return false;
}

std::size_t Queue::pending(std::uint64_t ieee) const {
    std::size_t n = 0;
    for (const auto& e : slots_) {
        if (e.used && e.ieee == ieee) ++n;
    }
    return n;
}

}  // namespace zhac_wake
