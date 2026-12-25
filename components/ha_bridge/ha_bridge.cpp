// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// ha_bridge.cpp — see ha_bridge.h. The payloads come from ha_discovery.cpp.
#include "ha_bridge.h"

#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <strings.h>   // strncasecmp
#include <new>

#include "ArduinoJson.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/idf_additions.h"   // xTaskCreateWithCaps
#include "freertos/task.h"
#include "mqtt_gw.h"
#include "nvs.h"
#include "nvs_namespaces.h"  // zap_nvs::HA_PUB
#include "zap_store.h"       // zap_store_data_part: the device lists live beside the device store
#include "zcl_attribute.h"   // zcl_attr_key_is_secret, zcl_attr_key_is_timer_read
#include "zigbee_pool.h"
#include "zhac_task.h"   // zhac_task_create: PSRAM stacks only where flash access is safe

static const char* TAG = "ha_bridge";

namespace {

constexpr const char* kNvsNs        = "mqtt_cfg";   // beside the broker settings
constexpr size_t      kPrefixCap    = 32;
constexpr size_t      kMaxDevices   = 256;
constexpr int         kQueueDepth   = 24;
// 8 KB left 368 B at the high-water mark on the S31 (2026-09-29): the host's
// device callback (e.g. the wired core's with_device(), ~3.6 KB of frame with
// a pool snapshot and 32 shadow attrs) runs on this stack under the publish
// path. The stack is in PSRAM on the S31 and the S3 builds, internal RAM on
// the wired P4 (see ha_bridge_init).
constexpr uint32_t    kTaskStack    = 12288;
// A battery device that has said nothing for this long is reported offline,
// as on the hub (zhc_adapter's kPassiveOfflineMs; owner, 2026-11-27 --
// zigbee2mqtt's default is 25 h). Mains devices are never timed out here:
// they only report on change, so silence proves nothing. The availability
// ping decides for them (set_online).
constexpr uint32_t    kPassiveSilenceS = 48 * 3600;
// Per device, the configs its last pass produced (ha::list_*), so the next one -- also after a reboot -- clears what
// it no longer produces (task C8). In NVS beside the device store (zhac_data on wired-core, 1 MB): one blob a device,
// ~20 bytes a config, written only when the list changed. Lines past the cap are not remembered. Key 'p' + IEEE; 'g' +
// IEEE once the device left the network, until the broker took the clears of all it had published.
constexpr const char* kListNs      = zap_nvs::HA_PUB;
constexpr size_t      kListCap     = 2048;
constexpr size_t      kListGoneCap = 4096;   // the configs one pass clears

enum class Op : uint8_t { RepublishAll, Device, Removed, Command, RetractAll, Online, Offline };
// A command (MQTT `/set`) carries any z2m key and a text value as JSON (quoted,
// escapes doubling it at worst). ~272 B a slot: the queue is in PSRAM where the
// firmware has some (zhac_queue_create), so internal RAM does not grow.
// A longer value (C10: up to ZHAC_TEXT_MAX - 1 bytes of text, an object's JSON text) rides in `big`, a PSRAM copy
// the task frees, so the slots do not grow.
constexpr size_t kValueJsonCap = 2 * ATTR_STR_MAX + 8;
struct Msg {
    Op       op;
    uint64_t ieee;
    char     key[ATTR_KEY_MAX];
    char     value[kValueJsonCap];
    char*    big;
};

// Config topics published per device, so they can be retracted after the
// device is gone (the firmware no longer knows its exposes by then). One
// '\n'-separated heap string per device, in PSRAM when there is some.
struct Published {
    uint64_t ieee;
    char*    topics;
    bool     passive;         // battery: offline after 48 h of silence, not by the ping
    bool     offline;         // what the device's availability topic says
    bool     avail_ok;        // the broker took it; until then the tick sends it again (review 2026-11-19 P3 #2)
    bool     gone;            // all it published is to be cleared (publish_next); then `announce`, if it is set too
    bool     announce;        // its configs and values are to go out (publish_next)
    volatile bool     live;          // written from the state publisher's task: a value went out since the last snapshot
    volatile bool     resend;        // its values alone are to go again: one found no room, or see publish_attrs
    volatile uint32_t last_seen_s;   // written from the state publisher's task; 32-bit, atomic
};

const HaBridgePlatform* s_plat = nullptr;
QueueHandle_t           s_q    = nullptr;
volatile bool           s_enabled = false;
char                    s_prefix[kPrefixCap] = "homeassistant";
Published*              s_pub  = nullptr;
char*                   s_bridge_topic = nullptr;   // hub entity, retracted with the rest
uint32_t                s_connection = 0;           // the mqtt_gw_connections() everything was published on
bool                    s_bridge_gone = false;      // the hub entity is to be cleared (publish_next)
bool                    s_bridge_due = false;       // the hub entity is to go out (publish_next)
bool                    s_gave_up = false;          // publish(): a message was not taken in this round of the task's loop

void* ext_alloc(size_t n) {
    void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(n);
}

// ArduinoJson nodes and strings in PSRAM, as wired's main/psram_json.h. On the S31 (SPIRAM_MALLOC_ALWAYSINTERNAL=4096)
// the default allocator takes them all from internal RAM: about 40 KB for a 255-key device's attrs.
struct PsramJson : ArduinoJson::Allocator {
    void* allocate(size_t n) override { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
    void  deallocate(void* p) override { heap_caps_free(p); }
    void* reallocate(void* p, size_t n) override { return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
};

char* dup_str(const char* s) {
    const size_t n = strlen(s) + 1;
    char* p = static_cast<char*>(ext_alloc(n));
    if (p) memcpy(p, s, n);
    return p;
}

// The hub's id on the broker, from the root topic ("home/zhac-garage" ->
// "home_zhac-garage"); firmwares attaching their own hub entities use the same.
void bridge_id(char* out, size_t cap) { ha::bridge_id(out, cap, mqtt_gw_get_root_topic()); }

// Publish with back-pressure: the mqtt_gw queue is 16 deep and a full
// discovery pass is dozens of messages. The leading '/' tells mqtt_gw the
// topic is absolute (no root prefix) — discovery lives under <prefix>/.
// After one message the broker did not take, the round's other ones fail at
// once: 2 s is the longest a stalled broker holds the task (its commands).
bool publish(const char* topic, const char* payload, int qos, bool retain) {
    if (s_gave_up) return false;
    if (!mqtt_gw_topic_ok(topic)) return true;   // never taken: nothing to try again
    char abs[168];
    const char* t = topic;
    const size_t root = strlen(mqtt_gw_get_root_topic());
    if (strncmp(topic, mqtt_gw_get_root_topic(), root) != 0 || topic[root] != '/') {   // "home" is no root of "homeassistant/"
        snprintf(abs, sizeof(abs), "/%s", topic);
        t = abs;
    }
    for (int i = 0; i < 40 && mqtt_gw_is_connected(); i++) {
        if (mqtt_gw_publish(t, payload, strlen(payload), qos, retain)) return true;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    s_gave_up = true;
    if (mqtt_gw_is_connected()) ESP_LOGW(TAG, "no room for %s, trying again later", topic);
    return false;
}

Published* slot_for(uint64_t ieee, bool create) {
    if (!s_pub) return nullptr;
    Published* empty = nullptr;
    for (size_t i = 0; i < kMaxDevices; i++) {
        if (s_pub[i].ieee == ieee) return &s_pub[i];
        if (!empty && s_pub[i].ieee == 0) empty = &s_pub[i];
    }
    if (create && empty) empty->ieee = ieee;
    return create ? empty : nullptr;
}

void retract_topics(const char* topics, int qos) {
    if (!topics) return;
    const char* p = topics;
    while (*p) {
        const char* nl = strchr(p, '\n');
        const size_t n = nl ? static_cast<size_t>(nl - p) : strlen(p);
        char t[160];
        if (n < sizeof(t)) {
            memcpy(t, p, n);
            t[n] = '\0';
            publish(t, "", qos, true);   // empty retained config = entity removed
        }
        if (!nl) break;
        p = nl + 1;
    }
}

// Older firmware published a secret (a keypad's code, review ZR-06) retained,
// and a publish without retain neither removes nor replaces a retained
// message: an empty retained one clears it. The base names, and an endpoint's
// secret the device's exposes name (pin_code_l1; secret-keys review N2).
void clear_secret_topic(const char* key, void* ieee) {
    char topic[128];
    if (ha::state_topic(topic, sizeof(topic), mqtt_gw_get_root_topic(), *static_cast<uint64_t*>(ieee), key) >= 0)
        publish(topic, "", 1, true);
}
void clear_secret_state(uint64_t ieee, const char* exposes_json = nullptr) {
    for (const char* key : kZclSecretKeys) clear_secret_topic(key, &ieee);
    ha::secret_properties(exposes_json, [](const char* key, void* ctx) {
        for (const char* base : kZclSecretKeys)
            if (strcmp(key, base) == 0) return;   // cleared above
        clear_secret_topic(key, ctx);
    }, &ieee);
}

// Collects a device's config topics while ha::build_device emits them, also
// one the broker did not take (still the device's).
// 16 KB (PSRAM, per publish): device triggers add one topic per press value
// (research 2026-11-18 A11) -- a 6-button remote alone has ~30 of ~80 B --
// and the registry's longest exposes list has 102 entities (round 2026-12-07
// C4b), past the 8 KB this was. A topic that does not fit stays in HA after
// the device is removed, so that is logged.
struct Collect {
    char   buf[16384];
    size_t len  = 0;
    bool   full = false;
    // The same configs, shorter: what clear_leftovers compares with the last pass. Lines are a third of a topic:
    // this fills after buf.
    char   list[8192];
    bool   list_full = false;
};

void emit_config(const char*, const char* topic, const char* payload, void* user) {
    auto* c = static_cast<Collect*>(user);
    if (!ha::list_add(c->list, sizeof(c->list), topic)) c->list_full = true;
    if (!payload) {
        // Past the payload cap (review C8 M4): not sent, still the device's -- a config an earlier pass sent keeps
        // working, so it is neither cleared as a leftover nor forgotten at removal.
        ESP_LOGW(TAG, "%s: discovery config too long, not sent", topic);
    } else {
        publish(topic, payload, 1, true);   // not taken: publish_device marks the device, all of it goes again
    }
    const size_t n = strlen(topic);
    if (c->len + n + 2 < sizeof(c->buf)) {
        memcpy(c->buf + c->len, topic, n);
        c->len += n;
        c->buf[c->len++] = '\n';
        c->buf[c->len] = '\0';
    } else {
        c->full = true;
    }
}

// A device's list key: 'p' or 'g' and its IEEE in base 36 (NVS keys are 15 characters at most; device_shadow's Q76).
void list_key(char out[16], char kind, uint64_t ieee) {
    char tmp[16];
    int  n = 0;
    do {
        const unsigned d = static_cast<unsigned>(ieee % 36);
        tmp[n++] = static_cast<char>(d < 10 ? '0' + d : 'a' + d - 10);
        ieee /= 36;
    } while (ieee);
    int w = 0;
    out[w++] = kind;
    while (n) out[w++] = tmp[--n];
    out[w] = '\0';
}

// The list the device's last pass kept, into `out` (kListCap + 1 bytes): 1, or 0 when it has none (the namespace
// or the key not found), -1 when it cannot be read -- longer than this firmware keeps (a newer one wrote it), or
// an NVS error: then nothing may be decided from it (review C8 M6).
int load_list(char kind, uint64_t ieee, char* out) {
    out[0] = '\0';
    nvs_handle_t h;
    esp_err_t e = nvs_open_from_partition(zap_store_data_part(), kListNs, NVS_READONLY, &h);
    if (e == ESP_OK) {
        char key[16];
        list_key(key, kind, ieee);
        size_t n = kListCap;
        e = nvs_get_blob(h, key, out, &n);
        nvs_close(h);
        if (e == ESP_OK) {
            out[n] = '\0';
            return 1;
        }
    }
    if (e == ESP_ERR_NVS_NOT_FOUND) return 0;
    out[0] = '\0';
    ESP_LOGW(TAG, "0x%016llx: discovery list not readable (%s), none cleared", (unsigned long long)ieee,
             esp_err_to_name(e));
    return -1;
}

// Keeps `list`'s first `n` bytes as the device's list; `n` 0 drops it. Never into the partition's last quarter:
// that room is the device store's and the shadow cache's. False when the list was not kept.
bool store_list(char kind, uint64_t ieee, const char* list, size_t n) {
    nvs_stats_t st{};
    if (n && (nvs_get_stats(zap_store_data_part(), &st) != ESP_OK || st.free_entries < st.total_entries / 4)) {
        ESP_LOGW(TAG, "0x%016llx: storage short, its discovery list is not kept", (unsigned long long)ieee);
        return false;
    }
    nvs_handle_t h;
    esp_err_t e = nvs_open_from_partition(zap_store_data_part(), kListNs, NVS_READWRITE, &h);
    if (e == ESP_OK) {
        char key[16];
        list_key(key, kind, ieee);
        e = n ? nvs_set_blob(h, key, list, n) : nvs_erase_key(h, key);
        if (e == ESP_OK) e = nvs_commit(h);
        nvs_close(h);
    }
    // Not kept: the next pass clears the same leftovers again (review C8 M6).
    if (e != ESP_OK && !(n == 0 && e == ESP_ERR_NVS_NOT_FOUND))
        ESP_LOGW(TAG, "0x%016llx: discovery list not %s (%s)", (unsigned long long)ieee, n ? "kept" : "dropped",
                 esp_err_to_name(e));
    return e == ESP_OK;
}

// Clears all that a device published -- configs, values, availability -- and forgets it. The configs are the ones of
// this run, or the kept list's after a restart. What the broker does not take leaves everything as it is, and
// publish_next comes back to it.
void retract_device(Published& p) {
    char* list = static_cast<char*>(ext_alloc(kListCap + 1));
    if (!list) {
        s_gave_up = true;
        return;
    }
    if (load_list('p', p.ieee, list) <= 0) load_list('g', p.ieee, list);
    // QoS 1 may come twice, the second time after what follows it: not before the same device's new configs and values.
    const int qos = p.announce ? 0 : 1;
    retract_topics(p.topics, qos);
    char t[160];
    for (const char* l = list; *l; l = strchr(l, '\n') + 1) {   // every line ends in '\n'
        if (!p.topics && ha::list_topic(t, sizeof(t), s_prefix, p.ieee, l) > 0) publish(t, "", qos, true);
        // With discovery off <root>/devices/<IEEE>/state is the device's JSON state, not ours.
        if (!s_enabled && strstr(l, "/state\n") == strchr(l, '/')) continue;
        if (ha::list_value_topic(t, sizeof(t), mqtt_gw_get_root_topic(), p.ieee, l) > 0) publish(t, "", qos, true);
    }
    clear_secret_state(p.ieee);
    // The availability too, or HA keeps a stale value should the device ever be re-added under this address.
    if (ha::device_availability_topic(t, sizeof(t), mqtt_gw_get_root_topic(), p.ieee) >= 0) publish(t, "", qos, true);
    if (!s_gave_up) {
        for (const char kind : {'p', 'g'}) store_list(kind, p.ieee, nullptr, 0);
        free(p.topics);
        Published next{};
        if (p.announce) {   // paired again meanwhile, or a new prefix
            next.ieee     = p.ieee;
            next.announce = true;
        }
        p = next;
    }
    free(list);
}

// Clears the configs the device's last pass published that this one (`now`, complete) no longer produces --
// renamed keys, recomposed entities (C7: switch + number -> light_<ch>) -- each once, then keeps `now` for the next
// pass. In NVS: the reboot of the upgrade that renames them would lose a list in RAM. A device with no list yet
// (the first pass after the upgrade that brought them) gets the shapes this release retired (ha::list_retired).
// A clear mqtt_gw did not queue keeps the old list, so the next pass tries again (one it queued just before a
// disconnect rides on esp-mqtt's QoS 1 outbox, like every publish here).
void clear_leftovers(uint64_t ieee, char* now) {
    char* before = static_cast<char*>(ext_alloc(kListCap + 1 + kListGoneCap));
    if (!before) {
        ESP_LOGW(TAG, "0x%016llx: no memory to compare its discovery list, none cleared", (unsigned long long)ieee);
        return;
    }
    char* gone = before + kListCap + 1;
    const int kept = load_list('p', ieee, before);
    if (kept < 0) {
        free(before);
        return;
    }
    const bool known = kept > 0;
    // A value the shadow does not hold now (a restart lost it) is still on the broker: remembered, not cleared.
    ha::list_keep_values(now, sizeof(Collect::list), before);
    if (!(known ? ha::list_stale(before, now, gone, kListGoneCap) : ha::list_retired(now, gone, kListGoneCap)))
        ESP_LOGW(TAG, "0x%016llx: more old discovery configs than fit, the rest stay in Home Assistant",
                 (unsigned long long)ieee);
    bool cleared = true;
    for (const char* l = gone; *l; l = strchr(l, '\n') + 1) {   // every line ends in '\n'
        char t[160];
        if (ha::list_topic(t, sizeof(t), s_prefix, ieee, l) > 0) cleared = publish(t, "", 1, true) && cleared;
    }
    size_t n = strlen(now);
    const bool cut = n > kListCap;
    if (cut) for (n = kListCap; n && now[n - 1] != '\n'; n--) {}   // whole lines only
    if (cleared && !(known && strlen(before) == n && memcmp(before, now, n) == 0)) {
        if (cut) ESP_LOGW(TAG, "0x%016llx: discovery list past %u bytes, the rest is not kept", (unsigned long long)ieee,
                          (unsigned)kListCap);   // once per change, not every pass (review C8 N3)
        store_list('p', ieee, now, n);
    }
    free(before);
}

bool publish_attrs(uint64_t ieee, const char* attrs_json, Collect* col = nullptr);

uint32_t now_s() { return static_cast<uint32_t>(esp_timer_get_time() / 1000000); }

// False when the broker did not take it. A topic that does not fit is nothing to send again: true.
bool publish_availability(uint64_t ieee, bool online) {
    char topic[96];
    if (ha::device_availability_topic(topic, sizeof(topic), mqtt_gw_get_root_topic(), ieee) < 0) return true;
    return publish(topic, online ? "online" : "offline", 1, true);
}

void set_availability(Published& s, bool offline) {
    s.offline  = offline;
    s.avail_ok = publish_availability(s.ieee, !offline);
}

// What a (re)published device's own availability topic says. Battery devices: assume alive on (re)publish, the
// silence clock starts now; a device already timed out stays offline until it reports. Mains devices: the
// availability ping's verdict (research 2026-11-18 B7).
void sync_availability(Published& s, bool passive, bool ping_offline) {
    s.passive = passive;
    if (passive) {
        if (!s.last_seen_s) s.last_seen_s = now_s();
        set_availability(s, (now_s() - s.last_seen_s) > kPassiveSilenceS);
    } else {
        set_availability(s, ping_offline);
    }
}

// The availability ping's verdict, from DEVICE_OFFLINE / DEVICE_SEEN (research 2026-11-18 B7). A battery device keeps
// its 48-hour silence rule; an answer only restarts that clock.
void set_online(uint64_t ieee, bool online) {
    Published* s = slot_for(ieee, false);
    if (!s) return;
    if (s->passive) {
        if (online) s->last_seen_s = now_s();
        return;
    }
    if (s->offline == !online && s->avail_ok) return;   // says so already
    set_availability(*s, !online);
    ESP_LOGI(TAG, "0x%016llx %s", (unsigned long long)ieee, online ? "answered again: online" : "ping unanswered: offline");
}

void publish_device(const HaDeviceSnapshot& d, void*) {
    if (!s_enabled || !d.ieee) return;
    char bid[kPrefixCap];
    bridge_id(bid, sizeof(bid));
    const ha::Context ctx{s_prefix, mqtt_gw_get_root_topic(), bid};
    auto* col = static_cast<Collect*>(ext_alloc(sizeof(Collect)));
    if (!col) return;
    new (col) Collect();
    bool   passive = false;
    size_t skipped = 0;
    static PsramJson psram;   // the parsed exposes live for the whole pass: not in S31 internal RAM (C4 I-1)
    const int n = ha::build_device({d.ieee, d.name, d.vendor, d.model, d.exposes, d.battery_powered},
                                   ctx, emit_config, col, &passive, d.timer_gangs, d.n_timer_gangs, &skipped, &psram);
    if (n < 0) ESP_LOGW(TAG, "0x%016llx: exposes are not a JSON array", (unsigned long long)d.ieee);
    if (skipped) ESP_LOGW(TAG, "0x%016llx: %u exposes past the %u Home Assistant gets -- not sent, none cleared",
                          (unsigned long long)d.ieee, (unsigned)skipped, (unsigned)ha::kMaxExposes);
    if (col->full) ESP_LOGW(TAG, "0x%016llx: more discovery topics than fit in 16 KB -- the rest stay in Home Assistant "
                                 "after the device is removed", (unsigned long long)d.ieee);
    if (col->list_full) ESP_LOGW(TAG, "0x%016llx: discovery list past 8 KB, no old config cleared",
                                 (unsigned long long)d.ieee);
    // Only a pass that saw all of the device says what it no longer has: with no exposes ("[]", the adapter had none
    // yet) only the hub's timers would be left, and a partial snapshot lacks what the platform could not add.
    const bool whole = n > 0 && !col->list_full && !d.partial && !skipped && strcmp(d.exposes, "[]") != 0;
    if (Published* s = slot_for(d.ieee, true)) {
        free(s->topics);
        s->topics  = col->len ? dup_str(col->buf) : nullptr;
        sync_availability(*s, passive, d.offline);
    }
    if (ha::names_secret(d.exposes)) clear_secret_state(d.ieee, d.exposes);
    ha::list_add_values(col->list, sizeof(col->list), d.exposes);
    publish_attrs(d.ieee, d.attrs, col);   // HA shows the current values right away
    if (whole && !s_gave_up) clear_leftovers(d.ieee, col->list);
    free(col);
    if (Published* s = s_gave_up ? slot_for(d.ieee, false) : nullptr) s->announce = true;   // all of it again
}

// A device left the network: publish_next clears what it published, or mark_gone_lists() has it done after a restart.
void remove_device(uint64_t ieee) {
    char* list = static_cast<char*>(ext_alloc(kListCap + 1));
    const int kept = list ? load_list('p', ieee, list) : -1;
    if (kept > 0 && store_list('g', ieee, list, strlen(list))) store_list('p', ieee, nullptr, 0);
    free(list);
    Published* s = slot_for(ieee, kept != 0);   // none and no list: it never published anything
    if (!s) return;
    s->gone     = true;
    s->announce = false;
    s->resend   = false;
}

// About once a second on the bridge task. Battery devices silent for too long go
// offline, and the first report brings them back. Mains devices follow the
// availability ping's verdict, read from the adapter: DEVICE_OFFLINE and
// DEVICE_SEEN only make it quicker, and a lost one is repaired here. A publish
// the broker did not take is sent again (review 2026-11-19 P3 #2).
void tick_availability() {
    if (!s_enabled || !s_pub || !mqtt_gw_is_connected()) return;
    const uint32_t now = now_s();
    for (size_t i = 0; i < kMaxDevices; i++) {
        Published& p = s_pub[i];
        if (!p.ieee || p.gone || p.announce) continue;   // publish_next says it
        bool off = p.offline;
        if (p.passive) {
            off = (now - p.last_seen_s) > kPassiveSilenceS;
        } else if (s_plat && s_plat->device_offline) {
            off = s_plat->device_offline(p.ieee);
        }
        if (off == p.offline && p.avail_ok) continue;
        const bool changed = off != p.offline;
        set_availability(p, off);
        if (!p.avail_ok) break;   // the broker takes nothing now, and each try waits 2 s: the next tick goes on
        if (changed) {
            ESP_LOGI(TAG, "0x%016llx %s", (unsigned long long)p.ieee,
                     p.passive ? (off ? "silent for 48 h: offline" : "back: online")
                               : (off ? "ping unanswered: offline" : "answered again: online"));
        }
    }
}

void build_bridge(ha::EmitFn emit) {
    char bid[kPrefixCap];
    bridge_id(bid, sizeof(bid));
    const ha::Context ctx{s_prefix, mqtt_gw_get_root_topic(), bid};
    const esp_app_desc_t* app = esp_app_get_description();
    ha::build_bridge(ctx, app ? app->version : "", s_plat ? s_plat->hub_model : "", emit, nullptr);
}

// The hub entity's topic, kept: it is cleared there when the prefix or the root has changed since.
void set_bridge_topic(const char* topic) {
    free(s_bridge_topic);
    s_bridge_topic = dup_str(topic);
}
void name_bridge() {
    build_bridge([](const char*, const char* topic, const char*, void*) { set_bridge_topic(topic); });
}
void publish_bridge() {
    build_bridge([](const char*, const char* topic, const char* payload, void*) {
        if (s_bridge_topic && strcmp(s_bridge_topic, topic) != 0) publish(s_bridge_topic, "", 1, true);
        if (publish(topic, payload, 1, true)) set_bridge_topic(topic);
    });
}

// Marks the hub's own entity and every device: publish_next sends them, one by one.
void republish_all() {
    if (!s_enabled || !s_plat || !mqtt_gw_is_connected()) return;
    ESP_LOGI(TAG, "publishing discovery under %s/", s_prefix);
    s_bridge_due = true;
    // shortcut: builds every snapshot for its address only; a list of addresses in HaBridgePlatform if that ever shows
    s_plat->for_each_device([](const HaDeviceSnapshot& d, void*) {
        if (Published* s = slot_for(d.ieee, true)) s->announce = true;
    }, nullptr);
}

// The hub's entity, then the next marked device: what it published cleared, its configs and values, or its values
// alone, fresh from the pool and the shadow. One a call, so that the task takes the commands between two devices.
// True when it may go on at once.
bool publish_next() {
    if (!s_pub || !s_plat || !mqtt_gw_is_connected() || s_gave_up) return false;
    if (s_bridge_gone) {
        if (publish(s_bridge_topic, "", s_bridge_due ? 0 : 1, true)) {   // as retract_device's
            free(s_bridge_topic);
            s_bridge_topic = nullptr;
            s_bridge_gone  = false;
        }
        return !s_gave_up;
    }
    if (s_bridge_due && s_enabled) {
        publish_bridge();
        s_bridge_due = s_gave_up;
        return !s_gave_up;
    }
    static size_t at = 0;   // in turn: a device that has to go again does not hold up the others
    for (size_t k = 0; k < kMaxDevices; k++) {
        at = (at + 1) % kMaxDevices;
        Published& p = s_pub[at];
        if (!p.ieee || !(p.gone || (s_enabled && (p.announce || p.resend)))) continue;
        if (p.gone) {
            retract_device(p);
            return !s_gave_up;
        }
        const HaDeviceCb cb = p.announce ? publish_device
                                         : [](const HaDeviceSnapshot& d, void*) { publish_attrs(d.ieee, d.attrs); };
        p.announce = false;
        p.live     = false;   // like `resend`, before the snapshot: a value that comes after it sets them again
        p.resend   = false;
        if (!s_plat->get_device(p.ieee, cb, nullptr) && !p.topics) p = Published{};   // gone before it was announced
        return !s_gave_up;
    }
    return false;
}

// The hub has its devices and this one is not among them. From the pool alone: get_device is also false when memory is
// short. A hub that could not load its devices says so of nobody.
bool left_the_network(uint64_t ieee) {
    if (!zap_store_is_ready()) return false;
    zigbee_pool_lock();
    const ZapDevice* d = pool_find_by_ieee(ieee);
    const bool left = pool_count() > 0 && (!d || zap_dev_is_removed(d));
    zigbee_pool_unlock();
    return left;
}

// Marks the devices whose clears the broker did not take before a restart: the ones that left the network -- also one
// whose removal the bridge missed -- and, with discovery off, every one with a list (then the hub's entity is there too).
void mark_gone_lists() {
    nvs_iterator_t it = nullptr;
    esp_err_t      e  = nvs_entry_find(zap_store_data_part(), kListNs, NVS_TYPE_BLOB, &it);
    for (; e == ESP_OK; e = nvs_entry_next(&it)) {
        nvs_entry_info_t i;
        if (nvs_entry_info(it, &i) != ESP_OK) continue;
        const uint64_t ieee = strtoull(i.key + 1, nullptr, 36);
        if (s_enabled && i.key[0] != 'g' && !left_the_network(ieee)) continue;
        if (Published* s = slot_for(ieee, true)) s->gone = true;
        if (!s_enabled && !s_bridge_topic) name_bridge();
    }
    nvs_release_iterator(it);
    if (!s_enabled && s_bridge_topic) s_bridge_gone = true;
}

// Discovery was switched off, or the prefix changed: publish_next clears everything published so far.
void retract_all() {
    for (size_t i = 0; s_pub && i < kMaxDevices; i++) {
        Published& p = s_pub[i];
        if (!p.ieee) continue;
        p.gone     = true;
        p.announce = false;
        p.resend   = false;
    }
    mark_gone_lists();
    s_bridge_gone = s_bridge_topic != nullptr;
    s_bridge_due  = false;
}

void handle_command(const Msg& m) {
    if (!s_plat || !s_plat->set_attr) return;
    const char* v = m.big ? m.big : m.value;
    if (!s_plat->set_attr(m.ieee, m.key, v)) {
        // A whole-object set (<root>/devices/<IEEE>/set, no key) may hold a lock PIN anywhere in it: never logged.
        ESP_LOGW(TAG, "0x%016llx %s <- %s: rejected", (unsigned long long)m.ieee, m.key[0] ? m.key : "(message)",
                 !m.key[0] ? "<message>" : zcl_attr_key_is_secret(m.key) ? "<hidden>" : v);   // a lock PIN (ZR-06)
    }
}

void task(void*) {
    // A device waits in publish_next: one tick only, but never none -- a device that cannot go for want of memory comes
    // up again at once, and the idle task has to run.
    bool more = false;
    for (;;) {
        s_gave_up = false;
        Msg m;
        if (xQueueReceive(s_q, &m, more ? 1 : pdMS_TO_TICKS(1000)) == pdTRUE) {
            switch (m.op) {
                case Op::RepublishAll: republish_all(); break;
                case Op::RetractAll:   retract_all(); break;
                case Op::Removed:      remove_device(m.ieee); break;
                case Op::Command:      handle_command(m); break;
                case Op::Online:       set_online(m.ieee, true); break;
                case Op::Offline:      set_online(m.ieee, false); break;
                case Op::Device:
                    if (Published* s = s_enabled ? slot_for(m.ieee, true) : nullptr) s->announce = true;
                    break;
            }
            heap_caps_free(m.big);
            more = true;   // the other messages first
            continue;
        }
        // mqtt_gw has no connect callback: watch its count of connections, which also shows a break shorter than a
        // look at it. A new connection means a new session, maybe a restarted broker — publish everything.
        // ponytail: 1 s poll; a CONNECTED hook in mqtt_gw if this ever matters.
        const uint32_t connection = mqtt_gw_connections();
        if (connection != s_connection && mqtt_gw_is_connected()) {
            s_connection = connection;
            mark_gone_lists();
            republish_all();
        }
        more = publish_next();
        if (!more) tick_availability();
    }
}

bool post(Op op, uint64_t ieee = 0, const char* key = nullptr, const char* value = nullptr) {
    if (!s_q) return false;
    Msg m{};
    m.op = op;
    m.ieee = ieee;
    if (key)   snprintf(m.key, sizeof(m.key), "%s", key);
    const size_t vlen = value ? strlen(value) : 0;
    if (vlen >= sizeof(m.value)) {   // past a slot: a PSRAM copy the task frees
        m.big = static_cast<char*>(ext_alloc(vlen + 1));
        if (!m.big) return false;
        memcpy(m.big, value, vlen + 1);
    } else if (value) {
        memcpy(m.value, value, vlen + 1);
    }
    if (xQueueSend(s_q, &m, 0) == pdTRUE) return true;
    heap_caps_free(m.big);
    return false;
}

// Values arrive as JSON text; publish them as HA matches them. A press and a
// keypad code go without retain (ha::state_retained). False when it did not go
// (the queue full, no memory). `wait`: up to 2 s for room, on the bridge's own
// task only; a live value comes on the event pump, which must not block.
bool publish_value(uint64_t ieee, const char* key, const char* value_json, bool wait) {
    char topic[128];
    char small[kValueJsonCap];
    if (ha::state_topic(topic, sizeof(topic), mqtt_gw_get_root_topic(), ieee, key) < 0 || !mqtt_gw_topic_ok(topic))
        return true;   // nothing to send again
    auto send = [&](const char* p) {
        return wait ? publish(topic, p, 0, ha::state_retained(key))
                    : mqtt_gw_publish(topic, p, strlen(p), 0, ha::state_retained(key));
    };
    // The payload is never longer than its JSON; a long text (C10) in PSRAM, not on the publisher's stack.
    const size_t cap = strlen(value_json) + 1;
    char* payload = cap <= sizeof(small) ? small : static_cast<char*>(ext_alloc(cap));
    bool sent = payload != nullptr;
    if (payload && ha::state_payload(value_json, payload, cap <= sizeof(small) ? sizeof(small) : cap)) {
        sent = send(payload);
        // An event z2m clears at once (notificationComplete): "" after it, as z2m publishes (W6-B6).
        if (payload[0] && ha::state_cleared_after(key)) send("");
    }
    if (payload != small) heap_caps_free(payload);
    return sent;
}

// False when the broker did not take them all: the device is marked, and publish_next sends them again.
// `col`: gets the keys it published, for the device's list.
bool publish_attrs(uint64_t ieee, const char* attrs_json, Collect* col) {
    if (!attrs_json || !attrs_json[0]) return true;
    static PsramJson psram;
    JsonDocument doc(&psram);
    if (const DeserializationError err = deserializeJson(doc, attrs_json)) {
        // NoMemory included: none of them, never the keys parsed so far.
        ESP_LOGW(TAG, "0x%016llx: attributes not published: %s", (unsigned long long)ieee, err.c_str());
        return true;
    }
    if (!doc.is<JsonObjectConst>()) return true;
    bool sent = true;
    for (JsonPairConst kv : doc.as<JsonObjectConst>()) {
        const char* key = kv.key().c_str();
        if (!key || key[0] == '_') continue;          // internal keys
        // An event (zcl_attr_key_is_momentary: a press, notificationComplete, ...) is never sent again: the kept value
        // would be a press or a completion that never happened, and Home Assistant device triggers and automations
        // would fire (MQTT reconnect, rejoin, rename, discovery on). z2m never caches an action either; the broker
        // already holds notificationComplete's "" (SLS W6-B fix round 1, I-1 and its re-grade).
        if (zcl_attr_key_is_momentary(key)) continue;
        char small[kValueJsonCap];   // a long text (C10) in PSRAM, sized to it
        const size_t cap = measureJson(kv.value()) + 1;
        char* val = cap <= sizeof(small) ? small : static_cast<char*>(heap_caps_malloc(cap, MALLOC_CAP_SPIRAM));
        const size_t n = val ? serializeJson(kv.value(), val, cap <= sizeof(small) ? sizeof(small) : cap) : 0;
        if (n > 0 && n < cap) sent = publish_value(ieee, key, val, true);
        if (col) ha::list_add_value(col->list, sizeof(col->list), key);
        if (val != small) heap_caps_free(val);
        if (!sent) break;   // the rest would wait 2 s each
    }
    // `live`: a value changed after this snapshot and went out on its own, maybe before the older one from here.
    if (Published* s = slot_for(ieee, false); s && (!sent || s->live)) s->resend = true;
    return sent;
}

}  // namespace

void ha_bridge_init(const HaBridgePlatform* platform) {
    s_plat = platform;
    nvs_handle_t h;
    if (nvs_open(kNvsNs, NVS_READONLY, &h) == ESP_OK) {
        uint8_t en = 0;
        nvs_get_u8(h, "ha_disc", &en);
        s_enabled = en != 0;
        size_t n = sizeof(s_prefix);
        if (nvs_get_str(h, "ha_prefix", s_prefix, &n) != ESP_OK || !s_prefix[0])
            snprintf(s_prefix, sizeof(s_prefix), "homeassistant");
        nvs_close(h);
    }
    if (!s_pub) {
        s_pub = static_cast<Published*>(ext_alloc(sizeof(Published) * kMaxDevices));
        if (s_pub) memset(s_pub, 0, sizeof(Published) * kMaxDevices);
    }
    if (!s_q) {
        s_q = zhac_queue_create(kQueueDepth, sizeof(Msg));   // never deleted
        // A PSRAM stack panics on any flash access unless the firmware runs
        // from PSRAM (zhac_task.h), and on the wired P4 a Home Assistant
        // command calls the Zigbee library, a binary, from this task (review
        // 2026-10-24 PB-09): zhac_task_create keeps it internal there and puts
        // it in PSRAM on the S31. The S3 builds (dropped 2026-10-28, not built)
        // kept a PSRAM stack; since round 2026-12-07 C8 this task writes NVS
        // (the discovery lists), so such a stack would hit the cache-disabled
        // stack check there: an S3 revival takes zhac_task_create too.
#if CONFIG_IDF_TARGET_ESP32S3
        BaseType_t ok = s_q ? xTaskCreateWithCaps(task, "ha_bridge", kTaskStack, nullptr,
                                                  tskIDLE_PRIORITY + 2, nullptr,
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
                            : pdFAIL;
        if (s_q && ok != pdPASS)
            ok = xTaskCreate(task, "ha_bridge", kTaskStack, nullptr, tskIDLE_PRIORITY + 2, nullptr);
#else
        BaseType_t ok = s_q ? zhac_task_create(task, "ha_bridge", kTaskStack, nullptr, tskIDLE_PRIORITY + 2, nullptr)
                            : pdFAIL;
#endif
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "task start failed -- Home Assistant discovery unavailable");
            return;
        }
    }
    ESP_LOGI(TAG, "Home Assistant discovery %s (prefix %s)", s_enabled ? "on" : "off", s_prefix);
}

bool        ha_bridge_enabled(void) { return s_enabled; }
const char* ha_bridge_prefix(void)  { return s_prefix; }

void ha_bridge_configure(bool enabled, const char* prefix) {
    char next[kPrefixCap];
    snprintf(next, sizeof(next), "%s", (prefix && prefix[0]) ? prefix : s_prefix);
    // The prefix becomes a topic level and is echoed inside JSON status:
    // keep it to what Home Assistant itself accepts, [A-Za-z0-9_-].
    for (char* c = next; *c; c++) {
        const bool ok = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                        (*c >= '0' && *c <= '9') || *c == '_' || *c == '-';
        if (!ok) *c = '_';
    }
    const bool prefix_changed = strcmp(next, s_prefix) != 0;
    // Retraction replays the full topics recorded at publish time, so the
    // prefix can move right away; queue order keeps retract before republish.
    if (s_enabled && (!enabled || prefix_changed)) post(Op::RetractAll);
    snprintf(s_prefix, sizeof(s_prefix), "%s", next);
    s_enabled = enabled;
    nvs_handle_t h;
    if (nvs_open(kNvsNs, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "ha_disc", enabled ? 1 : 0);
        nvs_set_str(h, "ha_prefix", s_prefix);
        nvs_commit(h);
        nvs_close(h);
    }
    if (enabled) post(Op::RepublishAll);
    ESP_LOGI(TAG, "Home Assistant discovery %s (prefix %s)", enabled ? "on" : "off", s_prefix);
}

void ha_bridge_device_changed(uint64_t ieee) {
    if (s_enabled) post(Op::Device, ieee);
}

void ha_bridge_device_removed(uint64_t ieee) {
    post(Op::Removed, ieee);
}

void ha_bridge_device_online(uint64_t ieee, bool online) {
    if (s_enabled) post(online ? Op::Online : Op::Offline, ieee);
}

void ha_bridge_publish_state(uint64_t ieee, const char* key, const char* value_json) {
    if (!s_enabled || !key || !value_json || key[0] == '_') return;
    // Heard from, also while the broker is away (else a long outage would publish every battery device offline at
    // the reconnect): the bridge task notices a timed-out device is back. A device timer's on_at / off_at
    // (on_at_<gang>, off_at_<gang>) is the hub's own news, not the device's.
    Published* s = slot_for(ieee, false);
    if (s && !zcl_attr_key_is_timer_read(key)) s->last_seen_s = now_s();
    if (!mqtt_gw_is_connected()) return;   // the bridge sends every value again once it is connected
    if (s) s->live = true;                 // before the publish: publish_attrs looks at it after its own
    if (!publish_value(ieee, key, value_json, false) && s) s->resend = true;
}

bool ha_bridge_on_mqtt_rx(const char* topic, int topic_len, const char* data, int data_len) {
    // Discovery on or off: `/set` is how anyone drives a device over MQTT, not only Home
    // Assistant (research 2026-11-18 A12). The bridge task runs either way.
    if (!topic || topic_len <= 0) return false;
    uint64_t ieee = 0;
    char key[ATTR_KEY_MAX];
    if (!ha::parse_command_topic(topic, static_cast<size_t>(topic_len), mqtt_gw_get_root_topic(),
                                 &ieee, key, sizeof(key)))
        return false;
    // A value up to ZHAC_TEXT_MAX - 1 bytes (C10: an object as its JSON text), quoted with its escapes doubling
    // it: a long one in PSRAM, not on the MQTT task's stack. A longer payload is dropped, never cut: no converter
    // gets more than ZHAC_TEXT_MAX - 1 bytes (C10 fix round 1, I2).
    const size_t len = data_len > 0 ? static_cast<size_t>(data_len) : 0;
    if (len >= ZHAC_TEXT_MAX) {   // ours, but unusable: drop it
        ESP_LOGW(TAG, "command %s dropped: %u bytes, %u at most", key, static_cast<unsigned>(len),
                 static_cast<unsigned>(ZHAC_TEXT_MAX - 1));
        return true;
    }
    if (!key[0]) {   // <root>/devices/<IEEE>/set: one set message, a JSON object handed on as it came (W6-T2)
        const char* p = data ? data : "";
        size_t n = len;
        while (n && isspace(static_cast<unsigned char>(p[0]))) { p++; n--; }
        while (n && isspace(static_cast<unsigned char>(p[n - 1]))) n--;
        // z2m maps a plain state word to {"state": word} (fix round 1, review M6).
        static constexpr const char* kWords[] = {"on", "off", "toggle", "open", "close", "stop", "lock", "unlock"};
        bool word = false;
        for (const char* w : kWords) word = word || (strlen(w) == n && strncasecmp(p, w, n) == 0);
        if (!word && (n < 2 || p[0] != '{' || p[n - 1] != '}')) {
            ESP_LOGW(TAG, "device set message dropped: not a JSON object");
            return true;
        }
        char* obj = static_cast<char*>(ext_alloc(n + 13));   // {"state":"…"} around a word
        if (!obj) return true;
        if (word) snprintf(obj, n + 13, "{\"state\":\"%.*s\"}", static_cast<int>(n), p);
        else { memcpy(obj, p, n); obj[n] = '\0'; }
        if (!post(Op::Command, ieee, key, obj)) ESP_LOGW(TAG, "command queue full, dropped a set message");
        heap_caps_free(obj);
        return true;
    }
    char small[kValueJsonCap];
    const size_t cap = 2 * len + 3;
    char* value = cap <= sizeof(small) ? small : static_cast<char*>(ext_alloc(cap));
    const bool ok = value && ha::command_value_json(data ? data : "", len, value, cap <= sizeof(small) ? sizeof(small) : cap);
    if (ok && !post(Op::Command, ieee, key, value)) ESP_LOGW(TAG, "command queue full, dropped %s", key);
    if (value != small) heap_caps_free(value);
    return true;   // ours; unusable ones are dropped
}
