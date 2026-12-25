// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The part of esp-mqtt's API that mqtt_gw.cpp uses; mqtt_gw_host.h has the client and its brokers.
#pragma once
#include <cstdint>
#include "esp_err.h"

typedef const char* esp_event_base_t;
typedef struct FakeClient* esp_mqtt_client_handle_t;
enum esp_mqtt_event_id_t {
    MQTT_EVENT_ANY = -1, MQTT_EVENT_ERROR = 0, MQTT_EVENT_CONNECTED, MQTT_EVENT_DISCONNECTED, MQTT_EVENT_DATA
};
struct esp_mqtt_error_codes_t { int error_type; };
struct esp_mqtt_event_t {
    char* data;
    int   data_len, total_data_len;
    char* topic;
    int   topic_len;
    esp_mqtt_error_codes_t* error_handle;
};
typedef esp_mqtt_event_t* esp_mqtt_event_handle_t;
struct esp_mqtt_client_config_t {
    struct {
        struct { const char* uri; } address;
        struct { esp_err_t (*crt_bundle_attach)(void*); } verification;
    } broker;
    struct { const char* client_id; } credentials;
    struct { struct { const char *topic, *msg; int msg_len, qos, retain; } last_will; } session;
    struct { int stack_size; } task;
    struct { int size, out_size; } buffer;
};
esp_mqtt_client_handle_t esp_mqtt_client_init(const esp_mqtt_client_config_t*);
esp_err_t esp_mqtt_client_register_event(esp_mqtt_client_handle_t, esp_mqtt_event_id_t,
                                         void (*)(void*, esp_event_base_t, int32_t, void*), void*);
esp_err_t esp_mqtt_client_start(esp_mqtt_client_handle_t);
esp_err_t esp_mqtt_client_stop(esp_mqtt_client_handle_t);
esp_err_t esp_mqtt_client_destroy(esp_mqtt_client_handle_t);
int esp_mqtt_client_subscribe(esp_mqtt_client_handle_t, const char* topic, int qos);
int esp_mqtt_client_unsubscribe(esp_mqtt_client_handle_t, const char* topic);
int esp_mqtt_client_publish(esp_mqtt_client_handle_t, const char* topic, const char* data, int len, int qos, int retain);
