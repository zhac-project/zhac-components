// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Send-when-awake queue for devices that sleep between polls.
//
// A sleeping end device only hears its parent right after it polls. A frame
// for it waits in the parent's indirect queue for ~7.7 s and is then dropped
// without a word, so a write or a Tuya query sent while a battery radiator
// valve dozed simply never arrived (Saswell SEA801: Configure, schedule saves).
// The adapter keeps the idempotent frames it sent to such a device and sends
// them again right after the device next transmits -- it is awake then.
//
// A held write is dropped as soon as the device reports a new value for its key
// (applied, or changed on the device since: a newer value must not be
// overwritten), after kMaxTries resends, when the device answers it with a Write
// Attributes Response (on_write_rsp), or after kMaxAgeMs. A report of the value
// it had before the write, such as a valve's hourly one, only says that it has
// not heard the write yet. Switching something on is the exception: any report
// of the key ends it. A water valve may have heard the ON, lost its report and
// closed by its own timer, and a second ON would open it again. "Switching on"
// is a boolean or the word ON written over off (wake_hold), or a device that
// answers with a boolean false (wake_seen: a rule writes ON as the number 1);
// a number going from 0 to 1 is a setting. A held query has no key that proves
// it arrived and is resent once. Pure C++, no ESP-IDF, so the policy has a
// host test (test/host); the adapter adds the lock, the task and the radio.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>

namespace zhac_wake {

constexpr std::size_t   kSlots    = 64;                    // all devices together: a rule can set 24 valves at once
constexpr std::size_t   kKeyMax   = 47;                    // ATTR_KEY_MAX - 1: a z2m key, whole
// The adapter's encode buffer (zhac_tz::kFrameMax): the largest ZCL frame one unfragmented APS frame carries with
// network security (127 - MAC 11 - NWK 8 - NWK security 18 - APS 8 = 82 bytes). A Slacky thermostat's 10-transition
// heat + cool schedule is 66 (round 2026-12-07 W6-B1).
constexpr std::size_t   kFrameMax = 82;
constexpr std::uint32_t kMaxAgeMs = 60u * 60u * 1000u;     // an hour
constexpr std::uint32_t kMinGapMs = 10u * 1000u;           // past the ~7.7 s indirect hold
constexpr std::uint8_t  kMaxTries = 3;

struct Frame {
    bool          used;
    bool          query;       // Tuya dataQuery: resent once, no key to confirm it
    bool          due;         // marked by on_wake, collected by take_due
    std::uint8_t  src_ep;      // the hub's endpoint it went from, 0 = the radio's default (EER53000: 11; in padding)
    std::uint16_t profile;     // the APS profile it went with, 0 = the radio's default (Shelly RPC 0xC001; in padding)
    std::uint64_t ieee;
    std::uint16_t nwk;         // the address the device last spoke from
    char          key[kKeyMax + 1];
    std::uint8_t  ep;
    std::uint16_t cluster;
    std::uint8_t  len;
    std::uint8_t  bytes[kFrameMax];
    std::uint32_t born_ms;
    std::uint32_t last_ms;     // last (re)send
    std::uint8_t  tries;       // resends so far
    std::uint8_t  sent_tsn[2]; // TSNs the radio hook put on the air, newest first, 0 = none: a write's response echoes one
    // One write of several frames (W6-H4): `part` = the frame's tz_frame index (0 the main one), `gap_ms` = the pause
    // z2m makes before it (resent with the same pause after the frame before it), `msg` = the write it belongs to (a
    // newer write of the key drops every frame of an older one), `seq` = hold order (due frames go in that order).
    std::uint8_t  part;
    std::uint16_t gap_ms;
    std::uint32_t msg;
    std::uint32_t seq;
    // The values (marks, below) a device that has not heard the write may still report. [0]: what the hub showed before
    // the oldest unconfirmed write of the key; then what it showed before this one and the two before it. 0 = none.
    std::uint32_t before[4];
};

// Safe to send twice: Tuya setData (0x00 / 0x04) and dataQuery (0x03) on
// 0xEF00, and ZCL global (frame type 0) Write Attributes (0x02) and Write Attributes Undivided (0x03). Commands such
// as a toggle or a scene recall are not held -- a second copy would act twice -- nor the reserved frame types 2 / 3.
bool holdable(std::uint16_t cluster, const std::uint8_t* zcl, std::size_t len);

// A value in 32 bits, to tell "the same again" from "changed": 21, 21.0 and "21" have one mark, as have true, "ON"
// and 1. Two decimals, as the shadow keeps. Never 0, which stands for no value, nor kNewValue.
constexpr std::uint32_t kNewValue = 1;   // no value's mark: whatever was shown, this is something else
std::uint32_t number_mark(double v);
std::uint32_t text_mark(const char* s);

class Queue {
public:
    // Keep a frame. Replaces the entry with the same (ieee, key, part), else takes a
    // free slot, else the oldest. False if it does not fit. `sent_tsn` is the TSN
    // the first copy went out with (0: nothing was sent). The held bytes carry the
    // library's placeholder TSN 0, not this number: the radio hook numbers its copy.
    // A frame of write `msg` (non-zero) first drops the key's frames of any other write.
    // `shown` / `wanted`: the marks of the value the hub showed before the write and of the written one; with 0 for
    // `shown` any report of the key ends the write. `gone` gets the frame a full queue pushed out.
    bool hold(std::uint64_t ieee, const char* key, bool query, std::uint8_t ep,
              std::uint16_t cluster, const std::uint8_t* bytes, std::size_t len,
              std::uint32_t now_ms, std::uint8_t sent_tsn = 0, std::uint16_t profile = 0,
              std::uint8_t src_ep = 0, std::uint8_t part = 0, std::uint16_t gap_ms = 0, std::uint32_t msg = 0,
              std::uint32_t shown = 0, std::uint32_t wanted = 0, Frame* gone = nullptr);

    // A frame take_due handed out was sent with `tsn` (0: the send failed). The entry
    // keeps the last two TSNs sent, so a response to the copy before is still known.
    // Ignored when the entry was replaced or dropped since take_due.
    void note_resend(const Frame& taken, std::uint8_t tsn);

    // `ieee` just transmitted from `nwk`. Drops its entries that expired, whose
    // key it reported with a new value (reported(key): the value's mark, 0 = not
    // reported) or that are out of tries; marks the rest due for a resend, at
    // most once per kMinGapMs. Returns how many are due.
    template <typename Reported>
    std::size_t on_wake(std::uint64_t ieee, std::uint16_t nwk, std::uint32_t now_ms,
                        Reported reported) {
        std::size_t due = 0;
        for (auto& e : slots_) {
            if (!e.used || e.ieee != ieee) continue;
            if (now_ms - e.born_ms > kMaxAgeMs) { e = Frame{}; continue; }
            const std::uint32_t mark = e.query ? 0 : reported(static_cast<const char*>(e.key));
            if (mark && std::find(std::begin(e.before), std::end(e.before), mark) == std::end(e.before)) {
                e = Frame{};
                continue;
            }
            if (e.due) { e.nwk = nwk; ++due; continue; }
            if (now_ms - e.last_ms < kMinGapMs) continue;
            if (e.tries >= (e.query ? 1 : kMaxTries)) { e = Frame{}; continue; }
            e.due = true;
            e.nwk = nwk;
            ++due;
        }
        return due;
    }

    // The device answered a Write Attributes (a global 0x04 frame from `ieee` on `cluster`, sequence
    // number `tsn`): drop the held write it answers -- whatever the status, the device has heard it and
    // resending a write it refused would not help. Matches the non-query entry whose frame is a global
    // Write Attributes (0x02 or Undivided 0x03) and that was sent with this TSN (hold, note_resend); the frame's own TSN
    // byte is the library's placeholder and is never compared. TSN 0 matches nothing. Nothing else is
    // dropped. True if one was.
    bool on_write_rsp(std::uint64_t ieee, std::uint16_t cluster, std::uint8_t tsn);

    // Forget every frame kept for `ieee` (the device was removed). How many went.
    std::size_t drop(std::uint64_t ieee);

    // Copy the due frame held first into `out` and record its resend. False when none is due.
    bool take_due(std::uint32_t now_ms, Frame& out);

    std::size_t pending(std::uint64_t ieee) const;

private:
    Frame slots_[kSlots] = {};
    std::uint32_t seq_ = 0;
};

// ── Settings z2m queues until the device reports (W6-H4) ──
// Schneider EER53000 listens only for a few seconds after it reports, so z2m keeps each setting in a per-device queue
// (wiserVactQueue: one entry per queue key, a newer one replacing the older in its place) and sends the queue, in
// order, when the valve reports hvacThermostat; the frame is built then, from what z2m keeps at that moment. The
// library's converter says so (TzDispatchResult::queue_key; the report: DispatchResult::flush_queue). Kept here: the
// key and value of each setting, sent again through the library (ctx.tz_flush) by the adapter's wake task. In RAM
// only, as z2m's (lost on a restart). Full: the oldest setting goes.
constexpr std::size_t kHeldSlots   = 16;
constexpr std::size_t kQueueKeyMax = 31;
constexpr std::size_t kTextMax     = 47;   // a text value, whole

struct Held {
    bool          used;
    bool          due;        // the device reported: send it now
    std::uint8_t  ep;         // the endpoint the set named
    std::uint8_t  kind;       // the value's kind, as the adapter's zhac_set_item_t has it; b / u / i / f / text below
    std::uint64_t ieee;
    std::uint16_t nwk;        // the address the device reported from
    std::uint32_t seq;        // queue order: the order each queue key first came
    char          qkey[kQueueKeyMax + 1];
    char          key[kKeyMax + 1];
    bool          b;
    std::uint64_t u;
    std::int64_t  i;
    double        f;
    char          text[kTextMax + 1];
};

class HeldQueue {
public:
    // Keep `h` (ieee, qkey, key, ep, kind and value filled). The entry with the same (ieee, qkey) takes the new key and
    // value in its place; else a free slot; else the oldest goes (*pushed_out = true). False when qkey, key or text
    // does not fit (nothing kept).
    // `evicted` (if given) gets a copy of the setting that went to make room.
    bool put(const Held& h, bool* pushed_out = nullptr, Held* evicted = nullptr);
    // Forget every setting kept for `ieee` (the device was removed). How many went.
    std::size_t drop(std::uint64_t ieee);
    // `ieee` reported from `nwk`: its settings are due. How many.
    std::size_t flush(std::uint64_t ieee, std::uint16_t nwk);
    // Take the due setting queued first, out of the queue. False when none is due.
    bool take_due(Held& out);
    std::size_t pending(std::uint64_t ieee) const;

private:
    Held slots_[kHeldSlots] = {};
    std::uint32_t seq_ = 0;
};

// ── Frames that go after a pause (W6-H4) ──
// z2m waits between two commands of one write (utils.sleep: Immax 07703L 500 ms between its two datapoints). The
// adapter keeps such a frame (and every frame after it in the same write) here with its time and the wake task sends
// it, so the caller -- the web server, MQTT, the rules, Lua -- never waits for it.
constexpr std::size_t kLaterSlots = 8;

struct Later {
    bool          used;
    bool          hold;       // held for a sleeper once sent (a resent setting is not: it goes once)
    std::uint8_t  ep;
    std::uint8_t  src_ep;
    std::uint8_t  part;
    std::uint16_t cluster;
    std::uint16_t profile;
    std::uint16_t gap_ms;
    std::uint16_t nwk;
    std::uint64_t ieee;
    std::uint32_t due_ms;
    std::uint32_t msg;
    std::uint32_t seq;
    char          key[kKeyMax + 1];
    std::uint8_t  len;
    std::uint8_t  bytes[kFrameMax];
};

class LaterQueue {
public:
    // Keep `l` (all but used / seq filled) until due_ms. False when full or the frame does not fit.
    bool push(const Later& l);
    // The frame whose time has come, kept first. False when none is due.
    bool take_due(std::uint32_t now_ms, Later& out);
    // How long until the next one is due, at most cap_ms (0: one is due now).
    std::uint32_t wait_ms(std::uint32_t now_ms, std::uint32_t cap_ms) const;

private:
    Later slots_[kLaterSlots] = {};
    std::uint32_t seq_ = 0;
};

}  // namespace zhac_wake
