// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// ZHAC ↔ embedded/zhc/ adapter.
//
// Primary decode path for every device the zhc library can match. On a
// successful match the adapter logs the decoded payload and forwards
// each key/value through the shadow bridge (`zhac_adapter_register_shadow`)
// so values reach device_shadow + NVS. `zhac_adapter_try_decode` returns
// true when the library claimed the frame — callers use that as a
// "skip legacy fallback" signal so the old `zcl_converter` pipeline
// doesn't double-publish to the same device.
//
// Write path: `zhac_adapter_send_*` encodes a ZCL frame via the
// device's TzConverter array and hands it to the radio hook
// (`zhac_adapter_register_send`).
//
// Safe to call on every frame. Non-matching devices return quickly.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "zap_common.h"      // ZapDevice, ZAP_CLUSTERS_PER_EP
#include "zcl_attribute.h"   // ATTR_KEY_MAX

#ifdef __cplusplus
extern "C" {
#endif

// One-shot init — call from app_main once.
void zhac_adapter_init(void);

// Returns true if ZHC has a prepared definition matching the given
// modelId + manufacturerName, or — when `ieee != 0` — a synthetic
// cluster-based fallback is available for that device. Caller code
// uses this to classify a device as MATCHED/UNMATCHED (see
// zigbee_identity / zigbee_interview) without having to walk the
// library tables themselves. Pass ieee=0 for registry-only lookup
// (e.g. in a path where the device record isn't available yet).
bool zhac_adapter_has_def(uint64_t ieee,
                           const char* model_id,
                           const char* manufacturer_name);

// ── Support status: how well the hub understands a device (R4) ──────────────────────────────────
//
// Computed when asked and never stored (ZapDevice.support_state, the MATCHED / UNMATCHED the configure queue and
// repair paths read, is untouched).
typedef enum {
    ZHAC_SUPPORT_UNKNOWN,            // identity not ready: no model id yet
    ZHAC_SUPPORT_DEFINITION,         // a registry definition resolves
    ZHAC_SUPPORT_GENERIC_COMPLETE,   // no definition; the cluster fallback covers every cluster the device serves
    ZHAC_SUPPORT_GENERIC_PARTIAL,    // no definition; the fallback gives exposes but leaves clusters out
    ZHAC_SUPPORT_NONE,               // no definition and the fallback gives no exposes
} zhac_support_t;

typedef enum {
    ZHAC_GAP_INTERVIEW_INCOMPLETE,   // no model id yet
    ZHAC_GAP_UNMAPPED_CLUSTER,       // an input cluster the fallback does not map
    ZHAC_GAP_MFR_CLUSTER,            // an input cluster 0xEF00 or >= 0xFC00
    ZHAC_GAP_OUTPUT_CLUSTERS,        // output clusters (commands the device sends) the fallback ignores
    ZHAC_GAP_SYNTH_LIMIT,            // data the fallback's pool shape cannot take
    ZHAC_GAP_MORE,                   // the gaps left out of the list
    ZHAC_GAP_TUYA_DP,                // runtime: unclaimed Tuya datapoints (filled by the caller)
    ZHAC_GAP_UNHANDLED,              // runtime: frames no converter took (filled by the caller)
} zhac_gap_reason_t;

typedef struct {
    uint8_t  reason;                          // zhac_gap_reason_t
    uint8_t  ep;                              // 0 for interview_incomplete and more
    uint16_t cluster;                         // unmapped_cluster, mfr_cluster, synth_limit
    uint16_t count;                           // more: the gaps left out; output_clusters: the ids in `clusters`
    uint16_t clusters[ZAP_CLUSTERS_PER_EP];   // output_clusters, ascending
} zhac_support_gap_t;
#define ZHAC_SUPPORT_GAPS_MAX 17              // 16 static gaps and a final "more"

// The device's support level and static gaps, from a copy of its record taken under the pool lock. Call it with the
// lock released: the synth may refill from the pool. Nothing is stored (D1). A definition has no static gap;
// otherwise the gaps are by endpoint, then input clusters by id, then that endpoint's output clusters, the first 16
// and a final ZHAC_GAP_MORE with the count left out. `*n_gaps` is the number written to `gaps`.
zhac_support_t zhac_adapter_support(const ZapDevice* dev, zhac_support_gap_t gaps[ZHAC_SUPPORT_GAPS_MAX], size_t* n_gaps);

inline const char* zhac_support_name(zhac_support_t s) {
    switch (s) {
        case ZHAC_SUPPORT_DEFINITION:       return "definition";
        case ZHAC_SUPPORT_GENERIC_COMPLETE: return "generic_complete";
        case ZHAC_SUPPORT_GENERIC_PARTIAL:  return "generic_partial";
        case ZHAC_SUPPORT_NONE:             return "none";
        case ZHAC_SUPPORT_UNKNOWN:
        default:                            return "unknown";
    }
}
inline const char* zhac_gap_reason_name(uint8_t r) {
    switch (r) {
        case ZHAC_GAP_INTERVIEW_INCOMPLETE: return "interview_incomplete";
        case ZHAC_GAP_UNMAPPED_CLUSTER:     return "unmapped_cluster";
        case ZHAC_GAP_MFR_CLUSTER:          return "mfr_cluster";
        case ZHAC_GAP_OUTPUT_CLUSTERS:      return "output_clusters";
        case ZHAC_GAP_SYNTH_LIMIT:          return "synth_limit";
        case ZHAC_GAP_MORE:                 return "more";
        case ZHAC_GAP_TUYA_DP:              return "tuya_dp";
        case ZHAC_GAP_UNHANDLED:            return "unhandled";
        default:                            return "";
    }
}
// The datapoint id of a shadow key the hub publishes for an unclaimed Tuya datapoint, "dp_<n>" (1 to 3 digits, n <= 255,
// nothing after): n. -1 for any other key (dp_256, dp_1_l1, a name) and for null.
inline int zhac_adapter_raw_dp_id(const char* key) {
    if (!key || key[0] != 'd' || key[1] != 'p' || key[2] != '_') return -1;
    int n = 0, digits = 0;
    for (const char* p = key + 3; *p; p++, digits++) {
        if (*p < '0' || *p > '9' || digits == 3) return -1;
        n = n * 10 + (*p - '0');
    }
    return digits >= 1 && n <= 255 ? n : -1;
}

// Return the matched definition's `power_source_override` byte (ZCL
// Basic 0x0007 enum value: 0x01 Mains, 0x03 Battery, etc.), or 0 if
// the device isn't matched or the def has no override. z2m mirror:
// `m.forcePowerSource({powerSource: ...})`. Callers use this at
// interview time to pin `ZapDevice.power_source` for devices that
// misreport their power source on Basic.
uint8_t zhac_adapter_power_source_override(const char* model_id,
                                            const char* manufacturer_name);

// The matched definition's `power_source_when_unknown` byte (ZCL Basic 0x0007 enum value: 0x01 Mains, 0x03 Battery),
// or 0 if the device isn't matched or its def has none. z2m mirror: `configureSetPowerSourceWhenUnknown(...)`, which
// m.battery() (with reporting), m.onOff() (with configureReporting), m.light() and tuya's tuyaOnOff / tuyaLight put
// in a definition's configure. Unlike the override above it never replaces a power source the device reported: the
// configure queue gives it to a device only after a successful configure and only while `ZapDevice.power_source`
// is 0 (zigbee_apply_power_source_when_unknown).
uint8_t zhac_adapter_power_source_when_unknown(const char* model_id,
                                                const char* manufacturer_name);

// The matched definition's default "no motion" interval in seconds (z2m
// option `occupancy_timeout`: sensors that report motion but never "no
// motion"), or 0 when the device isn't matched or its def offers none.
uint16_t zhac_adapter_occupancy_timeout_default(const char* model_id,
                                                const char* manufacturer_name);

// The matched definition's vibration reset in seconds (z2m option
// `vibration_timeout`: sensors that report vibration but never its end), or 0
// when the device isn't matched or its def has none.
uint16_t zhac_adapter_vibration_timeout_default(const char* model_id,
                                                const char* manufacturer_name);

// The matched definition's `running` reset in seconds (z2m legacy.fz.tuya_cover: `running` false 3 s after the last
// movement report, unless a newer one comes), or 0 when the device isn't matched or its def has none (W6-H4).
uint16_t zhac_adapter_running_reset_default(const char* model_id, const char* manufacturer_name);

// Record the input/output cluster list parsed from a device's
// Simple_Desc_rsp. Called once per endpoint during the interview.
// Enables cluster-aware fallback exposes for devices that have no
// matching library definition (standard ZCL devices like the Arduino
// Zigbee range extender). Pass the raw ZCL cluster ids; the adapter
// maps them to the appropriate FZ/TZ converters + reporting specs.
void zhac_adapter_register_endpoint(uint64_t ieee,
                                     uint8_t  endpoint,
                                     uint16_t profile_id,
                                     uint16_t device_id,
                                     const uint16_t* in_clusters,
                                     size_t   n_in_clusters,
                                     const uint16_t* out_clusters,
                                     size_t   n_out_clusters);

// Drop fallback cluster data for this IEEE. Called by device-removal
// paths so a re-pair doesn't reuse stale endpoint info.
void zhac_adapter_fallback_clear(uint64_t ieee);

// Drop the settings that wait for this device's report or next wake-up. Called when it is removed but its record
// stays (a soft remove); zhac_adapter_fallback_clear does it too.
void zhac_adapter_drop_waiting(uint64_t ieee);

// Try to decode a single inbound ZCL frame with the new library.
// Returns true when the library both matched a prepared definition
// and produced ≥1 attribute. Each emitted key/value is forwarded to
// device_shadow (via zhc_shadow_bridge -> device_shadow_process), which
// runs the debounce/throttle/NVS pipeline and publishes onto the event
// bus; the decode itself also logs a summary at INFO level.
//
// - ieee:             device IEEE (for logging only).
// - model_id:         Basic cluster modelIdentifier; null / empty → skip.
// - manufacturer_name: Basic cluster manufacturerName; may be null.
//                     Required to discriminate Tuya `TS0601 +
//                     _TZE200_xxx` devices which share the same
//                     modelId. Lumi-style devices ignore this.
// - cluster_id:       from AfRawFrame.
// - src_endpoint:     from AfRawFrame.
// - linkquality:      from AfRawFrame.
// - zcl:              pointer to the ZCL body (byte 0 = frame control).
// - zcl_len:          bytes available from zcl.
bool zhac_adapter_try_decode(uint64_t ieee,
                              const char* model_id,
                              const char* manufacturer_name,
                              uint16_t group_id,
                              uint16_t cluster_id,
                              uint8_t src_endpoint,
                              uint8_t linkquality,
                              const uint8_t* zcl, size_t zcl_len);

// ── Send path ────────────────────────────────────────────────────────
//
// The adapter owns frame encoding (via the zhc library's TzConverters)
// but not the radio. Platform code registers a transmit hook at init
// time; the adapter calls it with a fully-prepared ZCL frame (header +
// payload) and the destination addressing. Hook is nullable — send
// calls are silent no-ops until one is registered.
//
// TSN should be patched by the hook before transmission (byte 1 of
// `zcl_data`, byte 3 of a manufacturer-specific frame); the encoder writes
// 0x00 as a placeholder. The hook returns the TSN it put on the air (1..255),
// or 0 when nothing was sent: a device's response echoes that number, and the
// adapter matches it against the writes it holds for a sleeping device.
// `profile_id`: the frame's APS profile, 0 = the radio's default (Home Automation 0x0104); a converter may name
// another (Shelly Gen4 RPC: 0xC001, TzDispatchResult::profile_id; W6-H H3).
// `src_ep`: the hub's endpoint the frame goes from, 0 = the radio's default (1); a converter may name another
// (Schneider EER53000: 11, TzDispatchResult::src_endpoint; W6-H4). A radio that cannot send from it refuses (0).
typedef uint8_t (*zhac_af_send_fn_t)(uint16_t nwk_addr, uint8_t dst_ep,
                                      uint16_t cluster_id,
                                      const uint8_t* zcl_data, size_t zcl_len, uint16_t profile_id,
                                      uint8_t src_ep);

// Registering the hook also starts the adapter's RPC task (TaskZhcRpc): the frames of a converter with its own
// profile wait for the device's answer there, never on the caller's task (W6-B fix round 3, ZHAC_SET_QUEUED).
void zhac_adapter_register_send(zhac_af_send_fn_t fn);

// Does this device switch its radio off between polls? Registered by the radio
// backend (it knows the neighbour table / power source). With it, the adapter
// holds the writes and Tuya queries it sends to such a device and sends them
// again right after the device next transmits: a frame for a sleeping device
// waits in its parent's indirect queue for ~7.7 s and is then dropped, so a
// write made while a battery valve dozed never arrived. A held write ends when
// the device reports that key or answers the write with a Write Attributes
// Response, after 3 resends or after an hour (see src/wake_queue.hpp). Without a registered predicate nothing is held.
typedef bool (*zhac_is_sleepy_fn_t)(uint64_t ieee);
void zhac_adapter_register_sleepy(zhac_is_sleepy_fn_t fn);

// Meter polling (src/meter_poll.hpp). Devices whose definition sets
// `meter_poll` and that are mains-powered get their meter read every
// CONFIG_ZHAC_METER_POLL_S seconds (0 = off) through the configure read hook
// (`zhac_adapter_register_configure_ex`); the replies decode like reports.
// The platform lists its devices through this hook: fill `out` for the
// index-th pool entry and return true, false past the end. A pool entry that
// must not be polled (removed, no model yet) is returned with ieee 0.
// The same walk drives availability: a device that stays awake (a router not
// on battery, or single-phase mains: z2m's "active" devices) and is quiet for
// CONFIG_ZHAC_PING_S seconds gets a genBasic zclVersion read on `ping_ep`, as
// zigbee2mqtt's availability does, and every device gets offline verdicts
// (see src/meter_poll.hpp).
typedef struct {
    uint64_t ieee;
    uint16_t nwk;
    uint8_t  power_source;           // ZCL Basic 0x0007 as stored; 0 = unknown
    char     model_id[34];
    char     manufacturer_name[34];
    uint8_t  ping_ep;                // endpoint pings go to; 0 = endpoint 1
    uint8_t  logical_type;           // node descriptor: 1 router, 2 end device, 0 unknown
} zhac_poll_device_t;
typedef bool (*zhac_poll_device_fn_t)(uint16_t index, zhac_poll_device_t* out);
void zhac_adapter_register_poll_source(zhac_poll_device_fn_t fn);

// Called (on the RX path, keep it short) when a frame ends a silence of at
// least CONFIG_ZHAC_PING_S -- in practice the answer to a ping, which changes
// no state -- or brings an offline device back. The platform tells its
// listeners the device's last_seen moved, as zigbee2mqtt publishes last_seen
// for such frames.
typedef void (*zhac_seen_fn_t)(uint64_t ieee);
void zhac_adapter_register_seen(zhac_seen_fn_t fn);

// Called (from the adapter's poll task) when a device goes offline: one that
// stays awake has sent nothing for an hour and left its last ping unanswered,
// one that sleeps (never pinged) has sent nothing for 48 hours. Once per
// silence; the frame that ends it calls the seen callback above (research
// 2026-11-18 B7; the hour and the 48 hours: owner, 2026-11-27).
void zhac_adapter_register_offline(zhac_seen_fn_t fn);
// That device is offline now. Takes the meter lock, a leaf (nothing else is
// locked under it), so a caller may hold the device pool lock.
bool zhac_adapter_device_offline(uint64_t ieee);

// The backend could not deliver a frame to `ieee`, and nobody answered the
// address lookup that followed (research 2026-11-18 B1): as an unanswered
// ping, offline at the first ping tick once it has been silent for an hour.
// Pinged (mains) devices only; safe to call from the radio task (a short wait,
// a miss only delays the verdict).
void zhac_adapter_unreachable(uint64_t ieee);

// The device sent something that never reaches zhac_adapter_try_decode, a
// Device Announce (a light switched back on at the wall): like any frame from
// it, it answers the availability ping and brings an offline device back
// through the seen callback, as zigbee2mqtt counts an announce. From the radio
// task, with no pool lock held.
void zhac_adapter_heard(uint64_t ieee);

// A device the hub has identified sent a Device Announce (z2m onEvent
// "deviceAnnounce"): its definition's on_event gets EventId::Announce with the
// send hooks set, and sends what z2m sends then (a DAEWOO keypad's hub mode, a
// Salus thermostat's time). Called from the radio task, after
// zhac_adapter_heard; `nwk` is the address the announce carried.
void zhac_adapter_announced(uint64_t ieee, uint16_t nwk, const char* model_id,
                            const char* manufacturer_name);

// Does the device's definition answer the device's own Read Attributes on
// `cluster_id` (z2m customReadResponse: SWV-ZF2's genTime)? The backend then
// sends no generic answer of its own.
bool zhac_adapter_answers_read(uint64_t ieee, const char* model_id,
                               const char* manufacturer_name, uint16_t cluster_id);
// (False while the hub clock is unset: the generic answer goes out then.)

// A frame the backend's retry filter caught (the device repeated a
// cluster-specific command with the same TSN because the hub's answer was
// lost). herdsman hands every frame to the converters and z2m answers each
// (Salus syncRequest, DAEWOO WKE502Z arm ACK, Tuya time requests): the
// definition runs again for its replies only; the frame's state was published
// the first time. Same arguments as zhac_adapter_try_decode; radio task.
void zhac_adapter_replay(uint64_t ieee, const char* model_id, const char* manufacturer_name,
                         uint16_t group_id, uint16_t cluster_id, uint8_t src_endpoint,
                         uint8_t linkquality, const uint8_t* zcl, size_t zcl_len);

// The coordinator's answer to a device's genTime Read Attributes, as herdsman
// gives it (every genTime attribute from the hub clock and time zone, DST
// included; all UNSUPPORTED until SNTP sets the clock), into out[0..cap).
// Returns its length, 0 when `zcl` is not a profile-wide Read Attributes.
size_t zhac_adapter_gen_time_read_rsp(const uint8_t* zcl, size_t len, uint8_t* out, size_t cap);

// Tell the adapter the (ieee, nwk) tuple for the frame it's about to
// decode. The radio bridge calls this once per inbound APS frame
// before invoking `zhac_adapter_try_decode`. Required so fz
// converters that emit a response (Tuya MCU sync time, Zosung IR
// runtime) can hand the cluster_id + cmd_id + payload to the existing
// configure_cmd hook with a valid destination. No-op when paired with
// `zhac_adapter_try_decode` of an unrelated ieee.
void zhac_adapter_set_runtime_addr(uint64_t ieee, uint16_t nwk);

// ── Shadow bridge ────────────────────────────────────────────────────
//
// After a successful decode the adapter invokes this hook once per
// key/value in the output payload, then once with ZHAC_SHADOW_KIND_REPORT_END
// (key null, value fields unused). The keys before an end are one report,
// which the platform hands the shadow in one call, so the shadow's consumers
// see one report (ZclAttrEvent.more) instead of one per key (review
// 2026-11-19 P3 #1). Platform code (zigbee_mgr) resolves the string key
// verbatim into a ZclAttribute, and feeds it into device_shadow_process.
//
// value_kind encoding mirrors zhc::ValueType — adapter users don't need
// to pull in the C++ enum; values are: 1=Bool, 2=Uint, 3=Int, 4=Float,
// 5=StringRef. Unused numeric fields are set to 0; str_val is null when
// not applicable. ZHAC_SHADOW_KIND_REMOVE asks to forget `key` instead (a
// raw `dp_<id>` the definition now decodes); the value fields are unused.
#define ZHAC_SHADOW_KIND_REMOVE 0xFF
#define ZHAC_SHADOW_KIND_REPORT_END 0xFE
typedef void (*zhac_shadow_update_fn_t)(uint64_t ieee,
                                          const char* key,
                                          uint8_t value_kind,
                                          int64_t int_val,
                                          uint64_t uint_val,
                                          float float_val,
                                          bool bool_val,
                                          const char* str_val);

void zhac_adapter_register_shadow(zhac_shadow_update_fn_t fn);

// The text the platform keeps for `key` on a device (its shadow, restored at
// boot), copied NUL-terminated into out[0..cap); false when it keeps none or
// the text does not fit. The decoder asks for a setting that changes how a
// measurement reads (a Fahrenheit display unit, the floor sensor in control,
// a meter's interface mode) while the device has not reported it since boot,
// as z2m reads its persisted state. Called inside the decode on the RX path:
// no allocation, no lock beyond a leaf one.
typedef bool (*zhac_state_text_fn_t)(uint64_t ieee, const char* key, char* out, size_t cap);
void zhac_adapter_register_state_text(zhac_state_text_fn_t fn);

// The attribute values the library keeps for a device across a restart (embedded-zhc attr_store.hpp: a meter's
// multiplier / divisor pairs, which z2m keeps in its database), as one blob per device the platform keeps in flash.
// load: the device's blob into out[0..cap), its length; 0 when none is kept, -1 when flash could not be read (asked
// again later). Called on the decode path the first time after boot a device's values are needed (a flash read).
// save: replace it; len 0 = drop it; false when flash refused it (the adapter tries again at its next tick).
// Called on the adapter's wake task, once per device whose values changed (at its configure) or that was removed
// -- never on the decode path.
typedef int (*zhac_attr_blob_load_fn_t)(uint64_t ieee, uint8_t* out, size_t cap);
typedef bool (*zhac_attr_blob_save_fn_t)(uint64_t ieee, const uint8_t* blob, size_t len);
void zhac_adapter_register_attr_blob(zhac_attr_blob_load_fn_t load, zhac_attr_blob_save_fn_t save);

// ── Configure hooks ──────────────────────────────────────────────────
//
// Called by `zhc::run_configure(def, ctx)` at device join. Platforms
// register ZDO_BIND + configureReporting transports; the zhc runtime
// walks `def.bindings[]` / `def.reports[]` and fires these callbacks
// per entry. Both are nullable — run_configure is a no-op if unset.
typedef bool (*zhac_configure_bind_fn_t)(uint64_t ieee,
                                           uint8_t  endpoint,
                                           uint16_t cluster_id);
typedef bool (*zhac_configure_report_fn_t)(uint64_t ieee,
                                             uint8_t  endpoint,
                                             uint16_t cluster_id,
                                             uint16_t attr_id,
                                             uint8_t  attr_type,
                                             uint16_t min_interval,
                                             uint16_t max_interval,
                                             uint32_t reportable_change,
                                             uint16_t manufacturer_code);

void zhac_adapter_register_configure(zhac_configure_bind_fn_t   bind,
                                       zhac_configure_report_fn_t report);
// A bind to the hub's endpoint `dst_endpoint` instead of its default one: a definition's bind_dst_endpoint (Schneider
// EER53000: 11, as z2m). Without it such a definition binds through the hook above (W6-H4 fix 1).
typedef bool (*zhac_configure_bind_to_fn_t)(uint64_t ieee, uint8_t endpoint, uint16_t cluster_id,
                                              uint8_t dst_endpoint);
void zhac_adapter_register_configure_bind_to(zhac_configure_bind_to_fn_t bind_to);

// The endpoints of node `ieee` whose simple descriptor lists `cluster_id` as
// an input (server) cluster, in descriptor order, into out[0..cap); returns
// how many, or -1 when it finds none and the node's simple descriptors are
// not all known (an unknown node, or an interview whose Simple_Desc failed).
// A definition's bind or report row with endpoint 0 goes to each of them, as
// z2m configures every endpoint it finds with the cluster
// (getEndpointsWithCluster(device, cluster, "input")). With none the row
// fails like any other and logs why; for -1 the device needs a re-interview.
typedef int (*zhac_node_endpoints_fn_t)(uint64_t ieee, uint16_t cluster_id,
                                        uint8_t* out, size_t cap);
void zhac_adapter_register_node_endpoints(zhac_node_endpoints_fn_t fn);

// Puts node `ieee`'s clusters back into the cluster fallback, zhac_adapter_register_endpoint per endpoint, from the
// simple descriptors its interview stored. The fallback gets them from the interview, which does not run again after
// a reboot, and keeps 16 devices; a registry definition's supplement (its exposes, the frames it decodes, its binds)
// is built from them. Called when the fallback holds nothing for the device (round 2026-12-07 C8 fix round 1, I1).
typedef void (*zhac_node_refill_fn_t)(uint64_t ieee);
void zhac_adapter_register_node_refill(zhac_node_refill_fn_t fn);

// Look up a device's ZHC definition by (model_id, manufacturer_name)
// and copy the friendly vendor + model labels into the supplied
// buffers. Returns true when a def was found. On false the buffers
// are left untouched so callers can emit empty strings.
//
// The device list uses it to show "Miboxer / FUT089Z"
// in the web UI instead of "TS1002 / _TZ3000_xwh1e22x".
//
// `ieee` (the device these labels are for; 0 = none) lets the lookup carry the device's kept Basic
// applicationVersion, as the dispatch, configure and exposes do (resolve_definition): a definition whose
// fingerprint names a version (TLSR82xx 2 button remote, ZXB3-125, HOBEIAN ZG-101Z/D) is the one that decodes
// the device, so it is the one whose vendor / model the lists show. Without `ieee`, or without a kept
// version, the lookup has no version, as before.
bool zhac_adapter_resolve_labels(const char* model_id,
                                   const char* manufacturer_name,
                                   char* vendor_out, size_t vendor_cap,
                                   char* model_out,  size_t model_cap,
                                   uint64_t ieee
#ifdef __cplusplus
                                   = 0
#endif
                                   );

// Build a JSON array of the matching device's `exposes` into `buf`
// (e.g. `[{"name":"state","type":"binary","access":3}, …]`). Returns
// bytes written (excluding NUL) or 0 on miss / overflow. The
// `access` bitmask follows the z2m convention: bit0 = STATE
// (publishes reports), bit1 = SET (writable), bit2 = GET (explicit
// read supported). Consumers use it to render read-only labels vs.
// editable controls without a hardcoded allowlist.
// `ieee` enables the cluster-based fallback for devices with no
// library definition — pass 0 to force registry-only. The returned
// JSON shape is identical in both cases so UI code stays simple.
size_t zhac_adapter_build_exposes_json(uint64_t ieee,
                                         const char* model_id,
                                         const char* manufacturer_name,
                                         char* buf, size_t cap);

// The same list whole, whatever its size: a NUL-terminated PSRAM buffer sized
// to it (the caller frees it with heap_caps_free), its length in *len (len may
// be null). Null (and *len 0) when memory runs out or the list passes
// ZHAC_EXPOSES_JSON_MAX, a safety limit far above any definition (logged; the
// largest, 8 KB, in test/host/test_exposes_size.cpp). Every consumer of a
// device's exposes takes it from here: a fixed buffer dropped a list that did
// not fit, and the device showed no exposes at all (round 2026-12-07 C4).
#define ZHAC_EXPOSES_JSON_MAX (64u * 1024u)
char* zhac_adapter_exposes_json(uint64_t ieee, const char* model_id,
                                const char* manufacturer_name, size_t* len);

// The device's on/off gangs: the state keys of its switchable channels, in expose order ("state"; with an
// endpoint map "state_<label>" for each one-word label, without one (a Tuya datapoint map) "state_l<N>";
// not state_all, a lamp or a buzzer). Writes up to `max` keys into `out` and returns how many, 0 = none.
// The same lookup as the exposes above (definition, supplement, Tuya datapoint synthesis); the hub's
// device timers and the UIs list these keys. ZHAC_ADAPTER_NO_MEMORY: the datapoint synthesis found no
// memory, so the list would lack its gangs (as the exposes above then give none: no list rather than the
// supplement's alone, which a reader would take as the device's whole; round 2026-12-07 C8 review R5).
#define ZHAC_ADAPTER_NO_MEMORY ((size_t)-1)
size_t zhac_adapter_onoff_gangs(uint64_t ieee, const char* model_id, const char* manufacturer_name,
                                char (*out)[ATTR_KEY_MAX], size_t max);

// A device on the hub itself (the Hub I/O pins) has no definition: this hook
// writes its exposes array. It returns 0 for every other ieee, and the lookup
// above runs as before.
typedef size_t (*zhac_local_exposes_fn)(uint64_t ieee, char* buf, size_t cap);
void zhac_adapter_set_local_exposes_fn(zhac_local_exposes_fn fn);

// Drop the per-ieee cached ZHC definition pointer. Call after anything
// that could change the device's (model_id, manufacturer_name) tuple —
// late-identity fill, rename, rejoin with a different interview
// outcome — and when a device is removed from the pool so its slot
// doesn't serve a stale def to the next joiner.
// The device's Basic applicationVersion (0x0001, 0-255) as the interview read it: kept with the device's values in
// flash and used to match its definition, as z2m's fingerprint applicationVersion (HOBEIAN ZG-101Z vs ZG-101ZD).
// Anything else is ignored; a new value drops the device's cached definition.
void zhac_adapter_set_app_version(uint64_t ieee, int app_version);
// The kept applicationVersion, -1 when the hub has none: the interview reads Basic again for a known device then.
int zhac_adapter_app_version(uint64_t ieee);
void zhac_adapter_invalidate_def_cache(uint64_t ieee);

// ── Declarative configure-step hooks (v2) ────────────────────────────
//
// Platforms that support `def.config_steps[]` register these three
// additional transports. Null pointers leave the respective step ops
// as no-ops / auto-fail (Read, Cmd) or silent skips (Wait). Callers
// use the `ieee` to resolve the in-flight device in their own
// bookkeeping if needed; nwk is supplied for convenience since Z-Stack
// AF_DATA_REQUEST takes a short address.
//
// The cmd transport is also the reply path (embedded-zhc ConfigureCmdFn): a
// converter answering the device (a z2m commandResponse / readResponse, an
// ACK) calls it from the decode, on the radio task, so it must not block there.
// `flags` = zhc kStepFlag* bits: 0x01 disable default response, 0x08 server to
// client, 0x10 send with `tsn` (the answered frame's) instead of the next TSN,
// 0x20 profile-wide (foundation) command, ZHAC_CMD_FLAG_SRC_EP11 send from the
// hub's endpoint 11 (else 1). `manu` 0 = no manufacturer code.
#define ZHAC_CMD_FLAG_SRC_EP11 0x80   // zhc::kStepFlagSrcEndpoint11 (static_assert-ed in zhc_adapter.cpp)
typedef bool (*zhac_configure_cmd_fn_t)(uint64_t ieee, uint16_t nwk,
                                          uint8_t  endpoint,
                                          uint16_t cluster_id,
                                          uint8_t  cmd_id,
                                          const uint8_t* payload,
                                          uint8_t  payload_len,
                                          uint8_t  flags,
                                          uint16_t manu,
                                          uint8_t  tsn);

typedef bool (*zhac_configure_read_fn_t)(uint64_t ieee, uint16_t nwk,
                                           uint8_t  endpoint,
                                           uint16_t cluster_id,
                                           const uint8_t* attr_ids_le,
                                           uint8_t  attr_id_count,
                                           uint16_t manu_code);

typedef void (*zhac_configure_sleep_fn_t)(uint16_t wait_ms);

void zhac_adapter_register_configure_ex(zhac_configure_cmd_fn_t   cmd,
                                          zhac_configure_read_fn_t  read,
                                          zhac_configure_sleep_fn_t sleep);

// Platform hook for ZCL Write Attributes issued during configure
// (`ConfigStepOp::Write`). Single attribute per call. `val` points at
// the on-wire attribute payload encoded LE per `type` (the ZCL data-
// type byte); `len` is its byte count. `manu` 0 = profile-wide; non-zero
// = manufacturer-specific frame. Returns false on transport failure.
// Registered through its OWN setter (separate from
// `zhac_adapter_register_configure_ex`) so adding write support doesn't
// change that function's signature and break its existing caller.
typedef bool (*zhac_configure_write_fn_t)(uint64_t ieee, uint16_t nwk,
                                           uint8_t  endpoint,
                                           uint16_t cluster_id,
                                           uint16_t attr_id,
                                           uint8_t  attr_type,
                                           const uint8_t* val,
                                           uint8_t  len,
                                           uint16_t manu_code);

void zhac_adapter_register_configure_write(zhac_configure_write_fn_t write);

// Fire `run_configure` for a device that has just joined. `ieee`
// resolves to a PreparedDefinition via the same lookup path as
// `zhac_adapter_try_decode`. Returns true if every bind + report
// accepted. Callers typically invoke this after the interview
// completes and the model/manu is known.
bool zhac_adapter_configure(uint64_t ieee, uint16_t nwk,
                              const char* model_id,
                              const char* manufacturer_name);

// `transition_ds` of the write-path wrappers: the command's `transition` in
// tenths of a second (a light's fade), or ZHAC_TRANSITION_UNSET for none.
// Same value as zhc::kTransitionUnset. A converter that has no use for it
// ignores it; the frames of a light with none given are what they always were.
#define ZHAC_TRANSITION_UNSET 0xFFFF

// The write path: one set message, several keys of one device (z2m's
// {"gradient": ..., "gradient_style": ...}; a single key is a message of one).
// `model_id` / `manufacturer_name` resolve the PreparedDefinition just like
// the decode path. Each key goes through its converter as embedded-zhc's sender
// contract asks (src/tz_send.hpp, round 2026-12-07 W6): in z2m's order (state
// first, last when "OFF"); a converter sees the keys for its endpoint and may
// carry a sibling in its own frame (that sibling sends nothing itself:
// ZHAC_SET_CARRIED); the extra frames a converter asks for go before / after
// its main frame, from the caller's task. A converter may ask for attribute
// reads after its command (a light's level after a move stops; Hue's effect,
// manufacturer-specific): the adapter queues them and the wake task sends
// them, one read frame per cluster. A converter that takes the value and writes
// no frame is a state-only write (round 2026-12-07 C10, z2m settings kept in
// the device's state and sent nowhere): ZHAC_SET_KEPT, nothing on air, held or
// read back; device_cmd keeps the value as a confirmed state change.
//
// Values: ZHAC_VAL_UINT / INT (a whole number; negative = INT), FLOAT (a
// decimal: a 21.5 °C setpoint reaches the converter as a float, which scales
// it itself; one that takes only integers refuses it -- nobody truncates),
// BOOL, STR (an enum option, text, or an object's JSON text).
//
// Definition polls (z2m m.poll, C10): config steps flagged 0x40
// (zhac_meter::kStepFlagPoll, src/meter_poll.hpp) -- a Read, or a Callback with
// the configure hooks -- run every `wait_ms` seconds (0 = 60) for a device that
// stays awake, not at configure. The meter tick runs them.
#define ZHAC_SET_MAX_KEYS 16
typedef enum { ZHAC_VAL_BOOL = 0, ZHAC_VAL_UINT, ZHAC_VAL_INT, ZHAC_VAL_FLOAT, ZHAC_VAL_STR } zhac_val_kind_t;
typedef struct {
    const char* key;   // as the user named it (an endpoint label suffix included)
    uint8_t     kind;  // zhac_val_kind_t
    bool        b;
    uint64_t    u;
    int64_t     i;
    double      f;
    const char* s;
} zhac_set_item_t;
typedef enum {
    ZHAC_SET_FAILED = 0,  // no converter took it, it refused the value, or the radio refused the frame
    ZHAC_SET_SENT,        // its frame went out
    ZHAC_SET_KEPT,        // state-only: taken, nothing sent
    ZHAC_SET_CARRIED,     // another key's frame carried it (sent with that frame)
    ZHAC_SET_IGNORED,     // void in this message, nothing sent or to mirror (a brightness with state OFF, as z2m)
    ZHAC_SET_NO_MEMORY,   // the hub had no memory for the message: nothing sent
    // An RPC (a converter with its own APS profile, Shelly Gen4: several frames, each answered before the next) waits
    // for the adapter's RPC task: nothing to mirror now; the task reports through the RPC-done hook (W6-B fix round 3).
    ZHAC_SET_QUEUED,
    ZHAC_SET_BUSY,        // an RPC, and that queue full (4 waiting): nothing sent, try again
} zhac_set_status_t;
typedef struct {
    uint8_t status;      // zhac_set_status_t
    // A colour-temperature command went out for this key (color_temp, or carried by another key's frame): the
    // mireds the light now holds (the library's conversion: rounded, a text pick such as "warm" or "2700K"
    // resolved, clamped to the light's range). -1 otherwise. device_cmd mirrors it, so the shadow holds what the
    // light got, and the kept mode survives a hub restart.
    int32_t ct_mireds;
    // A brightness / brightness_percent that went (its own frame, or carried by state's): the level the light was
    // sent and z2m publishes as `brightness` (light_onoff_brightness), read from the genLevelCtrl moveToLevel(WithOnOff)
    // frame; for another frame (a Tuya dimmer) with state ON, derived (0 -> 1, 255 -> 254, a percent mapped). -1
    // otherwise. device_cmd mirrors it under `brightness` (with the key's endpoint suffix) in place of the value.
    int32_t level;
} zhac_set_outcome_t;
// out[0..n) gets each key's outcome. n 0 or above ZHAC_SET_MAX_KEYS: all failed, nothing sent.
void zhac_adapter_send_message(uint64_t ieee,
                               const char* model_id,
                               const char* manufacturer_name,
                               uint16_t nwk_addr, uint8_t dst_endpoint,
                               const zhac_set_item_t* items, size_t n,
                               uint16_t transition_ds,
                               zhac_set_outcome_t* out);

// A queued RPC key (ZHAC_SET_QUEUED) is done, on the adapter's RPC task: `ok` when the device answered every frame
// with success (then its state may be mirrored), false when it refused one or said nothing within 5 s (nothing to
// mirror; the adapter has logged it). `item` (key, value) is the caller's, valid for the call. One hook (device_cmd).
typedef void (*zhac_rpc_done_fn_t)(uint64_t ieee, const zhac_set_item_t* item, bool ok);
void zhac_adapter_register_rpc_done(zhac_rpc_done_fn_t fn);

// After a colour write (color_hex, color, color_xy, color_hs, color_x / color_y,
// hue, saturation): the light's colour as the hub will publish it, from the
// shared converter's colour memory, which the write has just updated. `hex`
// (8 bytes) gets "#rrggbb", or "" when no whole colour is known; `*mode`
// "xy" / "hs" / "color_temp", or NULL. False (hex "", mode NULL) when the
// definition does not take colour through that converter (kTzColor).
// device_cmd mirrors both into the shadow.
bool zhac_adapter_color_state(uint64_t ieee,
                              const char* model_id,
                              const char* manufacturer_name,
                              char* hex, const char** mode);

// True when the device's definition exposes `key` with a state (z2m STATE or
// STATE_SET): the value is shown as the device's state, not as a write-only
// command. device_cmd lets a text write create such a key in the shadow.
bool zhac_adapter_key_is_state(uint64_t ieee,
                               const char* model_id,
                               const char* manufacturer_name,
                               const char* key);

// The type of the device's expose for `key`: a row of its exposes list (definition, Tuya datapoint synthesis,
// supplement; the cluster fallback for a device without a definition). ZHAC_EXPOSE_NONE when it has none. A rule's
// on/off word is 1/0 for a binary key (and a key without an expose), but stays the word for an enum or a text key:
// `system_mode off` as 0 is an enum index (auto on one thermostat). The numbers are zhc::ExposeType's.
#define ZHAC_EXPOSE_NONE    (-1)
#define ZHAC_EXPOSE_NUMERIC 0
#define ZHAC_EXPOSE_ENUM    1
#define ZHAC_EXPOSE_BINARY  2
#define ZHAC_EXPOSE_STRING  3
int zhac_adapter_key_expose_type(uint64_t ieee,
                                 const char* model_id,
                                 const char* manufacturer_name,
                                 const char* key);

// Whether a value the hub holds as `key` can still come from this device: false when its definition gave the key up
// (`state` on a Moes BHT-002, now `system_mode`), so Re-interview may forget it. True when in doubt: no definition, or
// one with neither a list nor a datapoint map.
bool zhac_adapter_key_known(uint64_t ieee,
                            const char* model_id,
                            const char* manufacturer_name,
                            const char* key);

#ifdef __cplusplus
}  // extern "C"
#endif
