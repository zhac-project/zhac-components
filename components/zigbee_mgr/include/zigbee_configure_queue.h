// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <cstdint>

struct ZapDevice;

// Post-interview configure queue (Step 3 of the backend-agnostic lifecycle).
//
// Separates the potentially slow, retry-friendly configure step (binding,
// attribute reporting setup, cluster-specific writes) from the synchronous
// interview. A dedicated worker owns configure so that:
//
//   - the interview task never blocks on a flaky bind/configure round-trip;
//   - failed configures are retried with exponential backoff without
//     spinning the RX path;
//   - successful configures are deduped — ConfigureState::DONE is terminal
//     and the worker early-exits without re-binding a device on every
//     rejoin (prevents wasting binding-table slots on constrained devices).

void zigbee_configure_init();

// Enqueue a device for (re-)configure. Idempotent: if the device is already
// ConfigureState::DONE the worker will skip it, so callers don't need to
// dedupe themselves.
void zigbee_configure_enqueue(uint64_t ieee);

// z2m `configureSetPowerSourceWhenUnknown` (lib/utils.ts:761): a definition's configure gives a device that has no
// power source the one its definition names (`when_unknown`: ZCL powerSource 0x01 mains, 0x03 battery; 0 = the
// definition names none). The worker calls it after a successful configure, under the pool lock. A power source
// the device reported (Basic 0x0007, read by the interview) is never replaced, and neither is a value pinned by the
// definition's always-wins `power_source_override`: only `power_source == 0` takes it. True when it changed.
bool zigbee_apply_power_source_when_unknown(ZapDevice* dev, uint8_t when_unknown);
