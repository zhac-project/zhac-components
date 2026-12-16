// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// A FreeRTOS queue for the host: items copied in and out, real threads may block on it.
#pragma once
#include "FreeRTOS.h"
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
struct QueueRec {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::string> items;
    size_t item, depth;
};
typedef QueueRec* QueueHandle_t;
inline QueueHandle_t xQueueCreate(UBaseType_t depth, UBaseType_t item) {
    auto* q = new QueueRec;
    q->item = item;
    q->depth = depth;
    return q;
}
inline void vQueueDelete(QueueHandle_t q) { delete q; }
inline BaseType_t xQueueSend(QueueHandle_t q, const void* p, TickType_t) {   // never waits: full is full
    std::lock_guard<std::mutex> l(q->m);
    if (q->items.size() >= q->depth) return pdFALSE;
    q->items.emplace_back(static_cast<const char*>(p), q->item);
    q->cv.notify_one();
    return pdTRUE;
}
inline UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q) {
    std::lock_guard<std::mutex> l(q->m);
    return static_cast<UBaseType_t>(q->items.size());
}
inline BaseType_t xQueueReceive(QueueHandle_t q, void* p, TickType_t ms) {
    std::unique_lock<std::mutex> l(q->m);
    const auto ready = [q] { return !q->items.empty(); };
    if (ms == portMAX_DELAY) q->cv.wait(l, ready);
    else if (!q->cv.wait_for(l, std::chrono::milliseconds(ms), ready)) return pdFALSE;
    std::memcpy(p, q->items.front().data(), q->item);
    q->items.pop_front();
    return pdTRUE;
}
