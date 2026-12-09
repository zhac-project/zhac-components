// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Pins what ZHAC tells Home Assistant: which entity each expose becomes, the
// topics it uses, and the payload conversions both directions.
#include "ha_discovery.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "ArduinoJson.h"

static int g_fail = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); g_fail++; } } while (0)

struct Entity { std::string component, topic; JsonDocument cfg; };
static std::map<std::string, Entity> g_out;   // keyed by unique_id

static int g_too_long = 0;   // configs past the payload cap: emitted without a payload, not sent
static void collect(const char* component, const char* topic, const char* payload, void*) {
    if (!payload) { g_too_long++; return; }
    Entity e;
    e.component = component;
    e.topic = topic;
    if (deserializeJson(e.cfg, payload)) { std::printf("FAIL: invalid JSON for %s\n", topic); g_fail++; return; }
    // Entities by unique_id; configs without one (device triggers) by their topic.
    const char* uid = e.cfg["unique_id"];
    const std::string id = uid ? uid : e.topic;
    g_out[id] = std::move(e);
}

static const ha::Context kCtx{"homeassistant", "zhac", "zhac"};

static bool g_passive = false;
static int build(const char* name, const char* vendor, const char* model, const char* exposes,
                 uint64_t ieee = 0x00158D0007A1B2C3ULL, bool battery = false) {
    g_out.clear();
    return ha::build_device({ieee, name, vendor, model, exposes, battery}, kCtx, collect, nullptr, &g_passive,
                            nullptr, 0);
}
static bool has(JsonArrayConst a, const char* v) {
    for (JsonVariantConst x : a) if (x.is<const char*>() && std::string(x.as<const char*>()) == v) return true;
    return false;
}

static const Entity* get(const char* uid) {
    auto it = g_out.find(uid);
    return it == g_out.end() ? nullptr : &it->second;
}

static void test_sensors_and_binary() {
    const char* exposes = R"([
        {"name":"occupancy","type":"binary","access":1},
        {"name":"contact","type":"binary","access":1},
        {"name":"temperature","type":"numeric","access":1,"unit":"°C"},
        {"name":"battery","type":"numeric","access":1,"unit":"%","category":"diagnostic"},
        {"name":"illuminance","type":"numeric","access":1,"unit":"lux"}
    ])";
    CHECK(build("hallway_motion", "Aqara", "RTCGQ11LM", exposes) == 5);

    const Entity* occ = get("zhac_00158d0007a1b2c3_occupancy");
    CHECK(occ && occ->component == "binary_sensor");
    CHECK(occ && occ->topic == "homeassistant/binary_sensor/zhac_00158d0007a1b2c3_occupancy/config");
    CHECK(occ && std::string(occ->cfg["state_topic"]) == "zhac/devices/00158D0007A1B2C3/occupancy");
    CHECK(occ && std::string(occ->cfg["device_class"]) == "occupancy");
    CHECK(occ && std::string(occ->cfg["payload_on"]) == "1");
    // has a battery expose: hub topic AND its own availability topic
    CHECK(g_passive);
    CHECK(occ && occ->cfg["availability_topic"].isNull());
    CHECK(occ && std::string(occ->cfg["availability"][0]["topic"]) == "zhac/availability");
    CHECK(occ && std::string(occ->cfg["availability"][1]["topic"]) == "zhac/devices/00158D0007A1B2C3/availability");
    CHECK(occ && std::string(occ->cfg["availability_mode"]) == "all");
    CHECK(occ && std::string(occ->cfg["name"]) == "Occupancy");
    CHECK(occ && !occ->cfg["command_topic"].is<const char*>());
    CHECK(occ && std::string(occ->cfg["device"]["identifiers"][0]) == "zhac_00158d0007a1b2c3");
    CHECK(occ && std::string(occ->cfg["device"]["name"]) == "hallway_motion");
    CHECK(occ && std::string(occ->cfg["device"]["manufacturer"]) == "Aqara");
    CHECK(occ && std::string(occ->cfg["device"]["model"]) == "RTCGQ11LM");
    CHECK(occ && std::string(occ->cfg["device"]["via_device"]) == "zhac_bridge_zhac");

    // contact=true is CLOSED (zigbee2mqtt semantics); HA's door is on=open.
    const Entity* con = get("zhac_00158d0007a1b2c3_contact");
    CHECK(con && std::string(con->cfg["device_class"]) == "door");
    CHECK(con && std::string(con->cfg["payload_on"]) == "0");
    CHECK(con && std::string(con->cfg["payload_off"]) == "1");

    const Entity* t = get("zhac_00158d0007a1b2c3_temperature");
    CHECK(t && t->component == "sensor");
    CHECK(t && std::string(t->cfg["device_class"]) == "temperature");
    CHECK(t && std::string(t->cfg["unit_of_measurement"]) == "°C");
    CHECK(t && std::string(t->cfg["state_class"]) == "measurement");

    const Entity* b = get("zhac_00158d0007a1b2c3_battery");
    CHECK(b && std::string(b->cfg["entity_category"]) == "diagnostic");
    CHECK(b && std::string(b->cfg["device_class"]) == "battery");

    // A unit HA does not accept for the class: keep the unit, drop the class.
    const Entity* lux = get("zhac_00158d0007a1b2c3_illuminance");
    CHECK(lux && lux->cfg["device_class"].isNull());
    CHECK(lux && std::string(lux->cfg["unit_of_measurement"]) == "lux");
}

// A channel of a binary key (z2m's `_alarm_<n>`, an endpoint label) takes the base key's class, one entity per
// channel; a different property that starts with the base takes none.
static void test_channel_binary_classes() {
    const char* exposes = R"([
        {"name":"water_leak_alarm_1","type":"binary","access":1},
        {"name":"water_leak_alarm_2","type":"binary","access":1},
        {"name":"contact_l1","type":"binary","access":1},
        {"name":"occupancy_left","type":"binary","access":1},
        {"name":"battery_low_1","type":"binary","access":1},
        {"name":"water_leak_alarm_control","type":"binary","access":1},
        {"name":"vibration_detection","type":"binary","access":1},
        {"name":"smoke_alarm_silenced","type":"binary","access":1}
    ])";
    CHECK(build("leak_ctrl", "Pulsar", "LPC-V1", exposes) == 8);
    const Entity* w1 = get("zhac_00158d0007a1b2c3_water_leak_alarm_1");
    const Entity* w2 = get("zhac_00158d0007a1b2c3_water_leak_alarm_2");
    CHECK(w1 && w1->component == "binary_sensor" && std::string(w1->cfg["device_class"]) == "moisture");
    CHECK(w2 && std::string(w2->cfg["device_class"]) == "moisture" && std::string(w2->cfg["payload_on"]) == "1");
    const Entity* c1 = get("zhac_00158d0007a1b2c3_contact_l1");
    CHECK(c1 && std::string(c1->cfg["device_class"]) == "door" && std::string(c1->cfg["payload_on"]) == "0");
    const Entity* left = get("zhac_00158d0007a1b2c3_occupancy_left");
    CHECK(left && std::string(left->cfg["device_class"]) == "occupancy");
    const Entity* bl = get("zhac_00158d0007a1b2c3_battery_low_1");
    CHECK(bl && std::string(bl->cfg["device_class"]) == "battery");
    for (const char* uid : {"zhac_00158d0007a1b2c3_water_leak_alarm_control", "zhac_00158d0007a1b2c3_vibration_detection",
                            "zhac_00158d0007a1b2c3_smoke_alarm_silenced"}) {
        const Entity* e = get(uid);
        CHECK(e && e->cfg["device_class"].isNull() && std::string(e->cfg["payload_on"]) == "1");
    }
    // A sensor's channels take its class too (temperature_l1, power_2); its unit still has to fit.
    CHECK(build("meter", "", "", R"([
        {"name":"temperature_l1","type":"numeric","access":1,"unit":"°C"},
        {"name":"power_2","type":"numeric","access":1,"unit":"W"},
        {"name":"energy_left","type":"numeric","access":1,"unit":"kWh"},
        {"name":"humidity_1","type":"numeric","access":1,"unit":"lux"},
        {"name":"temperature_max","type":"numeric","access":1,"unit":"°C"}
    ])") == 5);
    const Entity* t1 = get("zhac_00158d0007a1b2c3_temperature_l1");
    CHECK(t1 && std::string(t1->cfg["device_class"]) == "temperature" && std::string(t1->cfg["state_class"]) == "measurement");
    const Entity* p2 = get("zhac_00158d0007a1b2c3_power_2");
    CHECK(p2 && std::string(p2->cfg["device_class"]) == "power");
    const Entity* el = get("zhac_00158d0007a1b2c3_energy_left");
    CHECK(el && std::string(el->cfg["device_class"]) == "energy" && std::string(el->cfg["state_class"]) == "total_increasing");
    CHECK(get("zhac_00158d0007a1b2c3_humidity_1") && get("zhac_00158d0007a1b2c3_humidity_1")->cfg["device_class"].isNull());
    CHECK(get("zhac_00158d0007a1b2c3_temperature_max") && get("zhac_00158d0007a1b2c3_temperature_max")->cfg["device_class"].isNull());
}

static void test_light() {
    const char* exposes = R"([
        {"name":"state","type":"binary","access":3},
        {"name":"brightness","type":"numeric","access":3,"value_min":0,"value_max":254},
        {"name":"color_temp","type":"numeric","access":3,"unit":"mired","value_min":250,"value_max":454}
    ])";
    CHECK(build("living_room_lamp", "IKEA", "LED1836G9", exposes, 0x000B57FFFE8C4D21ULL) == 1);
    const Entity* l = get("zhac_000b57fffe8c4d21_light");
    CHECK(l && l->component == "light");
    CHECK(l && l->cfg["name"].isNull());   // the device's own name
    CHECK(l && std::string(l->cfg["command_topic"]) == "zhac/devices/000B57FFFE8C4D21/state/set");
    CHECK(l && std::string(l->cfg["brightness_command_topic"]) == "zhac/devices/000B57FFFE8C4D21/brightness/set");
    CHECK(l && l->cfg["brightness_scale"].as<int>() == 254);
    CHECK(l && std::string(l->cfg["color_temp_state_topic"]) == "zhac/devices/000B57FFFE8C4D21/color_temp");
    CHECK(l && l->cfg["min_mireds"].as<int>() == 250);
    CHECK(l && l->cfg["max_mireds"].as<int>() == 454);
    CHECK(l && l->cfg["xy_command_topic"].isNull() && l->cfg["hs_command_topic"].isNull());

    // A light per channel (a 2-gang dimmer: state_l1 + brightness_l1, ...), each on its own topics; a channel
    // with no brightness stays a switch, a setting that starts with brightness stays a number.
    const char* gangs = R"([
        {"name":"state_l1","type":"binary","access":3},
        {"name":"brightness_l1","type":"numeric","access":3,"value_min":0,"value_max":254},
        {"name":"color_temp_l1","type":"numeric","access":3,"unit":"mired","value_min":153,"value_max":370},
        {"name":"state_l2","type":"binary","access":3},
        {"name":"brightness_l2","type":"numeric","access":3,"value_min":0,"value_max":100},
        {"name":"state_l3","type":"binary","access":3},
        {"name":"brightness_min_1","type":"numeric","access":3}
    ])";
    CHECK(build("dimmer", "Schneider Electric", "E8332DST350ZB", gangs) == 4);   // light_l1, light_l2, state_l3, brightness_min_1
    l = get("zhac_00158d0007a1b2c3_light_l1");
    CHECK(l && l->component == "light" && std::string(l->cfg["name"]) == "Light l1");
    CHECK(l && std::string(l->cfg["command_topic"]) == "zhac/devices/00158D0007A1B2C3/state_l1/set");
    CHECK(l && std::string(l->cfg["brightness_command_topic"]) == "zhac/devices/00158D0007A1B2C3/brightness_l1/set");
    CHECK(l && std::string(l->cfg["color_temp_command_topic"]) == "zhac/devices/00158D0007A1B2C3/color_temp_l1/set");
    CHECK(l && l->cfg["min_mireds"].as<int>() == 153 && l->cfg["xy_command_topic"].isNull());
    l = get("zhac_00158d0007a1b2c3_light_l2");
    CHECK(l && l->cfg["brightness_scale"].as<int>() == 100 && l->cfg["color_temp_command_topic"].isNull());
    CHECK(get("zhac_00158d0007a1b2c3_state_l3") && get("zhac_00158d0007a1b2c3_state_l3")->component == "switch");
    CHECK(get("zhac_00158d0007a1b2c3_brightness_min_1") && get("zhac_00158d0007a1b2c3_brightness_min_1")->component == "number");
    CHECK(!get("zhac_00158d0007a1b2c3_state_l1") && !get("zhac_00158d0007a1b2c3_brightness_l2"));

    // Any channel name pairs by structure (Dymera 046677585235: `top` / `bottom`, outside the key-shape rule).
    const char* dymera = R"([
        {"name":"state_top","type":"binary","access":3},
        {"name":"brightness_top","type":"numeric","access":3,"value_min":0,"value_max":254},
        {"name":"color_temp_top","type":"numeric","access":3,"unit":"mired","value_min":153,"value_max":500},
        {"name":"state_bottom","type":"binary","access":3},
        {"name":"brightness_bottom","type":"numeric","access":3,"value_min":0,"value_max":254}
    ])";
    CHECK(build("lamp", "Philips", "046677585235", dymera) == 2);
    l = get("zhac_00158d0007a1b2c3_light_top");
    CHECK(l && std::string(l->cfg["name"]) == "Light top" &&
          std::string(l->cfg["color_temp_command_topic"]) == "zhac/devices/00158D0007A1B2C3/color_temp_top/set");
    l = get("zhac_00158d0007a1b2c3_light_bottom");
    CHECK(l && std::string(l->cfg["brightness_command_topic"]) == "zhac/devices/00158D0007A1B2C3/brightness_bottom/set");

    // A relay next to a display brightness setting is no light (Slacky OS_Thermostat: state_1 + brightness_1 config),
    // nor is a bare state next to a config brightness.
    const char* slacky = R"([
        {"name":"state_1","type":"binary","access":3},
        {"name":"state_2","type":"binary","access":3},
        {"name":"brightness_1","type":"numeric","access":3,"category":"config","value_min":0,"value_max":8},
        {"name":"brightness_2","type":"numeric","access":3,"category":"config","value_min":0,"value_max":8}
    ])";
    CHECK(build("thermostat", "Slacky-DIY", "OS_Thermostat", slacky) == 4);
    CHECK(!get("zhac_00158d0007a1b2c3_light_1") && !get("zhac_00158d0007a1b2c3_light_2"));
    CHECK(get("zhac_00158d0007a1b2c3_state_1") && get("zhac_00158d0007a1b2c3_state_1")->component == "switch");
    l = get("zhac_00158d0007a1b2c3_brightness_1");
    CHECK(l && l->component == "number" && std::string(l->cfg["entity_category"]) == "config");
    CHECK(build("relay", "", "", R"([{"name":"state","type":"binary","access":3},
        {"name":"brightness","type":"numeric","access":3,"category":"config"}])") == 2);
    CHECK(!get("zhac_00158d0007a1b2c3_light") && get("zhac_00158d0007a1b2c3_state"));

    // colour: xy from color_x/color_y, hs from hue/saturation; the axes are consumed
    const char* rgb = R"([
        {"name":"state","type":"binary","access":3},
        {"name":"brightness","type":"numeric","access":3},
        {"name":"color_x","type":"numeric","access":3},
        {"name":"color_y","type":"numeric","access":3},
        {"name":"hue","type":"numeric","access":3},
        {"name":"saturation","type":"numeric","access":3},
        {"name":"color_mode","type":"enum","access":1,"values":["hs","xy","color_temp"]}
    ])";
    CHECK(build("rgb_bulb", "", "", rgb) == 2);   // light + color_mode sensor
    l = get("zhac_00158d0007a1b2c3_light");
    CHECK(l && std::string(l->cfg["xy_state_topic"]) == "zhac/devices/00158D0007A1B2C3/color_xy");
    CHECK(l && std::string(l->cfg["xy_command_topic"]) == "zhac/devices/00158D0007A1B2C3/color_xy/set");
    CHECK(l && std::string(l->cfg["hs_command_topic"]) == "zhac/devices/00158D0007A1B2C3/color_hs/set");
    CHECK(!get("zhac_00158d0007a1b2c3_color_x") && !get("zhac_00158d0007a1b2c3_hue"));
    // a definition that names the pair itself, whatever type it gave it
    CHECK(build("bulb", "", "", R"([{"name":"state","type":"binary","access":3},{"name":"brightness","type":"numeric","access":3},{"name":"color_xy","type":"numeric","access":3}])") == 1);
    l = get("zhac_00158d0007a1b2c3_light");
    CHECK(l && l->cfg["xy_command_topic"].is<const char*>() && l->cfg["hs_command_topic"].isNull());
}

static void test_plug_select_number_and_skips() {
    const char* exposes = R"([
        {"name":"state","type":"binary","access":3},
        {"name":"power","type":"numeric","access":1,"unit":"W"},
        {"name":"energy","type":"numeric","access":1,"unit":"kWh"},
        {"name":"power_outage_memory","type":"enum","access":3,"category":"config","values":["on","off","restore"]},
        {"name":"current_heating_setpoint","type":"numeric","access":3,"unit":"°C","value_min":5,"value_max":35,"value_step":1},
        {"name":"calibration","type":"numeric","access":3},
        {"name":"identify","type":"enum","access":2,"values":["identify"]},
        {"name":"action","type":"enum","access":1,"values":["single","double"]},
        {"name":"child_lock","type":"binary","access":3,"category":"config"},
        {"type":"numeric","access":1},
        {"name":"note","type":"text","access":1}
    ])";
    // 9 published: identify is write-only, the nameless expose is skipped.
    CHECK(build("kitchen_plug", "Tuya", "TS011F_plug_1", exposes) == 9);

    const Entity* sw = get("zhac_00158d0007a1b2c3_state");
    CHECK(sw && sw->component == "switch");
    CHECK(sw && sw->cfg["name"].isNull());
    CHECK(sw && std::string(sw->cfg["command_topic"]) == "zhac/devices/00158D0007A1B2C3/state/set");
    CHECK(sw && std::string(sw->cfg["payload_on"]) == "1");

    const Entity* en = get("zhac_00158d0007a1b2c3_energy");
    CHECK(en && std::string(en->cfg["state_class"]) == "total_increasing");
    CHECK(en && std::string(en->cfg["device_class"]) == "energy");

    const Entity* sel = get("zhac_00158d0007a1b2c3_power_outage_memory");
    CHECK(sel && sel->component == "select");
    CHECK(sel && sel->cfg["options"].size() == 3);
    CHECK(sel && std::string(sel->cfg["entity_category"]) == "config");
    CHECK(sel && std::string(sel->cfg["name"]) == "Power outage memory");

    const Entity* sp = get("zhac_00158d0007a1b2c3_current_heating_setpoint");
    CHECK(sp && sp->component == "number");
    CHECK(sp && sp->cfg["min"].as<int>() == 5 && sp->cfg["max"].as<int>() == 35);
    CHECK(sp && sp->cfg["step"].as<int>() == 1);

    const Entity* cal = get("zhac_00158d0007a1b2c3_calibration");   // no range known
    CHECK(cal && std::string(cal->cfg["mode"]) == "box");
    CHECK(cal && cal->cfg["min"].as<int>() == -1000000);

    const Entity* act = get("zhac_00158d0007a1b2c3_action");
    CHECK(act && act->component == "event");
    CHECK(act && act->cfg["event_types"].size() == 2 && has(act->cfg["event_types"], "double"));
    CHECK(act && std::string(act->cfg["value_template"]) == "{\"event_type\":\"{{ value }}\"}");
    // mains device: hub topic AND its own, which the availability ping drives (research 2026-11-18 B7);
    // no 48-hour silence rule (not passive)
    CHECK(sw && sw->cfg["availability_topic"].isNull());
    CHECK(sw && sw->cfg["availability"].size() == 2 && std::string(sw->cfg["availability_mode"]) == "all");
    CHECK(sw && std::string(sw->cfg["availability"][1]["topic"]) == "zhac/devices/00158D0007A1B2C3/availability");
    CHECK(!g_passive);
    CHECK(!get("zhac_00158d0007a1b2c3_identify"));

    const Entity* cl = get("zhac_00158d0007a1b2c3_child_lock");
    CHECK(cl && cl->component == "switch");
    CHECK(cl && std::string(cl->cfg["entity_category"]) == "config");

    const Entity* note = get("zhac_00158d0007a1b2c3_note");
    CHECK(note && note->component == "sensor");
}

static void test_bad_input_and_bridge() {
    CHECK(build("x", "", "", "not json") == -1);
    CHECK(build("x", "", "", R"({"name":"state"})") == -1);
    CHECK(build("x", "", "", "[]") == 0);

    g_out.clear();
    ha::build_bridge({"homeassistant", "home/zhac-garage", "home_zhac-garage"}, "v2026091801", "ESP32-P4 wired",
                     collect, nullptr);
    const Entity* br = get("zhac_bridge_home_zhac-garage_connection");
    CHECK(br && br->topic == "homeassistant/binary_sensor/zhac_bridge_home_zhac-garage_connection/config");
    CHECK(br && std::string(br->cfg["state_topic"]) == "home/zhac-garage/availability");
    CHECK(br && std::string(br->cfg["device_class"]) == "connectivity");
    CHECK(br && std::string(br->cfg["device"]["identifiers"][0]) == "zhac_bridge_home_zhac-garage");
    CHECK(br && std::string(br->cfg["device"]["sw_version"]) == "v2026091801");
}

static void test_bridge_metrics() {
    char id[32];
    ha::bridge_id(id, sizeof(id), "home/zhac-garage");
    CHECK(std::string(id) == "home_zhac-garage");
    ha::bridge_id(id, sizeof(id), "zhac");
    CHECK(std::string(id) == "zhac");
    ha::bridge_id(id, 5, "home/zhac");                 // truncates, still terminated
    CHECK(std::string(id) == "home");

    g_out.clear();
    const ha::Context ctx{"homeassistant", "home/zhac-garage", "home_zhac-garage"};
    ha::build_bridge_metrics(ctx, collect, nullptr);
    CHECK(g_out.size() == 6);
    const char* keys[] = {"uptime", "cpu_c0", "cpu_c1", "int_free", "psram_free", "device_count"};
    for (const char* k : keys) {
        const std::string uid = std::string("zhac_bridge_home_zhac-garage_") + k;
        const Entity* e = get(uid.c_str());
        CHECK(e && e->component == "sensor");
        CHECK(e && e->topic == "homeassistant/sensor/" + uid + "/config");
        CHECK(e && std::string(e->cfg["state_topic"]) == "home/zhac-garage/bridge/metrics");
        CHECK(e && std::string(e->cfg["value_template"]) == std::string("{{ value_json.") + k + " }}");
        CHECK(e && std::string(e->cfg["entity_category"]) == "diagnostic");
        CHECK(e && std::string(e->cfg["availability_topic"]) == "home/zhac-garage/availability");
        // the hub's own device, as build_bridge names it
        CHECK(e && std::string(e->cfg["device"]["identifiers"][0]) == "zhac_bridge_home_zhac-garage");
    }
    const Entity* up = get("zhac_bridge_home_zhac-garage_uptime");
    CHECK(up && std::string(up->cfg["device_class"]) == "duration" && std::string(up->cfg["unit_of_measurement"]) == "s");
    CHECK(up && up->cfg["state_class"].isNull());
    const Entity* ram = get("zhac_bridge_home_zhac-garage_int_free");
    CHECK(ram && std::string(ram->cfg["device_class"]) == "data_size" && std::string(ram->cfg["unit_of_measurement"]) == "B");
    CHECK(ram && std::string(ram->cfg["state_class"]) == "measurement");
    const Entity* cpu = get("zhac_bridge_home_zhac-garage_cpu_c1");
    CHECK(cpu && std::string(cpu->cfg["unit_of_measurement"]) == "%" && std::string(cpu->cfg["name"]) == "CPU core 1");
    const Entity* dev = get("zhac_bridge_home_zhac-garage_device_count");
    CHECK(dev && dev->cfg["unit_of_measurement"].isNull() && dev->cfg["device_class"].isNull());
}

static void test_topics_and_payloads() {
    uint64_t ieee = 0;
    char key[32];
    const char* t = "zhac/devices/000B57FFFE8C4D21/brightness/set";
    CHECK(ha::parse_command_topic(t, strlen(t), "zhac", &ieee, key, sizeof(key)));
    CHECK(ieee == 0x000B57FFFE8C4D21ULL && std::string(key) == "brightness");
    const char* lower = "zhac/devices/000b57fffe8c4d21/state/set";
    CHECK(ha::parse_command_topic(lower, strlen(lower), "zhac", &ieee, key, sizeof(key)));
    const char* not_cmd[] = {
        "zhac/devices/000B57FFFE8C4D21/brightness",      // a state topic
        "zhac/devices/000B57FFFE8C4D21/state",
        "other/devices/000B57FFFE8C4D21/state/set",      // another hub's root
        "zhac/devices/000B57FFFE8C4D2/state/set",        // 15 hex digits
        "zhac/devices/000B57FFFE8C4D21/a/b/set",         // nested key
        "zhac/devices/000B57FFFE8C4D21//set",
        "zhac/devices/0000000000000000/state/set",       // ieee 0
        "zhac/devices/000B57FFFE8C4D21/State/set",       // keys are snake_case
    };
    for (const char* s : not_cmd) CHECK(!ha::parse_command_topic(s, strlen(s), "zhac", &ieee, key, sizeof(key)));
    // W6-T2: z2m's device topic, a set message of several keys: no key, and the payload names them.
    const char* whole = "zhac/devices/000B57FFFE8C4D21/set";
    key[0] = 'x';
    CHECK(ha::parse_command_topic(whole, strlen(whole), "zhac", &ieee, key, sizeof(key)));
    CHECK(ieee == 0x000B57FFFE8C4D21ULL && key[0] == '\0');
    const char* longkey = "zhac/devices/000B57FFFE8C4D21/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/set";
    CHECK(!ha::parse_command_topic(longkey, strlen(longkey), "zhac", &ieee, key, sizeof(key)));

    char out[64];
    auto cmd = [&](const char* in) { return ha::command_value_json(in, strlen(in), out, sizeof(out)) ? std::string(out) : std::string("<fail>"); };
    CHECK(cmd("1") == "1");
    CHECK(cmd("21.0") == "21");
    CHECK(cmd("21.50") == "21.50");
    CHECK(cmd("-3") == "-3");
    CHECK(cmd(" 254 ") == "254");
    CHECK(cmd("true") == "true");
    CHECK(cmd("heat") == "\"heat\"");
    CHECK(cmd("say \"hi\"") == "\"say \\\"hi\\\"\"");
    CHECK(cmd("1.2.3") == "\"1.2.3\"");
    CHECK(cmd("-") == "\"-\"");

    auto st = [&](const char* in) { return ha::state_payload(in, out, sizeof(out)) ? std::string(out) : std::string("<fail>"); };
    CHECK(st("true") == "1");
    CHECK(st("false") == "0");
    CHECK(st("21.37") == "21.37");
    CHECK(st("\"restore\"") == "restore");
    CHECK(st("null") == "<fail>");
    CHECK(st("{\"a\":1}") == "<fail>");

    auto x = [&](int32_t v) { return ha::x100_to_json(out, sizeof(out), v) > 0 ? std::string(out) : std::string("<fail>"); };
    CHECK(x(2137) == "21.37");
    CHECK(x(4820) == "48.2");
    CHECK(x(2100) == "21");
    CHECK(x(0) == "0");
    CHECK(x(-5) == "-0.05");
    CHECK(x(-150) == "-1.5");
    CHECK(x(INT32_MIN) == "-21474836.48");
    CHECK(ha::x100_to_json(out, 3, 2137) == -1);

    char topic[80];
    CHECK(ha::state_topic(topic, sizeof(topic), "zhac", 0xA4C138F3E2D10B77ULL, "power") > 0);
    CHECK(std::string(topic) == "zhac/devices/A4C138F3E2D10B77/power");
    CHECK(ha::state_topic(topic, 10, "zhac", 1, "power") == -1);
}

static void test_climate() {
    const char* exposes = R"([
        {"name":"local_temperature","type":"numeric","access":1,"unit":"°C"},
        {"name":"current_heating_setpoint","type":"numeric","access":3,"unit":"°C","value_min":5,"value_max":35,"value_step":1},
        {"name":"system_mode","type":"enum","access":3,"values":["off","heat","auto","emergency_heating"]},
        {"name":"preset","type":"enum","access":3,"values":["none","manual","schedule"]},
        {"name":"running_state","type":"enum","access":1,"values":["idle","heat"]},
        {"name":"fan_mode","type":"enum","access":3,"values":["low","high","auto"]},
        {"name":"local_temperature_calibration","type":"numeric","access":3,"category":"config","value_min":-5,"value_max":5},
        {"name":"child_lock","type":"binary","access":3,"category":"config"},
        {"name":"battery","type":"numeric","access":1,"unit":"%","category":"diagnostic"}
    ])";
    // climate + calibration + child_lock + battery; the six climate parts are consumed
    CHECK(build("bedroom_trv", "Tuya", "TS0601_thermostat", exposes) == 4);
    const Entity* c = get("zhac_00158d0007a1b2c3_climate");
    CHECK(c && c->component == "climate");
    CHECK(c && c->cfg["name"].isNull());
    CHECK(c && std::string(c->cfg["temperature_command_topic"]) == "zhac/devices/00158D0007A1B2C3/current_heating_setpoint/set");
    CHECK(c && std::string(c->cfg["current_temperature_topic"]) == "zhac/devices/00158D0007A1B2C3/local_temperature");
    CHECK(c && std::string(c->cfg["temperature_unit"]) == "C");
    CHECK(c && c->cfg["min_temp"].as<int>() == 5 && c->cfg["max_temp"].as<int>() == 35 && c->cfg["temp_step"].as<int>() == 1);
    CHECK(c && c->cfg["modes"].size() == 3 && has(c->cfg["modes"], "off") && has(c->cfg["modes"], "heat") && has(c->cfg["modes"], "auto"));
    CHECK(c && !has(c->cfg["modes"], "emergency_heating"));   // not a Home Assistant hvac mode
    CHECK(c && std::string(c->cfg["mode_command_topic"]) == "zhac/devices/00158D0007A1B2C3/system_mode/set");
    CHECK(c && c->cfg["preset_modes"].size() == 2 && !has(c->cfg["preset_modes"], "none"));
    CHECK(c && std::string(c->cfg["preset_mode_state_topic"]) == "zhac/devices/00158D0007A1B2C3/preset");
    CHECK(c && std::string(c->cfg["action_topic"]) == "zhac/devices/00158D0007A1B2C3/running_state");
    CHECK(c && std::string(c->cfg["action_template"]).find("'heat':'heating'") != std::string::npos);
    CHECK(c && c->cfg["fan_modes"].size() == 3 && std::string(c->cfg["fan_mode_command_topic"]) == "zhac/devices/00158D0007A1B2C3/fan_mode/set");
    // battery device: hub topic AND its own availability topic, both required
    CHECK(g_passive);
    CHECK(c && c->cfg["availability"].size() == 2 && std::string(c->cfg["availability_mode"]) == "all");
    CHECK(c && std::string(c->cfg["availability"][1]["topic"]) == "zhac/devices/00158D0007A1B2C3/availability");
    CHECK(c && c->cfg["availability_topic"].isNull());
    CHECK(!get("zhac_00158d0007a1b2c3_system_mode") && !get("zhac_00158d0007a1b2c3_fan_mode"));
    CHECK(get("zhac_00158d0007a1b2c3_local_temperature_calibration") && get("zhac_00158d0007a1b2c3_child_lock"));

    // no mode switch, binary running_state, setpoint in Fahrenheit
    const char* heater = R"([
        {"name":"local_temperature","type":"numeric","access":1},
        {"name":"occupied_heating_setpoint","type":"numeric","access":3,"unit":"°F"},
        {"name":"running_state","type":"binary","access":1}
    ])";
    CHECK(build("heater", "", "", heater) == 1);
    c = get("zhac_00158d0007a1b2c3_climate");
    CHECK(c && c->cfg["modes"].size() == 1 && has(c->cfg["modes"], "heat") && c->cfg["mode_command_topic"].isNull());
    CHECK(c && std::string(c->cfg["temperature_unit"]) == "F");
    CHECK(c && std::string(c->cfg["action_template"]).find("'1':'heating'") != std::string::npos);
    CHECK(!g_passive);
}

// W6-B2 H2: fractional bounds and steps as the hub's exposes now write them (value_decimals applied): a number
// -2.5..2.5 step 0.1, a climate setpoint 5..45 step 0.5.
static void test_fractional_bounds() {
    const char* exposes = R"([
        {"name":"local_temperature","type":"numeric","access":1,"unit":"°C"},
        {"name":"current_heating_setpoint","type":"numeric","access":3,"unit":"°C","value_min":5,"value_max":45,"value_step":0.5},
        {"name":"floor_sensor_calibration","type":"numeric","access":3,"unit":"°C","value_min":-2.5,"value_max":2.5,"value_step":0.1}
    ])";
    build("floor", "Sunricher", "SR-ZG9095B", exposes);
    const Entity* c = get("zhac_00158d0007a1b2c3_climate");
    CHECK(c && c->cfg["temp_step"].as<double>() == 0.5 && c->cfg["min_temp"].as<double>() == 5 &&
          c->cfg["max_temp"].as<double>() == 45);
    const Entity* n = get("zhac_00158d0007a1b2c3_floor_sensor_calibration");
    CHECK(n && n->cfg["min"].as<double>() == -2.5 && n->cfg["max"].as<double>() == 2.5 &&
          std::fabs(n->cfg["step"].as<double>() - 0.1) < 1e-6);   // JSON text "0.1": no exact binary 0.1
}

static void test_cover_lock_fan() {
    const char* cover = R"([
        {"name":"state","type":"enum","access":3,"values":["OPEN","CLOSE","STOP"]},
        {"name":"position","type":"numeric","access":3,"unit":"%","value_min":0,"value_max":100},
        {"name":"tilt","type":"numeric","access":3,"value_min":0,"value_max":100},
        {"name":"moving","type":"enum","access":1,"values":["UP","DOWN","STOP"]}
    ])";
    CHECK(build("blind", "", "", cover) == 2);   // cover + moving sensor
    const Entity* cv = get("zhac_00158d0007a1b2c3_cover");
    CHECK(cv && cv->component == "cover");
    CHECK(cv && std::string(cv->cfg["command_topic"]) == "zhac/devices/00158D0007A1B2C3/state/set");
    CHECK(cv && std::string(cv->cfg["payload_stop"]) == "STOP" && std::string(cv->cfg["state_closed"]) == "CLOSE");
    CHECK(cv && std::string(cv->cfg["set_position_topic"]) == "zhac/devices/00158D0007A1B2C3/position/set");
    CHECK(cv && cv->cfg["position_open"].as<int>() == 100 && cv->cfg["position_closed"].as<int>() == 0);
    CHECK(cv && std::string(cv->cfg["tilt_command_topic"]) == "zhac/devices/00158D0007A1B2C3/tilt/set");
    CHECK(get("zhac_00158d0007a1b2c3_moving") && get("zhac_00158d0007a1b2c3_moving")->component == "sensor");
    // position only, and a state enum without STOP
    CHECK(build("blind", "", "", R"([{"name":"position","type":"numeric","access":3,"unit":"%"}])") == 1);
    cv = get("zhac_00158d0007a1b2c3_cover");
    CHECK(cv && cv->cfg["command_topic"].isNull() && cv->cfg["position_topic"].is<const char*>());
    CHECK(build("blind", "", "", R"([{"name":"state","type":"enum","access":3,"values":["OPEN","CLOSE"]}])") == 1);
    cv = get("zhac_00158d0007a1b2c3_cover");
    CHECK(cv && cv->cfg["payload_stop"].isNull() && std::string(cv->cfg["payload_open"]) == "OPEN");
    // embedded-zhc W6-H5 fix 1 (I1): a legacy Tuya curtain motor (TS0601_cover_1 makers) exposes z2m's Cover state
    // words, position and the `options` text: a full cover (open / close / stop) plus the options text entity.
    const char* tuya_cover = R"([
        {"name":"state","type":"enum","access":3,"values":["OPEN","CLOSE","STOP"]},
        {"name":"position","type":"numeric","access":3,"unit":"%"},
        {"name":"options","type":"text","access":3}
    ])";
    CHECK(build("curtain", "Tuya", "TS0601_cover", tuya_cover) == 2);
    cv = get("zhac_00158d0007a1b2c3_cover");
    CHECK(cv && std::string(cv->cfg["payload_open"]) == "OPEN" && std::string(cv->cfg["payload_close"]) == "CLOSE" &&
          std::string(cv->cfg["payload_stop"]) == "STOP" && cv->cfg["set_position_topic"].is<const char*>());
    CHECK(!get("zhac_00158d0007a1b2c3_state"));
    // ... while the lower-case words it exposed before make a position-only cover and a select (the bug fixed there)
    CHECK(build("curtain", "Tuya", "TS0601_cover", R"([
        {"name":"state","type":"enum","access":3,"values":["open","stop","close"]},
        {"name":"position","type":"numeric","access":3,"unit":"%"}])") == 2);
    cv = get("zhac_00158d0007a1b2c3_cover");
    CHECK(cv && cv->cfg["command_topic"].isNull() && get("zhac_00158d0007a1b2c3_state"));
    // a select named state that is not a cover stays a select
    CHECK(build("x", "", "", R"([{"name":"state","type":"enum","access":3,"values":["a","b"]}])") == 1);
    CHECK(get("zhac_00158d0007a1b2c3_state") && get("zhac_00158d0007a1b2c3_state")->component == "select");

    // A cover per channel (Schneider Wiser E8332SCN300ZB: position_l1 / state_l1, _l2), each on its own topics.
    const char* wiser = R"([
        {"name":"state_l1","type":"enum","access":3,"values":["OPEN","CLOSE","STOP"]},
        {"name":"position_l1","type":"numeric","access":7,"unit":"%","value_min":0,"value_max":100},
        {"name":"transition_l1","type":"numeric","access":7,"unit":"s","value_min":0,"value_max":300},
        {"name":"state_l2","type":"enum","access":3,"values":["OPEN","CLOSE","STOP"]},
        {"name":"position_l2","type":"numeric","access":7,"unit":"%","value_min":0,"value_max":100},
        {"name":"tilt_l2","type":"numeric","access":3,"value_min":0,"value_max":90},
        {"name":"curtain_status_1","type":"enum","access":1,"values":["stop","opening","closing"]},
        {"name":"position_limit","type":"numeric","access":3,"value_min":0,"value_max":100}
    ])";
    CHECK(build("curtains", "Schneider Electric", "E8332SCN300ZB", wiser) == 5);   // 2 covers, transition_l1, status, limit
    const Entity* c1 = get("zhac_00158d0007a1b2c3_cover_l1");
    CHECK(c1 && c1->component == "cover" && std::string(c1->cfg["name"]) == "Cover l1");
    CHECK(c1 && std::string(c1->cfg["command_topic"]) == "zhac/devices/00158D0007A1B2C3/state_l1/set");
    CHECK(c1 && std::string(c1->cfg["state_topic"]) == "zhac/devices/00158D0007A1B2C3/state_l1");
    CHECK(c1 && std::string(c1->cfg["set_position_topic"]) == "zhac/devices/00158D0007A1B2C3/position_l1/set");
    CHECK(c1 && std::string(c1->cfg["position_topic"]) == "zhac/devices/00158D0007A1B2C3/position_l1");
    CHECK(c1 && std::string(c1->cfg["payload_stop"]) == "STOP" && c1->cfg["tilt_command_topic"].isNull());
    const Entity* c2 = get("zhac_00158d0007a1b2c3_cover_l2");
    CHECK(c2 && std::string(c2->cfg["set_position_topic"]) == "zhac/devices/00158D0007A1B2C3/position_l2/set");
    CHECK(c2 && std::string(c2->cfg["tilt_command_topic"]) == "zhac/devices/00158D0007A1B2C3/tilt_l2/set" && c2->cfg["tilt_max"].as<int>() == 90);
    CHECK(!get("zhac_00158d0007a1b2c3_cover") && !get("zhac_00158d0007a1b2c3_state_l1") && !get("zhac_00158d0007a1b2c3_position_l2"));
    CHECK(get("zhac_00158d0007a1b2c3_transition_l1") && get("zhac_00158d0007a1b2c3_transition_l1")->component == "number");
    CHECK(get("zhac_00158d0007a1b2c3_position_limit") && get("zhac_00158d0007a1b2c3_position_limit")->component == "number");
    // Any channel name pairs by structure (Feibit TCUR218W-V1: `top` / `bottom`, outside the key-shape rule): a state
    // spoken in OPEN / CLOSE is a cover's, with the position and tilt of the same channel.
    const char* feibit = R"([
        {"name":"state_top","type":"enum","access":3,"values":["OPEN","CLOSE","STOP"]},
        {"name":"position_top","type":"numeric","access":3,"unit":"%","value_min":0,"value_max":100},
        {"name":"tilt_top","type":"numeric","access":3,"unit":"%","value_min":0,"value_max":100},
        {"name":"state_bottom","type":"enum","access":3,"values":["OPEN","CLOSE","STOP"]},
        {"name":"position_bottom","type":"numeric","access":3,"unit":"%","value_min":0,"value_max":100},
        {"name":"tilt_bottom","type":"numeric","access":3,"unit":"%","value_min":0,"value_max":100}
    ])";
    CHECK(build("double_blind", "Feibit", "TCUR218W-V1", feibit) == 2);
    const Entity* top = get("zhac_00158d0007a1b2c3_cover_top");
    CHECK(top && std::string(top->cfg["name"]) == "Cover top" &&
          std::string(top->cfg["command_topic"]) == "zhac/devices/00158D0007A1B2C3/state_top/set" &&
          std::string(top->cfg["set_position_topic"]) == "zhac/devices/00158D0007A1B2C3/position_top/set" &&
          std::string(top->cfg["tilt_command_topic"]) == "zhac/devices/00158D0007A1B2C3/tilt_top/set");
    const Entity* bottom = get("zhac_00158d0007a1b2c3_cover_bottom");
    CHECK(bottom && std::string(bottom->cfg["position_topic"]) == "zhac/devices/00158D0007A1B2C3/position_bottom");
    // A position setting is no cover; nor is a position of a channel whose state is not a cover's.
    CHECK(build("x", "", "", R"([{"name":"position_offset","type":"numeric","access":3,"category":"config"},
        {"name":"position_top","type":"numeric","access":3},
        {"name":"state_top","type":"binary","access":3}])") == 3);
    CHECK(!get("zhac_00158d0007a1b2c3_cover_offset") && !get("zhac_00158d0007a1b2c3_cover_top"));
    // A channel position alone is a cover; the bare cover and a channel's sit side by side.
    CHECK(build("blind", "", "", R"([{"name":"position_left","type":"numeric","access":3},
        {"name":"position","type":"numeric","access":3}])") == 2);
    CHECK(get("zhac_00158d0007a1b2c3_cover_left") && get("zhac_00158d0007a1b2c3_cover"));

    const char* lock = R"([
        {"name":"lock_state","type":"binary","access":3},
        {"name":"battery","type":"numeric","access":1,"unit":"%"}
    ])";
    CHECK(build("front_door", "Yale", "YRD426", lock, 0x00158D0007A1B2C3ULL, true) == 2);
    const Entity* lk = get("zhac_00158d0007a1b2c3_lock");
    CHECK(lk && lk->component == "lock");
    CHECK(lk && std::string(lk->cfg["command_topic"]) == "zhac/devices/00158D0007A1B2C3/lock_state/set");
    CHECK(lk && std::string(lk->cfg["payload_lock"]) == "1" && std::string(lk->cfg["state_unlocked"]) == "0");
    CHECK(g_passive && lk->cfg["availability"].size() == 2);
    // the zigbee2mqtt shape: LOCK/UNLOCK commands on `state`, the word on `lock_state`
    const char* worded = R"([
        {"name":"state","type":"enum","access":2,"values":["LOCK","UNLOCK"]},
        {"name":"lock_state","type":"enum","access":1,"values":["not_fully_locked","locked","unlocked"]},
        {"name":"action","type":"enum","access":1,"values":["lock","unlock","auto_lock"]}
    ])";
    CHECK(build("front_door", "Kwikset", "99140-002", worded) == 2);   // lock + action event
    lk = get("zhac_00158d0007a1b2c3_lock");
    CHECK(lk && std::string(lk->cfg["command_topic"]) == "zhac/devices/00158D0007A1B2C3/state/set");
    CHECK(lk && std::string(lk->cfg["state_topic"]) == "zhac/devices/00158D0007A1B2C3/lock_state");
    CHECK(lk && std::string(lk->cfg["payload_lock"]) == "LOCK" && std::string(lk->cfg["state_unlocked"]) == "unlocked");
    CHECK(!get("zhac_00158d0007a1b2c3_state") && !get("zhac_00158d0007a1b2c3_lock_state"));
    // a worded lock_state with no command row stays a sensor
    CHECK(build("x", "", "", R"([{"name":"lock_state","type":"enum","access":1,"values":["locked","unlocked"]}])") == 1);
    CHECK(get("zhac_00158d0007a1b2c3_lock_state") && get("zhac_00158d0007a1b2c3_lock_state")->component == "sensor");

    // fan with its own on/off and a speed list
    const char* fan1 = R"([
        {"name":"fan_state","type":"binary","access":3},
        {"name":"fan_mode","type":"enum","access":3,"values":["low","medium","high","auto"]}
    ])";
    CHECK(build("ceiling_fan", "", "", fan1) == 1);
    const Entity* f = get("zhac_00158d0007a1b2c3_fan");
    CHECK(f && f->component == "fan");
    CHECK(f && std::string(f->cfg["command_topic"]) == "zhac/devices/00158D0007A1B2C3/fan_state/set" && std::string(f->cfg["payload_on"]) == "1");
    CHECK(f && f->cfg["preset_modes"].size() == 4 && std::string(f->cfg["preset_mode_command_topic"]) == "zhac/devices/00158D0007A1B2C3/fan_mode/set");
    CHECK(f && f->cfg["state_value_template"].isNull());
    // the mode word carries the power: "off" and "on"
    const char* fan2 = R"([{"name":"fan_mode","type":"enum","access":3,"values":["off","low","medium","high","on"]}])";
    CHECK(build("fan", "", "", fan2) == 1);
    f = get("zhac_00158d0007a1b2c3_fan");
    CHECK(f && std::string(f->cfg["command_topic"]) == "zhac/devices/00158D0007A1B2C3/fan_mode/set");
    CHECK(f && std::string(f->cfg["payload_on"]) == "on" && std::string(f->cfg["payload_off"]) == "off");
    CHECK(f && std::string(f->cfg["state_value_template"]) == "{{ 'off' if value == 'off' else 'on' }}");
    CHECK(f && f->cfg["preset_modes"].size() == 3 && !has(f->cfg["preset_modes"], "on"));
    // no "off" word and no on/off expose: not a fan, stays a select
    CHECK(build("x", "", "", R"([{"name":"fan_mode","type":"enum","access":3,"values":["low","high"]}])") == 1);
    CHECK(get("zhac_00158d0007a1b2c3_fan_mode") && get("zhac_00158d0007a1b2c3_fan_mode")->component == "select");
    // a binary fan_mode is the switch
    CHECK(build("x", "", "", R"([{"name":"fan_mode","type":"binary","access":3}])") == 1);
    f = get("zhac_00158d0007a1b2c3_fan");
    CHECK(f && std::string(f->cfg["command_topic"]) == "zhac/devices/00158D0007A1B2C3/fan_mode/set");

    char t[96];
    CHECK(ha::device_availability_topic(t, sizeof(t), "zhac", 0xA4C138F3E2D10B77ULL) > 0 &&
          std::string(t) == "zhac/devices/A4C138F3E2D10B77/availability");
}

// State is published retained, a press is not (review 2026-10-24 ZR-06): a
// retained action would fire again on every Home Assistant restart, and a
// retained keypad code would wait on the broker for every new subscriber.
static void test_retain() {
    CHECK(ha::state_retained("temperature"));
    CHECK(!ha::state_retained("action"));
    CHECK(!ha::state_retained("action_code"));
    CHECK(!ha::state_retained("action_1") && !ha::state_retained("action_angle"));   // z2m: action_.* never cached
    CHECK(ha::state_retained("actionable") && ha::state_retained("click"));
    // Older firmware did retain the code, and a later publish without retain
    // does not remove it: ha_bridge clears the topic of a device that has one.
    CHECK(ha::names_secret(R"([{"type":"text","name":"action_code","property":"action_code","access":1}])"));
    CHECK(!ha::names_secret(R"([{"type":"numeric","name":"temperature","property":"temperature","access":1}])"));
    CHECK(!ha::names_secret(nullptr));
    // W6-B7 (secret-keys review N2): a secret on an endpoint (pin_code_l1) is a secret too; an action value that
    // starts like one (pin_code_added) is not a property.
    const char* ep_secret = R"([{"type":"text","name":"pin_code_l1","access":2},)"
                            R"({"type":"enum","name":"action","values":["pin_code_added"]},)"
                            R"({"type":"numeric","name":"battery","access":1}])";
    CHECK(ha::names_secret(ep_secret));
    std::vector<std::string> found;
    const size_t n = ha::secret_properties(ep_secret, [](const char* k, void* c) {
        static_cast<std::vector<std::string>*>(c)->push_back(k);
    }, &found);
    CHECK(n == 1 && found.size() == 1 && found[0] == "pin_code_l1");
    CHECK(!ha::names_secret(R"([{"type":"enum","name":"action","values":["pin_code_added"]}])"));
    CHECK(ha::secret_properties(R"([{"name":"temperature"}])", nullptr, nullptr) == 0);
    // W6-B6: Inovelli's notificationComplete is an event, as z2m publishes it: the value, then "" (lib/inovelli.ts
    // led_effect_complete), so two identical completions are two changes and the retained value ends empty.
    CHECK(ha::state_cleared_after("notificationComplete"));
    CHECK(!ha::state_cleared_after("action") && !ha::state_cleared_after("temperature") && !ha::state_cleared_after(nullptr));
}

// A remote's presses as Home Assistant device triggers (research 2026-11-18 A11): beside the event
// entity, one retained device_automation config per value, so the remote shows in HA's trigger
// picker and zigbee2mqtt remote blueprints work. Triggers are not entities: not counted.
static int count_component(const char* component) {
    int n = 0;
    for (const auto& kv : g_out) n += kv.second.component == component;
    return n;
}
static std::string json(JsonVariantConst v) { std::string s; serializeJson(v, s); return s; }

static void test_device_triggers() {
    const char* remote = R"([
        {"name":"action","type":"enum","access":1,"values":["single","double","hold","1_long press"]},
        {"name":"battery","type":"numeric","access":1,"unit":"%"}
    ])";
    CHECK(build("hall_remote", "IKEA", "E1743", remote, 0x00158D0007A1B2C3ULL, true) == 2);
    const Entity* ev = get("zhac_00158d0007a1b2c3_action");
    CHECK(ev && ev->component == "event");
    const Entity* t = get("homeassistant/device_automation/zhac_00158d0007a1b2c3_action_single/config");
    CHECK(t && t->component == "device_automation");
    CHECK(t && std::string(t->cfg["automation_type"]) == "trigger");
    CHECK(t && std::string(t->cfg["type"]) == "action");
    CHECK(t && std::string(t->cfg["subtype"]) == "single");
    CHECK(t && std::string(t->cfg["payload"]) == "single");
    CHECK(t && std::string(t->cfg["topic"]) == "zhac/devices/00158D0007A1B2C3/action");
    CHECK(t && ev && json(t->cfg["device"]) == json(ev->cfg["device"]));   // the same HA device
    CHECK(t && t->cfg["unique_id"].isNull());
    CHECK(get("homeassistant/device_automation/zhac_00158d0007a1b2c3_action_double/config"));
    CHECK(get("homeassistant/device_automation/zhac_00158d0007a1b2c3_action_hold/config"));
    // A value a topic level cannot carry is cleaned in the topic only.
    const Entity* odd = get("homeassistant/device_automation/zhac_00158d0007a1b2c3_action_1_long_press/config");
    CHECK(odd && std::string(odd->cfg["payload"]) == "1_long press");
    CHECK(odd && std::string(odd->cfg["subtype"]) == "1_long press");
    CHECK(count_component("device_automation") == 4);

    // None for a settable enum (a select), another read-only enum (a sensor), or an action with no values.
    build("x", "", "", R"([{"name":"mode","type":"enum","access":3,"values":["a","b"]},
                           {"name":"status","type":"enum","access":1,"values":["a","b"]}])");
    CHECK(count_component("device_automation") == 0);
    build("y", "", "", R"([{"name":"action","type":"enum","access":1}])");
    CHECK(count_component("device_automation") == 0);
}

// Device timers: five entities per on/off gang, beside the exposes' own.
static int build_timers(const char* exposes, const char (*gangs)[ATTR_KEY_MAX], size_t n) {
    g_out.clear();
    return ha::build_device({0x00158D0007A1B2C3ULL, "plug", "", "", exposes, false}, kCtx, collect, nullptr, nullptr,
                            gangs, n);
}
static const char* kPlug = R"([{"name":"state","type":"binary","access":7}])";

static void test_timer_entities_single_gang() {
    char gangs[1][ATTR_KEY_MAX] = {"state"};   // non-const, as zhac_adapter_onoff_gangs fills it
    CHECK(build_timers(kPlug, gangs, 1) == 6);   // the switch + five
    CHECK(count_component("number") == 3 && count_component("sensor") == 2 && count_component("switch") == 1);

    for (const char* k : {"on_for", "on_in", "off_in"}) {
        const Entity* n = get((std::string("zhac_00158d0007a1b2c3_") + k).c_str());
        CHECK(n && n->component == "number");
        CHECK(n && n->topic == std::string("homeassistant/number/zhac_00158d0007a1b2c3_") + k + "/config");
        CHECK(n && n->cfg["min"].as<int>() == 0 && n->cfg["max"].as<int>() == 1440 && n->cfg["step"].as<int>() == 1);
        CHECK(n && std::string(n->cfg["unit_of_measurement"]) == "min");
        CHECK(n && std::string(n->cfg["mode"]) == "box");
        CHECK(n && std::string(n->cfg["command_topic"]) == std::string("zhac/devices/00158D0007A1B2C3/") + k + "/set");
        CHECK(n && n->cfg["state_topic"].isNull());   // commands only: the hub keeps no value to show
        CHECK(n && std::string(n->cfg["availability"][1]["topic"]) == "zhac/devices/00158D0007A1B2C3/availability");
        CHECK(n && std::string(n->cfg["device"]["identifiers"][0]) == "zhac_00158d0007a1b2c3");
    }
    const Entity* on_for = get("zhac_00158d0007a1b2c3_on_for");
    const Entity* off_in = get("zhac_00158d0007a1b2c3_off_in");
    CHECK(on_for && std::string(on_for->cfg["name"]) == "On for");
    CHECK(off_in && std::string(off_in->cfg["name"]) == "Off in");

    for (const char* k : {"on_at", "off_at"}) {
        const Entity* s = get((std::string("zhac_00158d0007a1b2c3_") + k).c_str());
        CHECK(s && s->component == "sensor");
        CHECK(s && std::string(s->cfg["device_class"]) == "timestamp");
        CHECK(s && std::string(s->cfg["state_topic"]) == std::string("zhac/devices/00158D0007A1B2C3/") + k);
        CHECK(s && s->cfg["command_topic"].isNull());
        // The hub says "" or "unknown" for an idle timer or an unknown clock: HA reads None as unknown.
        CHECK(s && std::string(s->cfg["value_template"]) ==
                       "{{ value if value not in ['', 'unknown', None] else None }}");
    }
    const Entity* on_at = get("zhac_00158d0007a1b2c3_on_at");
    CHECK(on_at && std::string(on_at->cfg["name"]) == "On at");
}

static void test_timer_entities_suffix() {
    char gangs[2][ATTR_KEY_MAX] = {"state_l2", "state_left"};
    CHECK(build_timers(R"([{"name":"state_l2","type":"binary","access":7}])", gangs, 1) == 6);
    for (const char* k : {"on_for_l2", "on_in_l2", "off_in_l2", "on_at_l2", "off_at_l2"})
        CHECK(get((std::string("zhac_00158d0007a1b2c3_") + k).c_str()));
    CHECK(!get("zhac_00158d0007a1b2c3_on_for"));   // a labelled gang has no bare names
    const Entity* n = get("zhac_00158d0007a1b2c3_off_in_l2");
    CHECK(n && std::string(n->cfg["command_topic"]) == "zhac/devices/00158D0007A1B2C3/off_in_l2/set");
    const Entity* s = get("zhac_00158d0007a1b2c3_on_at_l2");
    CHECK(s && std::string(s->cfg["state_topic"]) == "zhac/devices/00158D0007A1B2C3/on_at_l2");
    CHECK(s && std::string(s->cfg["name"]) == "On at l2");

    // Two gangs: ten entities, no clash.
    CHECK(build_timers("[]", gangs, 2) == 10);
    CHECK(get("zhac_00158d0007a1b2c3_off_at_left") && get("zhac_00158d0007a1b2c3_off_at_l2"));
}

static void test_timer_entities_beyond_cap() {
    // Six read-only exposes past the cap: it drops them, the timers come on top.
    const int cap = static_cast<int>(ha::kMaxExposes);
    std::string ex = "[";
    for (int i = 0; i < cap + 6; i++) {
        char one[96];
        std::snprintf(one, sizeof(one), "%s{\"name\":\"m%03d\",\"type\":\"numeric\",\"access\":1}", i ? "," : "", i);
        ex += one;
    }
    ex += "]";
    char gangs[1][ATTR_KEY_MAX] = {"state"};
    CHECK(build_timers(ex.c_str(), gangs, 1) == cap + 5);
    char last[48], next[48];
    std::snprintf(last, sizeof(last), "zhac_00158d0007a1b2c3_m%03d", cap - 1);
    std::snprintf(next, sizeof(next), "zhac_00158d0007a1b2c3_m%03d", cap);
    CHECK(get(last) && !get(next));
    CHECK(count_component("number") == 3);
    CHECK(get("zhac_00158d0007a1b2c3_on_for") && get("zhac_00158d0007a1b2c3_off_at"));
}

static void test_no_gangs_no_entities() {
    char gangs[1][ATTR_KEY_MAX] = {"state"};
    CHECK(build_timers(kPlug, nullptr, 0) == 1);
    CHECK(build_timers(kPlug, gangs, 0) == 1);   // a list with a count of 0 is none
    CHECK(count_component("number") == 0 && !get("zhac_00158d0007a1b2c3_on_for") && !get("zhac_00158d0007a1b2c3_on_at"));
    CHECK(build("plug", "", "", kPlug) == 1);   // the plain call, as before

    // Not a gang key: nothing, and no read past a short key.
    char bad[3][ATTR_KEY_MAX] = {"foo", "st", "statement"};
    CHECK(build_timers(kPlug, bad, 3) == 1);
    CHECK(count_component("number") == 0);
    // Exposes that are no JSON array: -1, no timers.
    CHECK(build_timers("{}", gangs, 1) == -1 && g_out.empty());
}

// Home Assistant shows origin.support_url as the integration's support link: it must lead to the repo that takes
// ZHAC's issues (zhac-docs), not to an archived one.
static void test_support_url() {
    CHECK(build("hallway_motion", "Aqara", "RTCGQ11LM", R"([{"name":"occupancy","type":"binary","access":1}])") == 1);
    const Entity* occ = get("zhac_00158d0007a1b2c3_occupancy");
    const char* url = occ ? occ->cfg["origin"]["support_url"].as<const char*>() : nullptr;
    CHECK(url && std::string(url) == "https://github.com/zhac-project/zhac-docs");
}

// A config past the payload cap comes out without a payload: still the device's entity (counted), never cut JSON
// (round 2026-12-07 C8 review M4; ha_bridge keeps it on the device's list and does not send it).
static void test_config_past_cap() {
    std::string ex = R"([{"name":"mode","type":"enum","access":7,"values":[)";
    for (int i = 0; i < 60; i++) ex += (i ? ",\"" : "\"") + std::string("a_fairly_long_mode_value_") + std::to_string(i) + "\"";
    ex += "]}]";
    g_too_long = 0;
    CHECK(build("plug", "V", "M", ex.c_str()) == 1);
    CHECK(g_too_long == 1 && !get("zhac_00158d0007a1b2c3_mode"));
}

// The registry's longest exposes list (Ensystec-Leak-Protect-Zigbee, 102; round 2026-12-07 C4b) reaches Home
// Assistant whole, a supplement's 16 on top too; past kMaxExposes the rest is counted, never dropped unseen.
static std::string measurements(size_t n) {
    std::string ex = "[";
    for (size_t i = 0; i < n; i++)
        ex += (i ? "," : "") + std::string(R"({"name":"measurement_)") + std::to_string(i) + R"(","type":"numeric","access":1})";
    return ex + "]";
}
static void test_expose_cap() {
    size_t skipped = 99;
    const std::string longest = measurements(102 + 16), past = measurements(ha::kMaxExposes + 5);
    g_out.clear();
    CHECK(ha::build_device({0xA1, "d", "V", "M", longest.c_str(), false}, kCtx, collect, nullptr, nullptr, nullptr, 0,
                           &skipped) == 118 && skipped == 0);
    g_out.clear();
    CHECK(ha::build_device({0xA1, "d", "V", "M", past.c_str(), false}, kCtx, collect, nullptr, nullptr, nullptr, 0,
                           &skipped) == static_cast<int>(ha::kMaxExposes) && skipped == 5);
}

// The parse and each config's document go through the caller's allocator (ha_bridge's PSRAM one; round 2026-12-07
// C4 I-1: on the S31 malloc put them in internal RAM).
struct CountingAlloc : ArduinoJson::Allocator {
    int n = 0;
    void* allocate(size_t size) override { n++; return std::malloc(size); }
    void  deallocate(void* p) override { std::free(p); }
    void* reallocate(void* p, size_t size) override { n++; return std::realloc(p, size); }
};
static void test_parse_allocator() {
    CountingAlloc a;
    g_out.clear();
    CHECK(ha::build_device({0xA1, "d", "V", "M", R"([{"name":"state","type":"binary","access":7},
        {"name":"power","type":"numeric","access":5,"unit":"W"}])", false}, kCtx, collect, nullptr, nullptr, nullptr, 0,
                           nullptr, &a) == 2);
    CHECK(a.n > 0 && g_out.size() == 2);
}

int main() {
    test_parse_allocator();
    test_expose_cap();
    test_config_past_cap();
    test_sensors_and_binary();
    test_channel_binary_classes();
    test_climate();
    test_fractional_bounds();
    test_cover_lock_fan();
    test_light();
    test_plug_select_number_and_skips();
    test_bad_input_and_bridge();
    test_bridge_metrics();
    test_topics_and_payloads();
    test_retain();
    test_device_triggers();
    test_timer_entities_single_gang();
    test_timer_entities_suffix();
    test_timer_entities_beyond_cap();
    test_no_gangs_no_entities();
    test_support_url();
    if (g_fail) { std::printf("%d check(s) failed\n", g_fail); return 1; }
    std::printf("ha_discovery: all checks passed\n");
    return 0;
}
