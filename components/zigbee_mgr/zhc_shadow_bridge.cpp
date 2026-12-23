// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// Bridge between zhc_adapter's decode output and device_shadow. Called
// once per emitted key/value from the ZHC library; packs a ZclAttribute
// with the string key + value and hands it to device_shadow_process so
// the existing debounce/throttle/NVS pipeline applies.
//
// String keys are copied verbatim from ZHC's exposes (no translation
// table). The legacy attr_keys integer-ID namespace has been retired.

#include "zhc_adapter.h"
#include "device_shadow.h"
#include "zap_store.h"
#include "zigbee_interview_utils.h"   // zigbee_copy_text
#include "zigbee_mgr.h"
#include "zigbee_pool.h"
#include "event_bus.h"

#include "esp_attr.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_namespaces.h"   // zap_nvs::ZHC_ATTR
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

static const char* TAG = "zhc_shadow";

namespace {
// zhc::ValueType: 0=None,1=Bool,2=Uint,3=Int,4=Float,5=StringRef
constexpr uint8_t kValueKindBool   = 1;
constexpr uint8_t kValueKindUint   = 2;
constexpr uint8_t kValueKindInt    = 3;
constexpr uint8_t kValueKindFloat  = 4;
constexpr uint8_t kValueKindString = 5;

// Mirror a decoded `battery` percentage into ZapDevice::battery_pct.
//
// That field is read by hap_json (`bat_pct`, the device list the SPA renders)
// and by both firmwares' ws_bridge — and was written by NOTHING, on any core.
// Every device reported 0% battery forever while the real value sat one layer
// away in the shadow as the `battery` key. It is mirrored here rather than in a
// firmware because this is the one place every core's decode output passes
// through.
//
// Scaling matters: a float arrives already multiplied by 100 (see the
// kValueKindFloat case), so a device reporting 87.5% lands as 8750 and would
// otherwise be stored as a nonsense percentage.
//
// Written only on change. Battery moves in single-percent steps over days, but
// a chatty sensor re-reports the SAME value every few seconds — persisting each
// one would turn a cosmetic field into a steady NVS write stream.
//
// Not inlined (review ZR-04): its ZapDevice copy then sits on the stack only
// while it runs, after the shadow call, not under the whole decode -> shadow ->
// event bus -> log chain that runs inside the radio stack's callback.
__attribute__((noinline)) void mirror_battery_pct(uint64_t ieee, const ZclAttribute& attr) {
    if (attr.val_type != VAL_INT && attr.val_type != VAL_FLOAT) return;

    int32_t pct = attr.int_val;
    if (attr.val_type == VAL_FLOAT) pct /= 100;   // stored as value × 100
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    struct Ctx { uint16_t pct; bool changed; ZapDevice snap; } ctx{
        static_cast<uint16_t>(pct), false, {} };

    zigbee_pool_with_device(ieee, [](ZapDevice* d, void* c) {
        auto* x = static_cast<Ctx*>(c);
        if (d->battery_pct == x->pct) return;     // no change, no write
        d->battery_pct = x->pct;
        x->changed     = true;
        x->snap        = *d;
    }, &ctx);

    // Persist OUTSIDE the visitor: zap_store_mark_dirty can write flash
    // synchronously when the dirty table is full, and that must never run
    // under the pool mutex.
    if (ctx.changed) zap_store_mark_dirty(&ctx.snap, ZAP_PERSIST_LOW);
}

// One decoded report's keys, handed to the shadow in one call at the report's
// end (ZHAC_SHADOW_KIND_REPORT_END), so the shadow publishes them as one report
// (ZclAttrEvent.more) and mqtt_glue sends the device's full state once per
// report, not once per value (review 2026-11-19 P3 #1). Only the radio task
// decodes, so one buffer serves; a key for another device, a removal or a full
// buffer first hands over what is held. PSRAM, like the shadow's own staging:
// 32 x 152 B is too much for the radio task's stack (ZR-04). A report has at
// most ZHC_FIXED_PAYLOAD_CAP (32 since W6-T1) keys: one report fits.
namespace {
constexpr uint8_t kReportMax = 32;
struct PendingReport { uint64_t ieee; uint8_t count; ZclAttribute attrs[kReportMax]; };
EXT_RAM_BSS_ATTR PendingReport s_report;
// A decoded text made JSON-safe, up to ZHAC_TEXT_MAX - 1 bytes (C10): radio task only, like s_report.
EXT_RAM_BSS_ATTR char s_text[ZHAC_TEXT_MAX];

void hand_over_report() {
    if (s_report.count == 0) return;
    const uint8_t n = s_report.count;
    s_report.count = 0;
    device_shadow_process_ieee(s_report.ieee, s_report.attrs, n);
}
}  // namespace

// The definition's reset for `key`, before the shadow arms it: a sensor that reports motion but never "no motion"
// (z2m option occupancy_timeout; a channel's too, occupancy_left, occupancy_2: the shadow's TTL clears each), one that
// reports vibration but never its end (z2m vibration_timeout), and a legacy Tuya curtain motor's `running`, false 3 s
// after its last movement report (z2m legacy.fz.tuya_cover; W6-H4), which only a definition that has one sets: a
// vibration sensor keeps its own.
static void set_reset_default(uint64_t ieee, const char* key, const char* model, const char* manuf) {
    if (zcl_attr_key_channel(key, "occupancy") >= 0) {
        device_shadow_set_occupancy_default(ieee, zhac_adapter_occupancy_timeout_default(model, manuf));
    } else if (std::strcmp(key, "vibration") == 0) {
        device_shadow_set_vibration_default(ieee, zhac_adapter_vibration_timeout_default(model, manuf));
    } else if (std::strcmp(key, "running") == 0) {
        if (const uint16_t s = zhac_adapter_running_reset_default(model, manuf))
            device_shadow_set_reset_default(ieee, "running", s);
    }
}

extern "C" void zhc_shadow_update_cb(uint64_t ieee,
                                      const char* key,
                                      uint8_t value_kind,
                                      int64_t int_val,
                                      uint64_t uint_val,
                                      float float_val,
                                      bool bool_val,
                                      const char* str_val) {
    if (value_kind == ZHAC_SHADOW_KIND_REPORT_END) {
        hand_over_report();
        return;
    }
    if (!key) return;

    // A raw `dp_<id>` the definition now decodes: forget the saved value.
    if (value_kind == ZHAC_SHADOW_KIND_REMOVE) {
        hand_over_report();   // the keys before it first, in order
        device_shadow_remove_attr(ieee, key);
        return;
    }

    // F6/F35 (FINDINGS.md): pool_find_by_ieee returns a raw pointer whose
    // array slot a concurrent swap-with-last pool_remove can relocate, so
    // copy under the lock. Only what is needed (review ZR-04: this runs on
    // the radio task's stack): the identity, for the occupancy / vibration defaults; the
    // shadow takes the IEEE.
    struct Ident { char model[sizeof(ZapDevice::model_id)]; char manuf[sizeof(ZapDevice::manufacturer_name)]; };
    Ident id;
    const bool found = zigbee_pool_with_device(ieee, [](ZapDevice* d, void* c) {
        auto* x = static_cast<Ident*>(c);
        memcpy(x->model, d->model_id, sizeof(x->model));
        memcpy(x->manuf, d->manufacturer_name, sizeof(x->manuf));
    }, &id);
    if (!found) {
        ESP_LOGD(TAG, "no device for ieee=0x%016llx",
                 static_cast<unsigned long long>(ieee));
        return;
    }

    ZclAttribute attr{};
    strncpy(attr.key, key, ATTR_KEY_MAX - 1);
    attr.key[ATTR_KEY_MAX - 1] = '\0';
    attr.cluster = 0;
    attr.attr_id = 0;

    switch (value_kind) {
        case kValueKindBool:
            attr.val_type = VAL_BOOL;
            attr.int_val  = bool_val ? 1 : 0;
            break;
        case kValueKindUint:
            attr.val_type = VAL_INT;
            attr.int_val  = static_cast<int32_t>(uint_val);
            break;
        case kValueKindInt:
            attr.val_type = VAL_INT;
            attr.int_val  = static_cast<int32_t>(int_val);
            break;
        case kValueKindFloat:
            // Store value × 100 (2-dp fixed point) tagged VAL_FLOAT: the JSON
            // encoders unscale it (÷100) for display, while rules/Lua compare the
            // raw ×100 integer. Previously tagged VAL_INT, which made a scaled
            // float indistinguishable from a genuine integer — the encoders then
            // guessed by key name (a hardcoded float-key list), so an integer
            // humidity got wrongly ÷100 (→0.49) on the live path while a float
            // temperature showed un-unscaled (×100 → 2900) on the snapshot path.
            // Rounded, not truncated: 20.05f is 20.0499…, which was stored as 2004.
            attr.val_type = VAL_FLOAT;
            attr.int_val  = static_cast<int32_t>(lroundf(float_val * 100.0f));
            break;
        case kValueKindString: {
            if (!str_val) return;
            attr.val_type = VAL_STR;
            // Up to ZHAC_TEXT_MAX - 1 bytes (a zone list, a schedule as JSON text): a longer one is not kept,
            // never cut (a cut composite is garbage). Past a slot it goes to the shadow's long-text table and the
            // slot gets its marker (device_shadow_text_put). Often radio bytes (a keypad's action_code): made
            // JSON-safe first (ZR-03). A leading kZclJsonMark says the text is JSON: stripped here (copy_text would
            // make it '?'), kept as JSON (C10 fix round 1).
            const bool  json = str_val[0] == kZclJsonMark;
            const char* body = str_val + (json ? 1 : 0);
            const size_t n = strnlen(body, ZHAC_TEXT_MAX);
            if (n >= ZHAC_TEXT_MAX) {
                ESP_LOGW(TAG, "0x%016llx %s: text of %u+ bytes not kept", static_cast<unsigned long long>(ieee), key,
                         static_cast<unsigned>(ZHAC_TEXT_MAX));
                return;
            }
            const size_t len = zigbee_copy_text(s_text, sizeof(s_text), reinterpret_cast<const uint8_t*>(body), n);
            if (!device_shadow_text_put(ieee, attr.key, s_text, len, attr.str_val, json)) return;
            break;
        }
        default:
            return;   // None / BytesRef / ObjectRef — not shadowable
    }

    // Passed with every such report: the lookup is memoized, and a late identity (zigbee_identity) changes the def.
    set_reset_default(ieee, attr.key, id.model, id.manuf);
    if (s_report.count != 0 && (s_report.ieee != ieee || s_report.count == kReportMax)) hand_over_report();
    s_report.ieee = ieee;
    s_report.attrs[s_report.count++] = attr;
    if (std::strcmp(attr.key, "battery") == 0) mirror_battery_pct(ieee, attr);
}

// The device list meter polling walks (zhac_adapter_register_poll_source).
// Lives here because this file is compiled on both radios (ZNP zigbee_mgr and
// zhac-wired-core's zigbee_mgr override) and already bridges pool <-> adapter.
bool zhc_poll_device_at(uint16_t index, zhac_poll_device_t* out) {
    zigbee_pool_lock();
    const bool more = index < pool_count();
    if (more) {
        const ZapDevice& d = pool_all()[index];
        if (!zap_dev_is_removed(&d) && d.model_id[0] && d.protocol == PROTO_ZIGBEE) {   // Hub I/O: nothing to ping
            out->ieee         = d.ieee_addr;
            out->nwk          = d.nwk_addr;
            out->power_source = d.power_source;
            out->logical_type = d.device_type;
            static_assert(sizeof(out->model_id) == sizeof(d.model_id));
            static_assert(sizeof(out->manufacturer_name) == sizeof(d.manufacturer_name));
            memcpy(out->model_id, d.model_id, sizeof(out->model_id));
            memcpy(out->manufacturer_name, d.manufacturer_name, sizeof(out->manufacturer_name));
            // ponytail: herdsman pings the first endpoint serving genBasic; the
            // pool cannot tell Basic (0x0000) from an empty cluster slot, so
            // take the first endpoint that is not Green Power (242). Basic sits
            // there on every device seen so far.
            out->ping_ep = 0;
            for (uint8_t e = 0; e < d.endpoint_count && e < sizeof(d.endpoints); ++e) {
                if (d.endpoints[e] && d.endpoints[e] != 242) { out->ping_ep = d.endpoints[e]; break; }
            }
        } else {
            out->ieee = 0;
        }
    }
    zigbee_pool_unlock();
    return more;
}

// The text the shadow keeps for `key` (zhac_adapter_register_state_text), read by
// the converters in two places:
//   * the decode, on the radio task: a setting it needs before the device
//     reports it again after a restart (security review 2026-11-03 F-04);
//   * the send path, on the task of whoever called device_cmd_set_attr*: a
//     light's fade reads the brightness and the on/off state it starts from.
// Either way device_shadow_get_attr takes only the shadow's leaf lock (s_mutex),
// and nothing that holds that lock calls out (no flash, no event bus, no
// callback), so no send or decode can be inside it: the wait is one entry's RAM
// work at most, and there is no allocation.
//
// A VAL_INT comes back as decimal text and a VAL_BOOL as "1" / "0" (the fade's
// numbers); a VAL_FLOAT, kept x100, as the number z2m keeps: "21.5", "16",
// "-0.05" (WT-A03E reads its kept preset temperatures back with strtod).
bool zhc_state_text(uint64_t ieee, const char* key, char* out, size_t cap) {
    ShadowAttr a{};
    if (!out || !device_shadow_get_attr(ieee, key, &a)) return false;
    if (a.val_type == VAL_INT || a.val_type == VAL_BOOL || a.val_type == VAL_FLOAT) {
        const int32_t v = a.val_type == VAL_BOOL ? (a.int_val != 0) : a.int_val;   // a.int_val is packed: copy it
        char num[16];                                                              // "-21474836.48" + NUL
        int len = snprintf(num, sizeof(num), "%ld", static_cast<long>(v));
        if (a.val_type == VAL_FLOAT) {   // whole part, then up to two decimals without trailing zeros
            const uint32_t m    = v < 0 ? 0u - static_cast<uint32_t>(v) : static_cast<uint32_t>(v);
            const unsigned frac = m % 100;
            len = snprintf(num, sizeof(num), "%s%lu", v < 0 ? "-" : "", static_cast<unsigned long>(m / 100));
            if (frac % 10) len += snprintf(num + len, sizeof(num) - len, ".%02u", frac);
            else if (frac) len += snprintf(num + len, sizeof(num) - len, ".%u", frac / 10);
        }
        if (static_cast<size_t>(len) >= cap) return false;   // never cut
        memcpy(out, num, static_cast<size_t>(len) + 1);
        return true;
    }
    if (a.val_type != VAL_STR) return false;
    // A long text whole (C10), copied under the shadow's leaf lock. Never cut: a prefix can name another setting.
    return device_shadow_text_copy(ieee, key, a.str_val, out, cap);
}

// A frame ended a long silence (zhac_adapter_register_seen): tell the
// subscribers, who push the device's new last_seen.
void zhc_device_seen(uint64_t ieee) {
    Event ev{};
    ev.type = EventType::DEVICE_SEEN;
    memcpy(ev.data, &ieee, sizeof(ieee));
    event_bus_publish(ev);
}

// A device was silent too long: an hour with its ping unanswered, or 48 h when it is not pinged
// (zhac_adapter_register_offline).
void zhc_device_offline(uint64_t ieee) {
    Event ev{};
    ev.type = EventType::DEVICE_OFFLINE;
    memcpy(ev.data, &ieee, sizeof(ieee));
    event_bus_publish(ev);
}

// The endpoints a node lists `cluster` on as an input cluster, from the simple
// descriptors the interview stored (zhac_adapter_register_node_endpoints): where
// a definition's bind / report row with endpoint 0 goes. -1 when none is found
// and the descriptors are not all known: an unknown node, or an endpoint that
// lists no cluster, in or out (both interviews go on past a failed Simple_Desc,
// so a sleepy device can be left without them; a re-interview reads them).
// ponytail: the pool keeps ZAP_CLUSTERS_PER_EP (12) input clusters an endpoint;
// a cluster past the 12th is not seen.
int zhc_node_endpoints(uint64_t ieee, uint16_t cluster, uint8_t* out, size_t cap) {
    int  n = 0;
    bool known = false;
    zigbee_pool_lock();
    if (const ZapDevice* d = pool_find_by_ieee(ieee)) {
        known = d->endpoint_count > 0;
        for (uint8_t e = 0; e < d->endpoint_count && e < sizeof(d->endpoints); ++e) {
            bool listed = false, described = false;
            for (uint8_t c = 0; c < ZAP_CLUSTERS_PER_EP; ++c) {
                listed    |= d->clusters[e][c] == cluster;
                described |= d->clusters[e][c] != 0 || d->clusters_out[e][c] != 0;
            }
            known = known && described;
            if (listed && static_cast<size_t>(n) < cap) out[n++] = d->endpoints[e];
        }
    }
    zigbee_pool_unlock();
    return (n == 0 && !known) ? -1 : n;
}

// The adapter's cluster fallback refilled from the descriptors the interview stored (zhac_adapter_register_node_refill):
// it gets them from the interview, which does not run again after a reboot, and a registry definition's supplement --
// exposes, decoding, binds -- is built from them. Endpoint by endpoint, as the interview registered them, with the
// pool unlocked while the adapter takes its own lock. A zero is an empty slot (and genBasic, which the fallback does
// not map); the profile and device ids are not stored, and the fallback builds nothing from them. An endpoint whose
// descriptor was never read (no cluster at all) the interview skipped, and so does this: the fallback keeps 4
// endpoints, and an empty one would push a real one out (review C8 R2). A removed device gets none (review N1).
void zhc_node_refill(uint64_t ieee) {
    for (uint8_t e = 0;; ++e) {
        uint8_t  ep = 0;
        uint16_t in[ZAP_CLUSTERS_PER_EP], out[ZAP_CLUSTERS_PER_EP];
        size_t   n_in = 0, n_out = 0;
        zigbee_pool_lock();
        const ZapDevice* d = pool_find_by_ieee(ieee);
        const bool more = d && !zap_dev_is_removed(d) && e < d->endpoint_count && e < sizeof(d->endpoints);
        if (more) {
            ep = d->endpoints[e];
            for (uint8_t c = 0; c < ZAP_CLUSTERS_PER_EP; ++c) {
                if (d->clusters[e][c]) in[n_in++] = d->clusters[e][c];
                if (d->clusters_out[e][c]) out[n_out++] = d->clusters_out[e][c];
            }
        }
        zigbee_pool_unlock();
        if (!more) return;
        if (n_in || n_out) zhac_adapter_register_endpoint(ieee, ep, 0, 0, in, n_in, out, n_out);
    }
}

// The values the adapter keeps for a device across a restart (zhac_adapter_register_attr_blob: a meter's
// multiplier / divisor pairs), one blob a device in NVS namespace zhc_attr on the device store's partition,
// keyed 'm' + its IEEE in base 36 (NVS keys are 15 characters at most; device_shadow's Q76). A blob is a few
// dozen bytes, read on the decode path once per device per boot and written by the adapter's wake task, once per
// meter after its configure.
void zhc_attr_key(char out[16], uint64_t ieee) {
    char tmp[16];
    int  n = 0;
    do {
        const unsigned d = static_cast<unsigned>(ieee % 36);
        tmp[n++] = static_cast<char>(d < 10 ? '0' + d : 'a' + d - 10);
        ieee /= 36;
    } while (ieee);
    int w = 0;
    out[w++] = 'm';
    while (n) out[w++] = tmp[--n];
    out[w] = '\0';
}

// The device's blob, its length; 0 when none is kept (no namespace or key yet), -1 when flash could not be read
// (the adapter asks again at the next use and writes nothing for the device meanwhile).
int zhc_attr_blob_load(uint64_t ieee, uint8_t* out, size_t cap) {
    nvs_handle_t h;
    esp_err_t e = nvs_open_from_partition(zap_store_data_part(), zap_nvs::ZHC_ATTR, NVS_READONLY, &h);
    if (e == ESP_ERR_NVS_NOT_FOUND) return 0;
    if (e != ESP_OK) return -1;
    char key[16];
    zhc_attr_key(key, ieee);
    size_t n = cap;
    e = nvs_get_blob(h, key, out, &n);
    nvs_close(h);
    if (e == ESP_ERR_NVS_NOT_FOUND) return 0;
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "0x%016llx: meter multiplier / divisor not readable (%s)", static_cast<unsigned long long>(ieee),
                 esp_err_to_name(e));
        return -1;
    }
    return static_cast<int>(n);
}

bool zhc_attr_blob_save(uint64_t ieee, const uint8_t* blob, size_t len) {
    nvs_handle_t h;
    esp_err_t e = nvs_open_from_partition(zap_store_data_part(), zap_nvs::ZHC_ATTR, NVS_READWRITE, &h);
    if (e == ESP_OK) {
        char key[16];
        zhc_attr_key(key, ieee);
        e = len ? nvs_set_blob(h, key, blob, len) : nvs_erase_key(h, key);
        if (e == ESP_OK) e = nvs_commit(h);
        nvs_close(h);
    }
    if (e == ESP_OK || (len == 0 && e == ESP_ERR_NVS_NOT_FOUND)) return true;   // nothing there to drop: done
    ESP_LOGW(TAG, "0x%016llx: meter multiplier / divisor not %s (%s)", static_cast<unsigned long long>(ieee),
             len ? "kept" : "dropped", esp_err_to_name(e));
    return false;
}

}  // namespace

void zhc_shadow_resume_timers() {
    zhac_poll_device_t d;
    for (uint16_t i = 0; zhc_poll_device_at(i, &d); ++i) {
        if (d.ieee == 0) continue;
        // Collected first: the visitor runs under the shadow's lock, and only these devices need a definition lookup.
        struct Has { bool occupancy, vibration, running; } has{};
        device_shadow_visit_attrs(d.ieee, [](const ShadowAttr& a, void* c) {
            auto* h = static_cast<Has*>(c);
            h->occupancy = h->occupancy || zcl_attr_key_channel(a.key, "occupancy") >= 0;
            h->vibration = h->vibration || std::strcmp(a.key, "vibration") == 0;
            h->running   = h->running || std::strcmp(a.key, "running") == 0;
        }, &has);
        if (has.occupancy) set_reset_default(d.ieee, "occupancy", d.model_id, d.manufacturer_name);
        if (has.vibration) set_reset_default(d.ieee, "vibration", d.model_id, d.manufacturer_name);
        if (has.running) set_reset_default(d.ieee, "running", d.model_id, d.manufacturer_name);
        if (has.occupancy || has.vibration || has.running) device_shadow_resume_timers(d.ieee);
    }
}

extern "C" void zhc_shadow_bridge_register(void) {
    zhac_adapter_register_attr_blob(&zhc_attr_blob_load, &zhc_attr_blob_save);
    zhac_adapter_register_node_endpoints(&zhc_node_endpoints);
    zhac_adapter_register_node_refill(&zhc_node_refill);
    zhac_adapter_register_shadow(&zhc_shadow_update_cb);
    zhac_adapter_register_state_text(&zhc_state_text);
    zhac_adapter_register_poll_source(&zhc_poll_device_at);
    zhac_adapter_register_seen(&zhc_device_seen);
    zhac_adapter_register_offline(&zhc_device_offline);
}
