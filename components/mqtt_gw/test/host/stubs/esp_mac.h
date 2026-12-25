// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <cstdint>
#include "esp_err.h"
enum esp_mac_type_t { ESP_MAC_WIFI_STA, ESP_MAC_BASE };
static inline esp_err_t esp_read_mac(uint8_t* mac, esp_mac_type_t) {
    for (int i = 0; i < 6; i++) mac[i] = static_cast<uint8_t>(0xA0 + i);
    return ESP_OK;
}
