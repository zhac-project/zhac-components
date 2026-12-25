// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The bridge's queue, a real one: test_bridge_task.cpp defines these.
#pragma once
#include "freertos/FreeRTOS.h"
typedef void* QueueHandle_t;
QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t item_bytes);
void          vQueueDelete(QueueHandle_t);
BaseType_t    xQueueSend(QueueHandle_t, const void* item, TickType_t);
BaseType_t    xQueueReceive(QueueHandle_t, void* item, TickType_t);
