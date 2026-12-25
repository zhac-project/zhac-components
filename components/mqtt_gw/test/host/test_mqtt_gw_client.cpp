// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// What the broker says about the hub when its MQTT client is stopped, restarted or loses the link.
#include "mqtt_gw_host.h"

static std::string availability(const char* broker, const char* root) {
    auto& r = g_brokers[broker].retained;
    auto it = r.find(std::string(root) + "/availability");
    return it == r.end() ? "" : it->second;
}

int main() {
    printf("test_mqtt_gw_client (availability over stop, restart and a new root)\n");
    const char* a = "mqtt://a:1883";
    const char* b = "mqtt://b:1883";
    mqtt_gw_init();
    mqtt_gw_configure(a, "zhac", "hub");
    mqtt_gw_subscribe("zhac/#", 0);
    mqtt_gw_start();
    CHECK(!mqtt_gw_is_connected(), "started, not connected yet");
    broker_accepts();
    CHECK(mqtt_gw_is_connected() && availability(a, "zhac") == "online", "connected: online");
    link_breaks();
    CHECK(!mqtt_gw_is_connected() && availability(a, "zhac") == "offline", "link broken: the last will says offline");
    broker_accepts();
    CHECK(availability(a, "zhac") == "online", "back: online");

    mqtt_gw_stop();
    CHECK(availability(a, "zhac") == "offline", "switched off: offline, though the goodbye keeps the last will back");
    CHECK(!mqtt_gw_is_connected() && !mqtt_gw_is_active() && g_clients == 0, "  and the client is gone");
    mqtt_gw_stop();
    mqtt_gw_configure(a, "zhac", "hub");
    mqtt_gw_start();
    mqtt_gw_stop();
    CHECK(g_clients == 0, "stopping twice, or before it connected, is fine");

    // A new root topic, while connected
    mqtt_gw_configure(a, "zhac", "hub");
    mqtt_gw_start();
    broker_accepts();
    const uint32_t before = mqtt_gw_connections();
    mqtt_gw_set_root_topic("zhac/");
    CHECK(mqtt_gw_is_connected() && availability(a, "zhac") == "online", "the same root again: nothing happens");
    mqtt_gw_set_root_topic("home");
    mqtt_gw_subscribe("home/#", 0);            // mqtt_glue does this after a change
    CHECK(availability(a, "zhac") == "offline", "a new root: offline on the old one");
    CHECK(!mqtt_gw_is_connected(), "  the client connects anew");
    broker_accepts();
    CHECK(availability(a, "home") == "online" && mqtt_gw_connections() == before + 1, "  online on the new one");
    CHECK(g_brokers[a].filters.count("home/#") == 1, "  listening there");
    link_breaks();
    CHECK(availability(a, "home") == "offline", "  with the last will there");
    broker_accepts();

    // Another broker
    mqtt_gw_set_broker_url(b);
    CHECK(availability(a, "home") == "offline", "a new broker: offline on the old one");
    CHECK(!mqtt_gw_is_connected(), "  not connected until the new one answers");
    broker_accepts();
    CHECK(availability(b, "home") == "online", "  online on the new one");

    // The address comes back: the client is replaced after 5 s
    mqtt_gw_on_sta_up();
    CHECK(!mqtt_gw_is_connected() && !mqtt_gw_is_active(), "a new address: not connected while the client is away");
    run_timers();
    broker_accepts();
    CHECK(mqtt_gw_is_connected() && g_clients == 1, "  and connected again");

    // 20 failures in a row: the worker ends the client, a timer brings it back
    link_breaks();
    for (int i = 1; i < 20; i++) s_client->handler(nullptr, "", MQTT_EVENT_DISCONNECTED, nullptr);
    run_worker();
    CHECK(!mqtt_gw_is_active() && !mqtt_gw_is_connected() && g_clients == 0, "20 failures: the client is ended");
    run_timers();
    broker_accepts();
    CHECK(mqtt_gw_is_connected(), "  and started again after the pause");
    mqtt_gw_stop();

    printf("%s (%d failed)\n", s_failures ? "FAILED" : "ALL PASS", s_failures);
    return s_failures ? 1 : 0;
}
