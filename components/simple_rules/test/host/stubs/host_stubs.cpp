// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Host-test shim implementations: FreeRTOS primitives (single-threaded)
// plus no-op stand-ins for the components simple_rules links against
// (rule_store, zigbee_pool, device_shadow, zhc_adapter, mqtt_gw,
// cron_parser). The rules engine + event_bus under test are the real code.
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/timers.h"
#include "freertos/task.h"

#include "rule_store.h"
#include "zigbee_pool.h"
#include "device_shadow.h"
#include "zhc_adapter.h"
#include "mqtt_gw.h"
#include "cron_parser.h"

#include <cstring>
#include <cstdlib>

// ── Queue: fixed-capacity FIFO ring ──────────────────────────────────────

struct StubQueue {
    uint8_t*     buf;
    UBaseType_t  length;
    UBaseType_t  item_size;
    UBaseType_t  count;
    UBaseType_t  head;   // next slot to receive from
};

static unsigned long s_receive_budget = 0;   // 0 = unlimited
static unsigned long s_receive_used   = 0;
static bool          s_runaway        = false;

void stub_queue_set_receive_budget(unsigned long n) {
    s_receive_budget = n;
    s_receive_used   = 0;
    s_runaway        = false;
}

bool stub_queue_runaway(void) { return s_runaway; }

static bool s_fail_next_create = false;

void stub_queue_fail_next_create(void) { s_fail_next_create = true; }

QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t item_size) {
    if (s_fail_next_create) { s_fail_next_create = false; return nullptr; }
    auto* q = static_cast<StubQueue*>(calloc(1, sizeof(StubQueue)));
    if (!q) return nullptr;
    q->buf = static_cast<uint8_t*>(calloc(length, item_size));
    if (!q->buf) { free(q); return nullptr; }
    q->length    = length;
    q->item_size = item_size;
    return q;
}

BaseType_t xQueueSend(QueueHandle_t q, const void* item, TickType_t ticks) {
    (void)ticks;
    if (!q || q->count == q->length) return pdFALSE;
    UBaseType_t tail = (q->head + q->count) % q->length;
    memcpy(q->buf + tail * q->item_size, item, q->item_size);
    q->count++;
    return pdTRUE;
}

BaseType_t xQueueOverwrite(QueueHandle_t q, const void* item) {
    if (!q || q->length != 1) return pdFALSE;   // FreeRTOS asserts this
    q->head  = 0;
    q->count = 0;
    return xQueueSend(q, item, 0);
}

BaseType_t xQueueReceive(QueueHandle_t q, void* item, TickType_t ticks) {
    (void)ticks;   // single-threaded: empty means empty, no waiting
    if (!q || q->count == 0) return pdFALSE;
    if (s_receive_budget != 0 && s_receive_used >= s_receive_budget) {
        // Queue still has events but the phase budget is spent — that is
        // the self-feeding wedge signature. Flag it and force the drain
        // loop to exit so the test can report instead of hanging.
        s_runaway = true;
        return pdFALSE;
    }
    s_receive_used++;
    memcpy(item, q->buf + q->head * q->item_size, q->item_size);
    q->head = (q->head + 1) % q->length;
    q->count--;
    return pdTRUE;
}

void vQueueDelete(QueueHandle_t q) {
    if (!q) return;
    free(q->buf);
    free(q);
}

// ── Semaphore: single-threaded, always succeeds ──────────────────────────

struct StubSemaphore { int depth; };
static int s_locks_held = 0;   // every mutex together, so the store model can tell a locked access

SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void) {
    return static_cast<SemaphoreHandle_t>(calloc(1, sizeof(StubSemaphore)));
}
BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t s, TickType_t ticks) {
    (void)ticks;
    if (s) { s->depth++; s_locks_held++; }
    return pdTRUE;
}
BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t s) {
    if (s && s->depth > 0) { s->depth--; s_locks_held--; }
    return pdTRUE;
}

// ── Timers: created, started and stopped, but never fire ─────────────────

struct StubTimer { void* id; bool running; TickType_t period; };
static StubTimer* s_timers_made[16];
static int        s_timers_n = 0;

TimerHandle_t xTimerCreate(const char* name, TickType_t period,
                           UBaseType_t auto_reload, void* timer_id,
                           TimerCallbackFunction_t cb) {
    (void)name; (void)auto_reload; (void)cb;
    auto* t = static_cast<StubTimer*>(calloc(1, sizeof(StubTimer)));
    if (t) { t->id = timer_id; t->period = period; }
    if (t && s_timers_n < 16) s_timers_made[s_timers_n++] = t;
    return t;
}
BaseType_t xTimerStart(TimerHandle_t t, TickType_t ticks) { (void)ticks; if (t) t->running = true; return pdTRUE; }
BaseType_t xTimerReset(TimerHandle_t t, TickType_t ticks) { (void)ticks; if (t) t->running = true; return pdTRUE; }
BaseType_t xTimerStop(TimerHandle_t t, TickType_t ticks) { (void)ticks; if (t) t->running = false; return pdTRUE; }
// FreeRTOS: changing the period of a dormant timer also starts it.
BaseType_t xTimerChangePeriod(TimerHandle_t t, TickType_t period, TickType_t ticks) {
    (void)ticks;
    if (t) { t->period = period; t->running = true; }
    return pdTRUE;
}
void* pvTimerGetTimerID(TimerHandle_t t) { return t ? t->id : nullptr; }

bool stub_timer_running(void* timer_id, TickType_t* period) {
    for (int i = 0; i < s_timers_n; i++) {
        if (s_timers_made[i]->id != timer_id) continue;
        if (period) *period = s_timers_made[i]->period;
        return s_timers_made[i]->running;
    }
    return false;
}

// ── Tasks: recorded, never run (keeps task_cron out of the test) ─────────

BaseType_t xTaskCreate(TaskFunction_t fn, const char* name, uint32_t stack_depth,
                       void* arg, UBaseType_t priority, TaskHandle_t* out_handle) {
    (void)fn; (void)name; (void)stack_depth; (void)arg; (void)priority;
    if (out_handle) *out_handle = nullptr;
    return pdPASS;
}
void vTaskDelay(TickType_t ticks) { (void)ticks; }

// ── rule_store: in-memory store model (P2-T18) ───────────────────────────
//
// The default behaviour is an empty store (matching the original stub). The
// id/capacity tests seed a fake persisted store via stub_rule_store_seed_id()
// so they can prove next_rule_id() derives from the WHOLE store, not just the
// simple_rules 64-entry cache.
static uint16_t s_store_ids[512];
static uint16_t s_store_n = 0;

// Capture the most recent slot handed to rule_store_mark_dirty so tests can
// assert exactly what simple_rules persisted — the id-only model above does not
// retain slot fields like `enabled`.
static RuleSlot s_last_dirty;
static bool     s_last_dirty_valid = false;
bool stub_rule_store_last_dirty(RuleSlot* out) {
    if (!s_last_dirty_valid) return false;
    if (out) *out = s_last_dirty;
    return true;
}

// Full slots written through rule_store_mark_dirty, so a reload
// (simple_rules_init / simple_rules_reload) sees the rules saved before it.
// Ids seeded with stub_rule_store_seed_id have no slot and stay out of
// load_all, which keeps the "persisted but not cached" model above intact.
static RuleSlot s_slots[64];
static uint16_t s_slot_n = 0;

void stub_rule_store_reset(void) { s_store_n = 0; s_slot_n = 0; s_last_dirty_valid = false; }
void stub_rule_store_seed_id(uint16_t id) {
    if (s_store_n < (uint16_t)(sizeof(s_store_ids) / sizeof(s_store_ids[0])))
        s_store_ids[s_store_n++] = id;
}
uint16_t stub_rule_store_count(void) { return s_store_n; }

// Loads and writes made with no mutex held: a read-modify-write outside the engine lock can lose a save
// that lands in between (review LU-06).
static int s_unlocked_io = 0;
int stub_rule_store_unlocked_io(void) { return s_unlocked_io; }

bool rule_store_load(uint16_t rule_id, RuleSlot* out) {
    if (s_locks_held == 0) s_unlocked_io++;
    for (uint16_t i = 0; i < s_slot_n; i++) {
        if (s_slots[i].rule_id == rule_id) {
            if (out) *out = s_slots[i];
            return true;
        }
    }
    for (uint16_t i = 0; i < s_store_n; i++) {
        if (s_store_ids[i] == rule_id) {
            if (out) { memset(out, 0, sizeof(*out)); out->rule_id = rule_id; }
            return true;
        }
    }
    return false;
}
uint16_t rule_store_load_all(RuleSlot* out, uint16_t max_count) {
    uint16_t n = s_slot_n < max_count ? s_slot_n : max_count;
    for (uint16_t i = 0; i < n; i++) out[i] = s_slots[i];
    return n;
}
void     rule_store_mark_dirty(const RuleSlot* slot) {
    if (s_locks_held == 0) s_unlocked_io++;
    // Record the create so a subsequent next_rule_id() sees it persisted,
    // mirroring the real writeback overlay being folded into rule_store_max_id.
    if (slot && !rule_store_load(slot->rule_id, nullptr)) stub_rule_store_seed_id(slot->rule_id);
    if (slot) { s_last_dirty = *slot; s_last_dirty_valid = true; }
    if (!slot) return;
    for (uint16_t i = 0; i < s_slot_n; i++)
        if (s_slots[i].rule_id == slot->rule_id) { s_slots[i] = *slot; return; }
    if (s_slot_n < 64) s_slots[s_slot_n++] = *slot;
}
void     rule_store_mark_delete(uint16_t rule_id) {
    for (uint16_t i = 0; i < s_slot_n; i++) {
        if (s_slots[i].rule_id == rule_id) { s_slots[i] = s_slots[--s_slot_n]; break; }
    }
    for (uint16_t i = 0; i < s_store_n; i++) {
        if (s_store_ids[i] == rule_id) {
            s_store_ids[i] = s_store_ids[--s_store_n];
            return;
        }
    }
}
uint16_t rule_store_max_id(void) {
    uint16_t m = 0;
    for (uint16_t i = 0; i < s_store_n; i++) if (s_store_ids[i] > m) m = s_store_ids[i];
    return m;
}
uint16_t rule_store_count(void) { return s_store_n; }

// ── zigbee_pool: seedable single-device pool (default empty) ──────────────
// Existing tests keep the empty behaviour; test_action_shadow/test_action_matrix
// seed device(s) so a rule's `zigbee.set` action and its friendly-name trigger
// can resolve. stub_pool_seed APPENDS (up to kPoolMax) — every test seeds once
// per binary, so append-once is identical to the old replace-once, while tests
// that need several devices (CODEX H-03: triggers must resolve, not wildcard)
// can seed more than one.
static constexpr uint16_t kPoolMax = 16;
static ZapDevice s_pool[kPoolMax];
static uint16_t  s_pool_n = 0;

void stub_pool_reset(void)              { s_pool_n = 0; }
void stub_pool_seed(const ZapDevice* d) { if (d && s_pool_n < kPoolMax) s_pool[s_pool_n++] = *d; }

void       zigbee_pool_lock() {}
void       zigbee_pool_unlock() {}
ZapDevice* pool_find_by_ieee(uint64_t ieee) {
    for (uint16_t i = 0; i < s_pool_n; i++)
        if (s_pool[i].ieee_addr == ieee) return &s_pool[i];
    return nullptr;
}
ZapDevice* pool_all()   { return s_pool_n ? s_pool : nullptr; }
uint16_t   pool_count() { return s_pool_n; }

// ── device_shadow: seedable attribute cache; records optimistic writes ────
// Empty by default (every existing test). stub_shadow_set() plays the part of
// the real shadow, which holds a device's last report (restored from flash at
// boot) — the edge-trigger tests seed it to check that (re)loads start from it.
static constexpr int kShadowMax = 32;
static uint64_t   s_shadow_ieee[kShadowMax];
static ShadowAttr s_shadow_attr[kShadowMax];
static int        s_shadow_n = 0;

void stub_shadow_clear(void) { s_shadow_n = 0; }
void stub_shadow_set(uint64_t ieee, const char* key, uint8_t vt, int32_t iv, const char* sv) {
    int i = 0;
    while (i < s_shadow_n && !(s_shadow_ieee[i] == ieee && strcmp(s_shadow_attr[i].key, key) == 0)) i++;
    if (i == s_shadow_n) { if (s_shadow_n == kShadowMax) return; s_shadow_n++; }
    ShadowAttr a{};
    strncpy(a.key, key, ATTR_KEY_MAX - 1);
    a.val_type = vt;
    if (vt == VAL_STR) strncpy(a.str_val, sv ? sv : "", ATTR_STR_MAX - 1);
    else a.int_val = iv;
    s_shadow_ieee[i] = ieee;
    s_shadow_attr[i] = a;
}

uint8_t device_shadow_get_attrs(uint64_t ieee, ShadowAttr* out, uint8_t max_count) {
    (void)ieee; (void)out; (void)max_count;
    return 0;
}

bool device_shadow_get_attr(uint64_t ieee, const char* key, ShadowAttr* out) {
    for (int i = 0; i < s_shadow_n; i++) {
        if (s_shadow_ieee[i] == ieee && strcmp(s_shadow_attr[i].key, key) == 0) {
            if (out) *out = s_shadow_attr[i];
            return true;
        }
    }
    return false;
}

// Recorder for the optimistic write the rule engine performs after a
// successful zigbee.set (mirrors the webui SET_ATTRIBUTE path).
static int      s_opt_count = 0;
static uint64_t s_opt_ieee  = 0;
static char     s_opt_key[32] = {0};
static uint8_t  s_opt_vt    = 0;
static int32_t  s_opt_val   = 0;

void        stub_shadow_opt_reset(void) { s_opt_count = 0; s_opt_ieee = 0;
                                          s_opt_key[0] = '\0'; s_opt_vt = 0; s_opt_val = 0; }
int         stub_shadow_opt_count(void) { return s_opt_count; }
uint64_t    stub_shadow_opt_ieee(void)  { return s_opt_ieee; }
const char* stub_shadow_opt_key(void)   { return s_opt_key; }
uint8_t     stub_shadow_opt_vt(void)    { return s_opt_vt; }
int32_t     stub_shadow_opt_val(void)   { return s_opt_val; }

void device_shadow_update_optimistic_text(uint64_t, const char*, const char*, bool) {}
// device_cmd asks for the device's default fade on every send; no rule test sets one.
uint16_t device_shadow_get_transition_ds(uint64_t) { return 0xFFFF; }
void device_shadow_update_optimistic(uint64_t ieee, const char* key,
                                     uint8_t val_type, int32_t int_val) {
    s_opt_count++;
    s_opt_ieee = ieee;
    strncpy(s_opt_key, key ? key : "", sizeof(s_opt_key) - 1);
    s_opt_key[sizeof(s_opt_key) - 1] = '\0';
    s_opt_vt  = val_type;
    s_opt_val = int_val;
}

// device_cmd mirrors a light's colour and white as the adapter says the light
// will report them; no rule test writes a colour, so these record nothing.
void device_shadow_update_optimistic_str(uint64_t, const char*, const char*) {}
extern "C" bool zhac_adapter_color_state(uint64_t, const char*, const char*, char* hex, const char** mode) {
    hex[0] = '\0'; *mode = nullptr; return false;
}
extern "C" int32_t zhac_adapter_color_temp_sent(uint64_t, const char*, const char*, double) { return -1; }
extern "C" int32_t zhac_adapter_color_temp_text_sent(uint64_t, const char*, const char*, const char*) { return -1; }
extern "C" bool zhac_adapter_key_is_state(uint64_t, const char*, const char*, const char*) { return false; }

// C10 fix round 1 (M1): a state-only write. zhac_adapter_last_send_kept answers true once after
// stub_adapter_kept_next(true); device_cmd then keeps the value through device_shadow_process_ieee,
// which publishes it as ZCL_ATTR as the real shadow does.
#include "event_bus.h"
static bool s_kept_next = false, s_kept_always = false;
static int  s_keeps = 0;   // values device_shadow_keep published
void stub_adapter_kept_next(bool k) { s_kept_next = k; }
void stub_adapter_kept_always(bool k) { s_kept_always = k; }
int  stub_keeps(void) { return s_keeps; }
extern "C" bool zhac_adapter_last_send_kept(void) {
    const bool k = s_kept_next || s_kept_always;
    s_kept_next = false;
    return k;
}
bool device_shadow_text_put(uint64_t, const char*, const char* text, size_t len, char* slot, bool) {
    if (len >= ATTR_STR_MAX) return false;
    memcpy(slot, text, len);
    slot[len] = '\0';
    return true;
}
// As the real one: nothing when the shadow already holds the value, else stored and published as ZCL_ATTR with
// its hop.
void stub_shadow_set(uint64_t ieee, const char* key, uint8_t vt, int32_t iv, const char* sv);
bool device_shadow_get_attr(uint64_t ieee, const char* key, ShadowAttr* out);
bool device_shadow_keep(uint64_t ieee, const ZclAttribute* a) {
    ShadowAttr cur{};
    if (device_shadow_get_attr(ieee, a->key, &cur) && cur.val_type == a->val_type &&
        (a->val_type == VAL_STR ? strncmp(cur.str_val, a->str_val, ATTR_STR_MAX) == 0 : cur.int_val == a->int_val))
        return false;
    stub_shadow_set(ieee, a->key, a->val_type, a->int_val, a->str_val);
    s_keeps++;
    Event ev{};
    ev.type = EventType::ZCL_ATTR;
    auto& ze = *reinterpret_cast<ZclAttrEvent*>(ev.data);
    ze.ieee = ieee;
    ze.val_type = a->val_type;
    ze.hop = a->hop;
    memcpy(ze.key, a->key, ATTR_KEY_MAX);
    memcpy(ze.str_val, a->str_val, ATTR_STR_MAX);
    event_bus_publish(ev);
    return true;
}

// ── zhc_adapter / mqtt_gw: sinks ─────────────────────────────────────────
// Send result is settable so a test can exercise the failure path (no
// optimistic shadow write when the command never went out).
static bool s_send_result = true;
void stub_adapter_send_set_result(bool r) { s_send_result = r; }

static double s_last_float = 0.0;
static int    s_float_sends = 0;
double stub_adapter_last_float() { return s_last_float; }
int    stub_adapter_float_sends() { return s_float_sends; }
bool zhac_adapter_send_float(uint64_t ieee, const char* model_id,
                             const char* manufacturer_name,
                             uint16_t nwk_addr, uint8_t dst_endpoint,
                             const char* key, double value, uint16_t transition_ds) {
    (void)ieee; (void)model_id; (void)manufacturer_name;
    (void)nwk_addr; (void)dst_endpoint; (void)key; (void)transition_ds;
    s_last_float = value; s_float_sends++;
    return s_send_result;
}

bool zhac_adapter_send_bool(uint64_t ieee, const char* model_id, const char* manufacturer_name,
                            uint16_t nwk_addr, uint8_t dst_endpoint, const char* key, bool value,
                            uint16_t transition_ds) {
    (void)ieee; (void)model_id; (void)manufacturer_name; (void)nwk_addr; (void)dst_endpoint; (void)key; (void)value;
    (void)transition_ds;
    return s_send_result;
}
static char s_last_str_key[32] = "";
static char s_last_str[128] = "";   // a zigbee.set value runs to ATTR_STR_MAX - 1
static int  s_str_sends = 0;
const char* stub_adapter_last_str_key() { return s_last_str_key; }
const char* stub_adapter_last_str() { return s_last_str; }
int         stub_adapter_str_sends() { return s_str_sends; }
bool zhac_adapter_send_string(uint64_t ieee, const char* model_id, const char* manufacturer_name,
                              uint16_t nwk_addr, uint8_t dst_endpoint, const char* key, const char* value,
                              uint16_t transition_ds) {
    (void)ieee; (void)model_id; (void)manufacturer_name; (void)nwk_addr; (void)dst_endpoint; (void)transition_ds;
    snprintf(s_last_str_key, sizeof(s_last_str_key), "%s", key ? key : "");
    snprintf(s_last_str, sizeof(s_last_str), "%s", value ? value : "");
    s_str_sends++;
    return s_send_result;
}
bool zhac_adapter_send_number(uint64_t ieee, const char* model_id, const char* manufacturer_name,
                              uint16_t nwk_addr, uint8_t dst_endpoint, const char* key, double value,
                              uint16_t transition_ds) {
    (void)ieee; (void)model_id; (void)manufacturer_name; (void)nwk_addr; (void)dst_endpoint; (void)key; (void)value;
    (void)transition_ds;
    return s_send_result;
}
bool zhac_adapter_send_uint(uint64_t ieee, const char* model_id,
                            const char* manufacturer_name,
                            uint16_t nwk_addr, uint8_t dst_endpoint,
                            const char* key, uint64_t value, uint16_t transition_ds) {
    (void)ieee; (void)model_id; (void)manufacturer_name;
    (void)nwk_addr; (void)dst_endpoint; (void)key; (void)value; (void)transition_ds;
    return s_send_result;
}

static char s_last_payload[128] = "";
const char* stub_mqtt_last_payload() { return s_last_payload; }
bool mqtt_gw_publish(const char* topic, const char* payload, size_t payload_len,
                     int qos, bool retain) {
    (void)topic; (void)qos; (void)retain;
    snprintf(s_last_payload, sizeof(s_last_payload), "%.*s", (int)payload_len, payload ? payload : "");
    return true;
}

// ── cron_parser: nothing ever matches ────────────────────────────────────

bool cron_parse(const char* expr, CronExpr& out) { (void)expr; (void)out; return false; }
bool cron_matches(const CronExpr& expr, time_t t) { (void)expr; (void)t; return false; }
