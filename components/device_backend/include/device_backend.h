// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// components/device_backend/include/device_backend.h
// The radio behind the hub: one DeviceBackend per protocol, registered at startup.
#pragma once
#include "zap_common.h"
#include <cstdint>

static constexpr uint8_t DEVICE_BACKEND_MAX = 4;

struct DeviceBackend {
    NcpProtocol protocol;
    const char* name;           // "Zigbee"

    bool   (*init)(void);
    bool   (*is_running)(void);
    bool   (*remove_device)(uint64_t ieee);
};

// Registry — call at startup from each backend
bool device_backend_register(DeviceBackend* b);

// Lookup by protocol type
DeviceBackend* device_backend_find(NcpProtocol proto);

// Iterate all registered backends (returns count)
uint8_t device_backend_count();
DeviceBackend* device_backend_get(uint8_t index);
