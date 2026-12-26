// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include "zap_common.h"
#include <stdbool.h>
#include <string.h>

// A rule name cut to fit RuleSlot::name (23 bytes; the hub page sends names of any length) can end inside
// a UTF-8 character, and one invalid byte in a WebSocket text frame closes the socket (the hub page's and
// the cloud's). Terminates `name` within `cap` bytes and drops a character cut short at its end; anything
// else is left as it is. simple_rules applies it when it stores a name, rule_store_load / _load_all when
// they read one, which repairs names stored before the cut was fixed.
static inline void rule_store_trim_name(char* name, size_t cap) {
    size_t n = strnlen(name, cap);
    if (n == cap) name[--n] = '\0';
    size_t i = n, cont = 0;
    while (i > 0 && cont < 3 && ((unsigned char)name[i - 1] & 0xC0) == 0x80) { i--; cont++; }
    const unsigned char lead = i > 0 ? (unsigned char)name[i - 1] : 0;
    const size_t need = lead >= 0xF0 ? 3 : lead >= 0xE0 ? 2 : lead >= 0xC0 ? 1 : 0;
    if (cont < need) name[i - 1] = '\0';
}

// Opens the store (NVS namespace zap_rules). Call once from app_main.
// `data_part`: the firmware's large NVS partition, already initialised (zap_store_init does it), or null for none:
// the rules then stay on `nvs`. They move to it once, whole, when `settled` says that no older firmware can come
// back by itself any more (it reads `nvs` only); until then they are read and written where they are. Rules that
// such a firmware made on `nvs` after the move (installed by hand) are added to the others here.
void rule_store_init(const char* data_part = nullptr, bool settled = false);

// The running image has just become settled: the flush task moves the rules within a second, or, when they moved
// before, adds the ones an older firmware made on `nvs` since. Then it calls `added`, holding no lock, for the caller
// to load them (simple_rules_reload). No effect without the flush task or the large partition.
void rule_store_move(void (*added)() = nullptr);

// Save (create or update) a RuleSlot. Returns true on success.
bool rule_store_save(const RuleSlot* slot);

// Load a single RuleSlot by rule_id. Returns false if not found.
bool rule_store_load(uint16_t rule_id, RuleSlot* out);

// Delete a rule. Returns false if not found OR if the erase/commit
// failed (the flush path distinguishes the two via the internal
// rule_store_delete_err tri-state).
bool rule_store_delete(uint16_t rule_id);

// Load all saved RuleSlots into out[0..max_count-1]. Returns count loaded.
uint16_t rule_store_load_all(RuleSlot* out, uint16_t max_count);

// Number of persisted rule slots in NVS (cheap key-count; does not merge
// the writeback overlay or validate CRCs). Lets a fixed-size-cache reader
// detect that more rules are stored than it can hold active. Returns 0 on
// an uninitialised store.
uint16_t rule_store_count();

// Highest rule_id present across the ENTIRE persisted store — all NVS
// slots (up to ZAP_MAX_RULES) plus any uncommitted writeback edits — not
// just the subset another layer happens to have cached. Returns 0 when the
// store is empty. Callers allocating a fresh id MUST derive it from this
// (max_id + 1), never from a partial in-memory view, or a persisted-but-
// uncached rule's id can be reissued and silently overwritten. Cheap: ids
// are parsed straight from the NVS key (`r_%04X`), no blob loads.
uint16_t rule_store_max_id();

// ── Writeback cache (PSRAM-backed, deferred NVS commit) ──────────────────
//
// Same pattern as zap_store_flush: rule edits sit in PSRAM until the flush
// task has written them, within a second, or at once when somebody waits
// (rule_store_wait_saved). rule_store_load / load_all consult the pending
// writeback table so callers always see the latest edit, even before it hits
// flash. A refused write stays there and is tried again once a minute.

// Start the background flush task. Idempotent.
void rule_store_flush_init();

// Queue a rule save. False only when it had to be written here and now (no
// flush task, table full) and flash refused it.
bool rule_store_mark_dirty(const RuleSlot* slot);

// Queue a rule deletion. Overrides any pending dirty-write for same id.
// False as above; a rule that was never in flash is no failure.
bool rule_store_mark_delete(uint16_t rule_id);

// Wakes the flush task and waits until the rule's latest edit is in flash: 2 s
// at most. False: flash refused it, or did not answer in time; the edit stays
// pending. Not under a lock the rule engine needs.
bool rule_store_wait_saved(uint16_t rule_id);

// Synchronous full flush — call from shutdown handlers / OTA handoff.
// Durability barrier: also waits (bounded) for commits already in flight
// on the background flush task, so on return pending edits are on flash;
// entries whose write fails twice remain pending and are logged at error
// level. Blocks; task context only (uses vTaskDelay).
void rule_store_flush_now();
