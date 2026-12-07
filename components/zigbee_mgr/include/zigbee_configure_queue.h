// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <cstdint>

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

// ── Simple-descriptor re-read ────────────────────────────────────────────
// A definition's bind / report row with endpoint 0 goes to the endpoints whose
// simple descriptor lists the cluster. Both interviews go on past a failed
// Simple_Desc (sleepy devices miss them), so an endpoint can stay without one;
// the row then asks for a re-read instead of failing for good. The re-read reads
// only what is missing (Active_EP when no endpoint is described, Simple_Desc for
// each endpoint not described), merges only the answers that came, and queues
// configure once when something new came. One at a time per device; five that
// bring nothing new and it stops asking, until one brings something, the device
// is forgotten or it is paired again.

#include "zap_common.h"   // ZAP_CLUSTERS_PER_EP

// One Simple_Desc answer (lists clamped to ZAP_CLUSTERS_PER_EP).
struct ZdoSimpleDesc {
    uint16_t profile_id;
    uint16_t device_id;
    uint8_t  n_in;
    uint8_t  n_out;
    uint16_t in[ZAP_CLUSTERS_PER_EP];
    uint16_t out[ZAP_CLUSTERS_PER_EP];
};

// A backend's blocking ZDO requests, run on its interview task. Active_EP
// writes at most 8 endpoints. False = no answer.
struct ZdoDescriptorOps {
    bool (*active_ep)(uint16_t nwk, uint8_t* eps, uint8_t* n);
    bool (*simple_desc)(uint16_t nwk, uint8_t ep, ZdoSimpleDesc* out);
};

// Run one re-read of `ieee` (the backend's interview task, for a request it
// queued). True when something new came: then configure has been queued.
bool zigbee_descriptors_reread_run(uint64_t ieee, const ZdoDescriptorOps& ops);

// Forget `ieee`'s re-read state (count, request pending): the device was
// forgotten or paired again.
void zigbee_descriptors_reread_reset(uint64_t ieee);

// Backend (link time, like zigbee_interview_trigger): queue one re-read of
// `ieee` for its interview task, which runs zigbee_descriptors_reread_run
// (the wired backend holds it for a sleeping device until it next transmits).
// False = not queued.
bool zigbee_descriptors_reread_queue(uint64_t ieee);
