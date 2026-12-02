// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The hub's answers to a Tuya MCU's own requests on 0xEF00, as z2m's tuyaBase
// gives them (zigbee-herdsman-converters lib/tuya.ts):
//   0x24 mcuSyncTime                -> 08 00 + UTC + local seconds, big-endian,
//                                      since 1970 (time_start 1) or 2000 (2)
//   0x25 mcuGatewayConnectionStatus -> 01 00 01, "connected"
// A status query left unanswered is what an LCD sensor shows as "connection
// lost". Also the unsolicited time push of z2m's `forceTimeUpdates` devices:
// the same 0x24 body, at most once an hour (TimePushGate). Pure C++, no
// ESP-IDF, so it has a host test (test/host).
#pragma once

#include <cstddef>
#include <cstdint>
#include <ctime>

#include "zap_clock.h"

namespace tuya_mcu {

// The mcuSyncTime (0x24) payload, `out` / return value = its length: 08 00 +
// UTC + local seconds, 10 bytes, or 0 = nothing to send. Time goes out only
// for a time_start (z2m's default is "off") and once our clock is set -- a
// 1970 answer would be worse than none. Local = UTC + the offset of the TZ the
// port set (none set: local == UTC). One body for the answer to the device's
// own request (reply) and for the unsolicited push (forced_push_due).
inline std::size_t sync_frame(std::uint8_t time_start, std::time_t now, std::uint8_t (&out)[10]) {
    if (!time_start || !zap_clock_is_set(now)) return 0;
    struct tm g{};
    gmtime_r(&now, &g);
    g.tm_isdst = -1;
    const long gmtoff = static_cast<long>(now - mktime(&g));
    const std::uint32_t utc = static_cast<std::uint32_t>(now - (time_start == 2 ? 946684800 : 0));
    const std::uint32_t local = static_cast<std::uint32_t>(utc + gmtoff);
    out[0] = 0x08; out[1] = 0x00;       // payloadSize 8 (u16 LE)
    for (int i = 0; i < 4; ++i) {
        out[2 + i] = static_cast<std::uint8_t>(utc >> (24 - 8 * i));
        out[6 + i] = static_cast<std::uint8_t>(local >> (24 - 8 * i));
    }
    return 10;
}

// The command id to answer the request frame `zcl` (ZCL header + payload, as
// received on 0xEF00) with, its payload in `out` / `out_len`; 0 = no answer.
inline std::uint8_t reply(const std::uint8_t* zcl, std::size_t len, std::uint8_t time_start,
                          std::time_t now, std::uint8_t (&out)[10], std::size_t& out_len) {
    out_len = 0;
    if (!zcl || len < 3 || (zcl[0] & 0x03) != 0x01) return 0;   // cluster-specific only
    const std::size_t at = (zcl[0] & 0x04) ? 4 : 2;              // a manufacturer code comes first
    if (len <= at) return 0;
    if (zcl[at] == 0x25) {
        out[0] = 0x01; out[1] = 0x00;   // payloadSize 1 (u16 LE)
        out[2] = 0x01;                  // connected
        out_len = 3;
        return 0x25;
    }
    if (zcl[at] != 0x24) return 0;
    out_len = sync_frame(time_start, now, out);
    return out_len ? 0x24 : 0;
}

// z2m's `forceTimeUpdates`: a device with a very bad clock gets the time
// pushed unasked, at most once an hour, whenever it sends something (z2m:
// nextLocalTimeUpdate in tuyaBase's fromZigbee). This keeps the last push per
// device. Only the decode path (zhac_adapter_try_decode, the one Zigbee rx
// task) touches it: no lock, no heap. Time is the ms-since-boot counter; the
// difference is taken unsigned, so its 49.7-day wrap is harmless.
class TimePushGate {
public:
    static constexpr std::uint32_t kPeriodMs = 3600000;

    // True when `ieee` had no push since boot or its last one is at least an
    // hour old; that call records `now_ms` as the push. A refusal records
    // nothing. The mcuSyncTime answer to a forceTimeUpdates device's own
    // request calls this too, so a push does not follow it at once. Only such
    // devices may call it: the slots are for them alone.
    bool take(std::uint64_t ieee, std::uint32_t now_ms) {
        Slot* spare = nullptr;
        Slot* oldest = nullptr;
        for (Slot& s : slots_) {
            if (!s.used) {
                if (!spare) spare = &s;
            } else if (s.ieee == ieee) {
                if (now_ms - s.at_ms < kPeriodMs) return false;
                s.at_ms = now_ms;
                return true;
            } else if (!oldest || now_ms - s.at_ms > now_ms - oldest->at_ms) {
                oldest = &s;
            }
        }
        // ponytail: 16 slots, for forceTimeUpdates devices only; a 17th device
        // evicts the oldest, which then gets an early push on its next frame
        // (harmless). Grow kSlots if a hub ever carries more of them than that.
        Slot* dst = spare ? spare : oldest;
        *dst = Slot{ieee, now_ms, true};
        return true;
    }

private:
    static constexpr int kSlots = 16;
    struct Slot {
        std::uint64_t ieee = 0;
        std::uint32_t at_ms = 0;
        bool used = false;
    };
    Slot slots_[kSlots];
};

// Whether the unsolicited time push to `ieee` is due now. `time_start` is the
// device's epoch (0 = "off": z2m pushes nothing then); an unset clock holds
// the push back as well. Both leave the gate untouched, so the first frame
// after the clock syncs pushes at once.
inline bool forced_push_due(TimePushGate& gate, std::uint64_t ieee, std::uint8_t time_start,
                            std::time_t now, std::uint32_t now_ms) {
    if (!time_start || !zap_clock_is_set(now)) return false;
    return gate.take(ieee, now_ms);
}

}  // namespace tuya_mcu
