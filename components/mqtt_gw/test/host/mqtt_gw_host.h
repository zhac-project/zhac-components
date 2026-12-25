// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The real mqtt_gw.cpp for the host tests, its static functions included, over an esp-mqtt client and brokers that
// behave as the hub's do where it matters: a broker keeps retained messages, and it publishes the last will only when
// a connection breaks, not when the client says goodbye (esp_mqtt_client_stop on a connected client does).
#pragma once
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <string>

#include "freertos/queue.h"
UBaseType_t uxQueueSpacesAvailable(QueueHandle_t);
#define tskIDLE_PRIORITY 0

#include "../../mqtt_gw.cpp"

static int s_failures = 0;
#define CHECK(cond, msg) do {                                              \
    if (!(cond)) { s_failures++; printf("  FAIL: %s\n", msg); }            \
    else         { printf("  ok:   %s\n", msg); }                          \
} while (0)

// ── The brokers, by URL, and the client ───────────────────────────────────
struct Broker { std::map<std::string, std::string> retained; std::set<std::string> filters; };
static std::map<std::string, Broker> g_brokers;
struct FakeClient {
    std::string uri, id, will_topic, will;
    void (*handler)(void*, esp_event_base_t, int32_t, void*) = nullptr;
    bool running = false, connected = false;
    Broker& broker() { return g_brokers[uri]; }
    void keep(const std::string& t, const std::string& v) {
        if (v.empty()) broker().retained.erase(t); else broker().retained[t] = v;
    }
};
static int g_clients = 0;   // alive
static int g_locks = 0;     // s_client_mtx: held now

esp_mqtt_client_handle_t esp_mqtt_client_init(const esp_mqtt_client_config_t* c) {
    g_clients++;
    auto* f = new FakeClient;
    f->uri = c->broker.address.uri;
    f->id  = c->credentials.client_id;
    if (c->session.last_will.topic) {
        f->will_topic = c->session.last_will.topic;
        f->will = std::string(c->session.last_will.msg, c->session.last_will.msg_len);
    }
    return f;
}
esp_err_t esp_mqtt_client_register_event(esp_mqtt_client_handle_t c, esp_mqtt_event_id_t,
                                         void (*h)(void*, esp_event_base_t, int32_t, void*), void*) {
    c->handler = h;
    return ESP_OK;
}
esp_err_t esp_mqtt_client_start(esp_mqtt_client_handle_t c) { c->running = true; return ESP_OK; }
esp_err_t esp_mqtt_client_stop(esp_mqtt_client_handle_t c) {   // connected: a DISCONNECT goes first, so no last will
    c->running = c->connected = false;
    return ESP_OK;
}
esp_err_t esp_mqtt_client_destroy(esp_mqtt_client_handle_t c) { delete c; g_clients--; return ESP_OK; }
int esp_mqtt_client_subscribe(esp_mqtt_client_handle_t c, const char* t, int) {
    if (!c->connected) return -1;
    c->broker().filters.insert(t);
    return 1;
}
int esp_mqtt_client_unsubscribe(esp_mqtt_client_handle_t c, const char* t) {
    if (!c->connected) return -1;
    c->broker().filters.erase(t);
    return 1;
}
int esp_mqtt_client_publish(esp_mqtt_client_handle_t c, const char* t, const char* d, int n, int, int retain) {
    if (!c->connected) return -1;
    if (retain) c->keep(t, std::string(d, n > 0 ? n : 0));
    return 1;
}
static void broker_accepts() {
    if (!s_client || !s_client->running || s_client->connected) return;
    s_client->connected = true;
    s_client->handler(nullptr, "", MQTT_EVENT_CONNECTED, nullptr);
}
[[maybe_unused]] static void link_breaks() {
    s_client->connected = false;
    s_client->keep(s_client->will_topic, s_client->will);
    s_client->handler(nullptr, "", MQTT_EVENT_DISCONNECTED, nullptr);
}

// ── FreeRTOS, esp_timer, TLS ──────────────────────────────────────────────
struct Queue { size_t depth, item; std::deque<std::string> q; };
QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t item) { return new Queue{len, item, {}}; }
void          vQueueDelete(QueueHandle_t q) { delete static_cast<Queue*>(q); }
UBaseType_t   uxQueueSpacesAvailable(QueueHandle_t h) {
    auto* q = static_cast<Queue*>(h);
    return static_cast<UBaseType_t>(q->depth - q->q.size());
}
BaseType_t xQueueSend(QueueHandle_t h, const void* item, TickType_t) {
    auto* q = static_cast<Queue*>(h);
    if (q->q.size() >= q->depth) return pdFALSE;
    q->q.emplace_back(static_cast<const char*>(item), q->item);
    return pdTRUE;
}
struct Idle {};   // the worker has nothing to do
BaseType_t xQueueReceive(QueueHandle_t h, void* item, TickType_t) {
    auto* q = static_cast<Queue*>(h);
    if (q->q.empty()) throw Idle{};
    memcpy(item, q->q.front().data(), q->item);
    q->q.pop_front();
    return pdTRUE;
}
[[maybe_unused]] static void run_worker() { try { mqtt_pub_worker(nullptr); } catch (Idle&) {} }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &g_locks; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t, TickType_t) {
    if (g_locks++) { printf("  FAIL: s_client_mtx taken twice: a deadlock on the hub\n"); exit(1); }
    return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t) { g_locks--; return pdTRUE; }
BaseType_t xTaskCreate(void (*)(void*), const char*, uint32_t, void*, UBaseType_t, TaskHandle_t*) { return pdPASS; }
static std::set<esp_timer_handle_t> g_due;
esp_err_t esp_timer_create(const esp_timer_create_args_t* a, esp_timer_handle_t* t) {
    *t = new (void (*)(void*))(a->callback);
    return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t) { g_due.insert(t); return ESP_OK; }
esp_err_t esp_timer_stop(esp_timer_handle_t t) { g_due.erase(t); return ESP_OK; }
[[maybe_unused]] static void run_timers() {
    const auto due = std::move(g_due);
    g_due.clear();
    for (auto t : due) (*t)(nullptr);
}
void      zap_tls_set_broker_pin(const uint8_t*) {}
esp_err_t zap_tls_attach_broker(void*) { return ESP_OK; }

// Takes the oldest queued message: "<qos> <topic>", or "" when nothing is queued.
[[maybe_unused]] static std::string take_queued() {
    PubItem* item = nullptr;
    try { xQueueReceive(s_pubq, &item, 0); } catch (Idle&) { return ""; }
    const std::string s = std::to_string(item->qos) + " " + item->topic;
    free(item->topic);
    free(item->payload);
    free(item);
    return s;
}
