// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <cstdint>
typedef int      BaseType_t;
typedef unsigned UBaseType_t;
typedef uint32_t TickType_t;
#define pdTRUE  1
#define pdFALSE 0
#define pdPASS  1
#define pdFAIL  0
#define portMAX_DELAY ((TickType_t)0xFFFFFFFF)
#define configMINIMAL_STACK_SIZE 768
#define configASSERT(x) ((void)0)
// device_shadow derives seconds/milliseconds from the tick count.
#define configTICK_RATE_HZ 1000
// IDF's own: the product is TickType_t, so it wraps above 4294967 ms at 1000 Hz.
#define pdMS_TO_TICKS(ms) ((TickType_t)(((TickType_t)(ms) * (TickType_t)configTICK_RATE_HZ) / (TickType_t)1000U))
#define portTICK_PERIOD_MS 1
