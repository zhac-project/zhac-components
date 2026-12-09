// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// RPC writes on one worker, each frame answered before the next (round 2026-12-07 W6-B fix rounds 2 and 3).
//
// A converter that writes with its own APS profile (Shelly Gen4 RPC: txCtl, then up to three JSON chunks on 0xFC01,
// profile 0xC001) sends one message in several frames. z2m awaits each write's Write Attributes Response and keeps
// one RPC per device in flight (shelly.ts shellyRpcLock); a lost or reordered chunk corrupts the JSON the device
// assembles. Waiting for those answers takes up to 5 s per frame, so it never happens on the caller's task (the web
// server, MQTT, the event bus pump, rule_cron, Lua under its watchdog; fix round 3, C-1 / I-1): tz_send encodes the
// key's frames and the caller queues them as one Job (Worker::push, returns at once; false when the queue is full);
// the adapter's RPC task takes the jobs in order and runs one at a time (run): arm the gate, send a frame, wait for
// the answer to the TSN it went with; the decode path reports every Write Attributes Response (Gate::answered).
// ponytail: one RPC hub-wide (these writes are rare settings); per device if several Shelly RPCs at once ever matter.
// Pure C++ (std::mutex / condition_variable, pthread-backed on ESP-IDF), host-tested (test_rpc_gate.cpp).
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace zhac_rpc {

// Per frame. A mains Shelly answers in ms; the wait no longer blocks a caller, so it also covers the stack's own APS
// retries of a lost frame (herdsman waits ~10 s; W6-B fix round 4, m-f).
constexpr std::uint32_t kAnswerMs   = 5000;
// After an RPC that failed, before the next: a chunk the stack still retries lands before the next RPC's txCtl, not
// inside it (m-f).
constexpr std::uint32_t kSettleMs   = 2000;
constexpr std::size_t   kFrames     = 4;      // frames of one key at most (zhc::kTzMaxFrames)
constexpr std::size_t   kFrameBytes = 82;     // one unfragmented APS frame (zhac_tz::kFrameMax)
constexpr std::size_t   kKeyMax     = 48;     // ATTR_KEY_MAX
constexpr std::size_t   kTextMax    = 32;     // a text value kept for the mirror (a Shelly RPC takes words of <= 11)
constexpr std::size_t   kQueue      = 4;      // jobs waiting at most (one more runs)

// One key's frames, in the order they go, to one endpoint and cluster with one profile.
struct Frames {
    std::uint16_t cluster;
    std::uint16_t profile;
    std::uint8_t  ep;
    std::uint8_t  n;
    std::uint8_t  len[kFrames];
    std::uint8_t  bytes[kFrames][kFrameBytes];
};   // trivial: zeroed with Frames{} or memset

// One queued RPC: the frames, where they go, and the key and value the caller set (mirrored after success).
struct Job {
    std::uint64_t ieee;
    std::uint16_t nwk;
    Frames        frames;
    char          key[kKeyMax];
    std::uint8_t  kind;    // zhac_val_kind_t
    bool          b;
    std::uint64_t u;
    std::int64_t  i;
    double        f;
    char          text[kTextMax];
};

class Gate {
public:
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

// The jobs waiting for the RPC task, oldest first. N slots in place (no Job on the caller's stack).
template <std::size_t N = kQueue>
class Worker {
public:
    // The caller: `fill(Job&)` writes a free slot (zeroed), under the lock -- never waits for the radio. False when
    // N jobs wait already (nothing queued).
    template <class Fill> bool push(Fill&& fill) {
        {
            std::lock_guard<std::mutex> l(m_);
            if (count_ == N) return false;
            Job& j = jobs_[(head_ + count_) % N];
            std::memset(&j, 0, sizeof j);
            fill(j);
            ++count_;
        }
        cv_.notify_one();
        return true;
    }

    // The RPC task: the oldest job into `out`, waiting for one.
    void pop(Job& out) {
        std::unique_lock<std::mutex> l(m_);
        cv_.wait(l, [&] { return count_ != 0; });
        out = jobs_[head_];
        head_ = (head_ + 1) % N;
        --count_;
    }

private:
    std::mutex              m_;
    std::condition_variable cv_;
    std::size_t             head_ = 0, count_ = 0;
    Job                     jobs_[N];
};

// One RPC, on the RPC task: each frame armed, sent (`send(job, k)` -> the TSN it went with, 0 = not sent) and
// answered with success before the next. Returns the frames that went and were answered: job.frames.n = done.
template <class Send>
std::uint8_t run(const Job& job, Send&& send, std::uint32_t ms = kAnswerMs, Gate& g = gate()) {
    for (std::uint8_t k = 0; k < job.frames.n; ++k) {
        g.arm(job.ieee, job.frames.cluster);
        const std::uint8_t tsn = send(job, k);
        if (!tsn) { g.disarm(); return k; }
        if (!g.wait(tsn, ms)) return k;
    }
    return job.frames.n;
}

}  // namespace zhac_rpc
