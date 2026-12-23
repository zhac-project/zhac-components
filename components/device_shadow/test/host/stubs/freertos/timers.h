// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Minimal host shim for the FreeRTOS software-timer API used by device_shadow
// for the per-device debounce and occupancy-TTL timers. On the host the timer
// service task does not exist, so timers never FIRE — the debounce-flush and
// occupancy=0 synthesis they would trigger run on task_shadow, which is also
// stubbed out (see task.h). The tests therefore characterize the arm/disarm
// bookkeeping (a non-null handle is created, stored, and deleted) rather than
// callback delivery, which is documented as not host-testable.
//   xTimerCreate        → non-null dummy handle (so the create-guard succeeds)
//   xTimerReset/Change  → pdPASS
//   xTimerIsTimerActive → pdFALSE (never armed from the host's perspective)
//   pvTimerGetTimerID   → the ID the LAST xTimerCreate was given
//   vTimerSetTimerID    → no-op (relocation fixup in device_shadow_remove)
// A test may fire the last created timer itself: g_stub_last_timer_cb(handle) runs the real callback, which reads
// its entry back through pvTimerGetTimerID (so nothing may create another timer, or relocate the entry, in between).
#pragma once
#include "FreeRTOS.h"

typedef void* TimerHandle_t;
typedef void (*TimerCallbackFunction_t)(TimerHandle_t);

inline void*                   g_stub_last_timer_id = nullptr;
inline TimerCallbackFunction_t g_stub_last_timer_cb = nullptr;
static inline TimerHandle_t xTimerCreate(const char*, TickType_t, UBaseType_t,
                                         void* id, TimerCallbackFunction_t cb) {
    static int s_timer_obj = 0;
    g_stub_last_timer_id = id;
    g_stub_last_timer_cb = cb;
    return &s_timer_obj;
}
static inline BaseType_t xTimerReset(TimerHandle_t, TickType_t) { return pdPASS; }
// The occupancy TTL and the "no motion since" count use xTimerChangePeriod:
// count those (re)arms and keep the last period, so a test can see which
// interval armed it.
inline int        g_stub_change_period_calls = 0;
inline TickType_t g_stub_last_period         = 0;
inline bool       g_stub_change_period_fails = false;   // the timer command queue is full
static inline BaseType_t xTimerChangePeriod(TimerHandle_t, TickType_t period, TickType_t) {
    g_stub_change_period_calls++;
    g_stub_last_period = period;
    return g_stub_change_period_fails ? pdFALSE : pdPASS;
}
static inline BaseType_t xTimerDelete(TimerHandle_t, TickType_t) { return pdPASS; }
inline int g_stub_stop_calls = 0;   // W6-H4: running = false stops the reset
static inline BaseType_t xTimerStop(TimerHandle_t, TickType_t) { g_stub_stop_calls++; return pdPASS; }
static inline BaseType_t xTimerIsTimerActive(TimerHandle_t) { return pdFALSE; }
static inline void*      pvTimerGetTimerID(TimerHandle_t) { return g_stub_last_timer_id; }
static inline void       vTimerSetTimerID(TimerHandle_t, void*) {}
