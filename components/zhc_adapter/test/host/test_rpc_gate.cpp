// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// One frame of a non-default-profile RPC (Shelly Gen4) answered before the next (src/rpc_gate.hpp, W6-B fix round 2,
// I-A): the device's Write Attributes Response for the frame's TSN, success only; none within the time = failed.
#include <cassert>
#include <chrono>
#include <cstdio>
#include <thread>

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
    std::printf("rpc_gate: all passed\n");
    return 0;
}
