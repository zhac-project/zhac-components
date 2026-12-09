// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// One RPC at a time, each frame answered before the next (round 2026-12-07 W6-B fix round 2, I-A).
//
// A converter that writes with its own APS profile (Shelly Gen4 RPC: txCtl, then up to three JSON chunks on 0xFC01,
// profile 0xC001) sends one message in several frames. z2m awaits each write's Write Attributes Response and keeps
// one RPC per device in flight (shelly.ts shellyRpcLock); a lost or reordered chunk corrupts the JSON the device
// assembles. tz_send holds key_lock() for the whole key; send_encoded arms the gate before each frame, sends it and
// waits for the answer to the TSN it went with; the decode path reports every Write Attributes Response (answered).
// ponytail: one RPC hub-wide (these writes are rare, a stuck one costs 2 s per frame); per device if several Shelly
// RPCs at once ever matter. Pure C++ (std::mutex / condition_variable, pthread-backed on ESP-IDF), host-tested.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace zhac_rpc {

constexpr std::uint32_t kAnswerMs = 2000;   // herdsman's write waits far longer; a mains Shelly answers in ms

class Gate {
public:
    // Held by the sender for a whole RPC key: one at a time.
    std::mutex& key_lock() { return key_; }

    // Before a frame goes: answers from (ieee, cluster) count from now on (one may come before wait()).
    void arm(std::uint64_t ieee, std::uint16_t cluster) {
        std::lock_guard<std::mutex> l(m_);
        ieee_ = ieee;
        cluster_ = cluster;
        n_ = 0;
        armed_ = true;
    }

    // The decode path: a Write Attributes Response; `ok` when every write in it succeeded.
    void answered(std::uint64_t ieee, std::uint16_t cluster, std::uint8_t tsn, bool ok) {
        {
            std::lock_guard<std::mutex> l(m_);
            if (!armed_ || ieee != ieee_ || cluster != cluster_) return;
            seen_[n_ % kSeen] = Seen{tsn, ok};
            ++n_;
        }
        cv_.notify_all();
    }

    // After the frame went with `tsn`: true once the device answered it with success, false when it refused or
    // nothing came within `ms`. Disarms.
    bool wait(std::uint8_t tsn, std::uint32_t ms = kAnswerMs) {
        std::unique_lock<std::mutex> l(m_);
        bool ok = false;
        const auto found = [&] {
            for (std::size_t i = 0; i < n_ && i < kSeen; ++i)
                if (seen_[i].tsn == tsn) { ok = seen_[i].ok; return true; }
            return false;
        };
        const bool got = cv_.wait_for(l, std::chrono::milliseconds(ms), found);
        armed_ = false;
        return got && ok;
    }

    // The frame did not go (no TSN): stop collecting.
    void disarm() {
        std::lock_guard<std::mutex> l(m_);
        armed_ = false;
    }

private:
    static constexpr std::size_t kSeen = 4;
    struct Seen { std::uint8_t tsn; bool ok; };
    std::mutex              key_;
    std::mutex              m_;
    std::condition_variable cv_;
    std::uint64_t           ieee_ = 0;
    std::uint16_t           cluster_ = 0;
    bool                    armed_ = false;
    std::size_t             n_ = 0;
    Seen                    seen_[kSeen] = {};
};

// The hub's one gate.
inline Gate& gate() {
    static Gate g;
    return g;
}

}  // namespace zhac_rpc
