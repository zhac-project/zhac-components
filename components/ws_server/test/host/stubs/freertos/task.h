// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include "FreeRTOS.h"
#include <thread>
typedef void* TaskHandle_t;
typedef void (*TaskFunction_t)(void*);
inline TaskHandle_t xTaskGetCurrentTaskHandle() { return reinterpret_cast<TaskHandle_t>(pthread_self()); }
// xTaskCreate starts a real thread only when a test sets this (test_ws_async.cpp: the broadcast sender, R16); else it
// fails, and ws_server broadcasts from the caller as before -- what the other tests check.
inline bool g_tasks_start = false;
inline BaseType_t xTaskCreate(TaskFunction_t fn, const char*, uint32_t, void* arg, UBaseType_t, TaskHandle_t*) {
    if (!g_tasks_start) return pdFAIL;
    std::thread(fn, arg).detach();
    return pdPASS;
}
inline BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char* n, uint32_t s, void* a, UBaseType_t p,
                                          TaskHandle_t* t, BaseType_t) {
    return xTaskCreate(fn, n, s, a, p, t);
}
