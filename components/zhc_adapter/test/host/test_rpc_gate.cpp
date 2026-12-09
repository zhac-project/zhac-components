// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// One frame of a non-default-profile RPC (Shelly Gen4) answered before the next (src/rpc_gate.hpp, W6-B fix round 2,
// I-A): the device's Write Attributes Response for the frame's TSN, success only; none within the time = failed.
// Fix round 3 (C-1 / I-1): the RPCs wait on one worker, never on the caller -- a bounded queue, jobs in order.
#include <cassert>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "rpc_gate.hpp"

int main() {
    using namespace std::chrono;
    zhac_rpc::Gate g;
    constexpr std::uint64_t kShelly = 0x8CBFEAFFFE001122ull;

    g.arm(kShelly, 0xFC01);
    g.answered(kShelly, 0xFC01, 0x21, true);              // the answer can come before the sender waits
    assert(g.wait(0x21, 50));

    g.arm(kShelly, 0xFC01);
    g.answered(kShelly, 0xFC01, 0x22, false);             // the device refused the write
    assert(!g.wait(0x22, 50));

    g.arm(kShelly, 0xFC01);
    g.answered(kShelly + 1, 0xFC01, 0x23, true);          // another device
    g.answered(kShelly, 0x0006, 0x23, true);              // another cluster
    g.answered(kShelly, 0xFC01, 0x24, true);              // another frame
    const auto t0 = steady_clock::now();
    assert(!g.wait(0x23, 50));                            // nobody answered this one: failed, after the time
    assert(steady_clock::now() - t0 >= milliseconds(45));

    g.answered(kShelly, 0xFC01, 0x25, true);              // not armed: ignored
    g.arm(kShelly, 0xFC01);
    assert(!g.wait(0x25, 10));

    g.arm(kShelly, 0xFC01);                               // the answer from the radio task, a moment later
    std::thread radio([&] {
        std::this_thread::sleep_for(milliseconds(20));
        g.answered(kShelly, 0xFC01, 0x26, true);
    });
    assert(g.wait(0x26, 1000));
    radio.join();

    // Fix round 4 (m-f): a frame waits 5 s for its answer by default, so an answer the stack delivers after its own
    // APS retries (here 2.5 s) still counts.
    g.arm(kShelly, 0xFC01);
    std::thread late([&] {
        std::this_thread::sleep_for(milliseconds(2500));
        g.answered(kShelly, 0xFC01, 0x27, true);
    });
    assert(g.wait(0x27));
    late.join();
    static_assert(zhac_rpc::kAnswerMs == 5000 && zhac_rpc::kSettleMs > 0, "m-f");

    // ── The worker (fix round 3) ──
    auto job = [](zhac_rpc::Job& j, std::uint8_t tag, std::uint8_t frames) {
        j.ieee = kShelly;
        j.frames.cluster = 0xFC01;
        j.frames.n = frames;
        for (std::uint8_t k = 0; k < frames; ++k) j.frames.bytes[k][0] = static_cast<std::uint8_t>(tag * 16 + k);
    };
    {   // A full queue refuses at once; nothing is overwritten.
        zhac_rpc::Worker<2> w;
        assert(w.push([&](zhac_rpc::Job& j) { job(j, 1, 1); }));
        assert(w.push([&](zhac_rpc::Job& j) { job(j, 2, 1); }));
        assert(!w.push([&](zhac_rpc::Job& j) { job(j, 3, 1); }));
        zhac_rpc::Job out{};
        w.pop(out);
        assert(out.frames.bytes[0][0] == 0x10);
        assert(w.push([&](zhac_rpc::Job& j) { job(j, 3, 1); }));   // room again once the worker took one
    }
    {   // A device that stays silent holds only the worker: a caller queues the next RPC at once. The worker runs one
        // RPC at a time, in order; a frame answered with success lets the next one go, silence stops the RPC there.
        zhac_rpc::Gate wg;
        zhac_rpc::Worker<4> w;
        std::mutex mu;
        std::vector<std::uint8_t> sent;     // frames in the order they went (tag * 16 + index)
        std::vector<std::uint8_t> result;   // per job: frames that went and were answered
        std::vector<std::thread> answers;
        const bool silent = true;           // job 1's device says nothing
        std::uint8_t tsn = 0x40;
        std::thread worker([&] {
            for (int n = 0; n < 3; ++n) {
                zhac_rpc::Job j{};
                w.pop(j);
                const std::uint8_t went = zhac_rpc::run(j, [&](const zhac_rpc::Job& jj, std::uint8_t k) -> std::uint8_t {
                    const std::uint8_t t = ++tsn;
                    std::lock_guard<std::mutex> l(mu);
                    sent.push_back(jj.frames.bytes[k][0]);
                    if (!(silent && jj.frames.bytes[k][0] >> 4 == 1))   // the device's answer, from the radio task
                        answers.emplace_back([&wg, t] { wg.answered(kShelly, 0xFC01, t, true); });
                    return t;
                }, 200, wg);
                std::lock_guard<std::mutex> l(mu);
                result.push_back(went);
            }
        });
        assert(w.push([&](zhac_rpc::Job& j) { job(j, 1, 2); }));
        std::this_thread::sleep_for(milliseconds(20));       // the worker waits for job 1's first answer now
        const auto t1 = steady_clock::now();
        const bool queued = w.push([&](zhac_rpc::Job& j) { job(j, 2, 3); }) && w.push([&](zhac_rpc::Job& j) { job(j, 3, 2); });
        const auto took = steady_clock::now() - t1;
        assert(queued && took < milliseconds(20));           // the callers return at once
        {
            std::lock_guard<std::mutex> l(mu);
            assert(result.empty());                          // while job 1 still waits for its device
        }
        worker.join();
        for (auto& a : answers) a.join();
        const std::vector<std::uint8_t> want_sent{0x10, 0x20, 0x21, 0x22, 0x30, 0x31};
        const std::vector<std::uint8_t> want_result{0, 3, 2};
        assert(sent == want_sent);       // job 1 stopped at its silent first frame; 2 and 3 whole, in order
        assert(result == want_result);   // job 1 failed (0 of 2), 2 and 3 done
    }
    {   // A frame the radio did not take stops the RPC there.
        zhac_rpc::Gate wg;
        zhac_rpc::Job j{};
        job(j, 4, 3);
        int calls = 0;
        assert(zhac_rpc::run(j, [&](const zhac_rpc::Job&, std::uint8_t k) -> std::uint8_t {
                   ++calls;
                   if (k == 1) return 0;
                   wg.answered(kShelly, 0xFC01, 0x50, true);
                   return 0x50;
               }, 100, wg) == 1 && calls == 2);
    }
    std::printf("rpc_gate: all passed\n");
    return 0;
}
