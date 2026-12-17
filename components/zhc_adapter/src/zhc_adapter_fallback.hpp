// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Generic fallback for devices that don't match any library definition.
//
// When a newly-joined device has an unknown model / manufacturer but
// exposes standard ZCL clusters (0x0006 OnOff, 0x0402 TempMeas, …)
// the interview feeds the parsed Simple_Desc_rsp cluster list here;
// `synth_definition()` lazily builds a minimal `PreparedDefinition`
// from a static cluster→expose mapping table, reusing the library's
// generic FZ/TZ converters. The caller then drives the rest of the
// pipeline (decode / configure) through the synthetic def exactly as
// with a real one.

#pragma once

#include <cstdint>
#include <cstddef>

#include "zhc_adapter.h"   // ZapDevice, zhac_support_t, zhac_support_gap_t

namespace zhc { struct PreparedDefinition; }

namespace zhc_fallback {

// Called by zigbee_interview after each Simple_Desc_rsp. Subsequent
// calls for the same (ieee, endpoint) overwrite prior data.
void register_endpoint(std::uint64_t ieee,
                       std::uint8_t  endpoint,
                       std::uint16_t profile_id,
                       std::uint16_t device_id,
                       const std::uint16_t* in_clusters,  std::size_t n_in,
                       const std::uint16_t* out_clusters, std::size_t n_out);

// Drop all fallback state for this IEEE (device removal / re-pair).
void clear(std::uint64_t ieee);

// The pool gets a device's clusters from its interview, which runs once, not every boot, and keeps 16 devices
// (LRU). `fn(ieee)` puts them back (register_endpoint per endpoint) from the descriptors the interview stored:
// synth_definition calls it for a device the pool holds nothing for, outside the pool mutex. Null: none.
void set_refill(void (*fn)(std::uint64_t ieee));

// Return true if we hold cluster data for this IEEE. Used by has_def
// to flip UNMATCHED → MATCHED when a synthetic def can carry the
// device.
bool has_data(std::uint64_t ieee);

// Return false iff `def_ptr` points into the synth pool's built-def
// storage AND the slot holding it no longer belongs to `ieee`
// (evicted / cleared / repurposed since the pointer was resolved).
// nullptr and pointers outside the pool (registry defs) return true —
// ownership doesn't apply to them. Checked under the pool mutex; used
// by the adapter's decode-miss re-cache to close the resolve→store
// race against a concurrent eviction's invalidation walk.
bool owns(std::uint64_t ieee, const void* def_ptr);

// Return a synthesized PreparedDefinition, or nullptr if no cluster
// data is registered or no mapped clusters were found. `model` /
// `manufacturer` seed `def.model` / `.vendor` so logs / UI render
// sensibly; pass the ZapDevice fields verbatim.
//
// Pointer stability / concurrency contract:
//   * The pool is internally mutex-protected; all functions here are
//     safe to call from any task.
//   * A definition is NEVER rebuilt in place. Each slot keeps an A/B
//     double buffer: a rebuild (triggered by new endpoint data, a
//     `base` change, or changed model/manufacturer labels) writes the
//     inactive half and publishes it by flipping the active index, so
//     a previously returned pointer keeps referencing fully-consistent
//     (if stale) bytes.
//   * Residual one-generation rule — THE lifetime rule: a returned
//     pointer's bytes stay intact until the SECOND rebuild of the same
//     device's slot (the next rebuild writes the other half; the one
//     after that rewrites the pointed-at bytes). Do not stash the
//     pointer — re-resolve via synth_definition() (or the adapter's
//     cached_def, which eviction/clear invalidates).
//   * Epoch invariant: every rebuild trigger pairs with a cached_def
//     invalidation (register_endpoint / identity fill / device
//     remove), so a correctly re-resolved pointer is never older than
//     one rebuild and the second-rebuild rule above cannot be hit.
//   * `clear()` / LRU eviction drop the slot's identity and notify
//     zhc_adapter to forget cached pointers into the slot, but leave
//     the published bytes intact for one more generation so an
//     in-flight dispatch finishes against consistent data.
//
// When `base` is non-null, the synth emits only clusters the base
// definition does NOT handle — it neither binds them, decodes them (a
// from-zigbee converter on the cluster) nor exposes the key the synth
// would add, plain or as `<key>_<endpoint-map label>` (its expose table, or
// the keys its Tuya datapoint map yields). Use this to build
// a supplementary def that augments a registry match (e.g. a DIY fork
// that extends a known device with extra clusters). When `base` is null
// the synth stands alone and covers every mapped cluster the device
// advertises.
const zhc::PreparedDefinition* synth_definition(std::uint64_t ieee,
                                                 const char* model,
                                                 const char* manufacturer,
                                                 const zhc::PreparedDefinition* base = nullptr);

// Whether the synth maps an input cluster to exposes: the emitter table in zhc_adapter_fallback.cpp, the one list
// `synth_definition` builds from and `classify` judges by (0006 0008 0300 0001 0402 0405 0403 0400).
bool maps_cluster(std::uint16_t cluster);

// The device's support level (zhac_adapter_support's work, split out so it runs without the adapter's registry):
// `registry_def` says a registry definition resolves for it. An empty model id is UNKNOWN with the gap
// interview_incomplete; a registry definition is DEFINITION with no gap. Otherwise the static gaps are worked out
// from the stored record (what the generic fallback leaves out: clusters it does not map, manufacturer clusters,
// output clusters, what its pool cannot hold: see the table in the .cpp) and the synth is asked: a synth
// definition and no gap is GENERIC_COMPLETE, one with gaps GENERIC_PARTIAL, none NONE. `gaps` gets at most
// ZHAC_SUPPORT_GAPS_MAX entries, `*n_gaps` how many. Call it without the pool lock: the synth may refill from the pool.
zhac_support_t classify(const ZapDevice& dev, bool registry_def,
                        zhac_support_gap_t gaps[ZHAC_SUPPORT_GAPS_MAX], std::size_t* n_gaps);

}  // namespace zhc_fallback
