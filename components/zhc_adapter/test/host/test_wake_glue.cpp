// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// zhc_adapter.cpp's wake_hold and wake_seen, cut out at build time (see CMakeLists.txt), on the real wake queue: a
// write to a sleeping valve against what the hub showed before it and what the valve reports next.
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "wake_queue.hpp"
#include "zhc/runtime/dispatch.hpp"
#include "zhc_adapter.h"

static std::string g_log;
static int g_failures = 0;
static void expect(const char* what, bool ok) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

#define EXT_RAM_BSS_ATTR
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) do { char l[256]; std::snprintf(l, sizeof l, __VA_ARGS__); g_log = l; } while (0)
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) (ms)
static int  g_mtx_storage;
static int* g_wake_mtx  = &g_mtx_storage;
static int* g_wake_task = &g_mtx_storage;
static int  xSemaphoreTake(int*, std::uint32_t) { return pdTRUE; }
static void xSemaphoreGive(int*) {}
static int  g_notified = 0;
static void xTaskNotifyGive(int*) { g_notified++; }
static const char* TAG = "zhc_adapter";
static std::uint32_t g_now = 1000;
static std::uint32_t wake_now_ms() { return g_now; }
static zhac_wake::Queue     g_wake;
static zhac_wake::HeldQueue g_held;
static zhac_is_sleepy_fn_t  g_is_sleepy = [](uint64_t) { return true; };
static std::string g_shown;   // the shadow's text for the key, "" = none
static zhac_state_text_fn_t g_state_text = [](uint64_t, const char*, char* out, size_t cap) {
    if (g_shown.empty() || g_shown.size() >= cap) return false;
    std::memcpy(out, g_shown.c_str(), g_shown.size() + 1);
    return true;
};

#include "wake_glue.inc"

static const uint64_t kTrv = 0xEC1BBDFFFE2DAD79ull;
static const uint8_t  kSet[7] = {0x01, 0x00, 0x00, 0x00, 0x01, 2, 0x02};

static zhc::Value num(float f)        { zhc::Value v{}; v.type = zhc::ValueType::Float; v.f = f; return v; }
static zhc::Value flag(bool b)        { zhc::Value v{}; v.type = zhc::ValueType::Bool; v.b = b; return v; }
static zhc::Value count(unsigned n)   { zhc::Value v{}; v.type = zhc::ValueType::Uint; v.u = n; return v; }
static zhc::Value text(const char* s) { zhc::Value v{}; v.type = zhc::ValueType::StringRef; v.str = s; return v; }
static void write(const char* key, const char* shown, const zhc::Value& v) {
    g_shown = shown;
    wake_hold(kTrv, key, false, 1, 0xEF00, kSet, sizeof(kSet), 0x11, 0, 0, 0, 0, 1, &v);
}
static std::size_t after_report(const char* key, const zhc::Value& v) {   // what is still held for the valve
    zhc::DispatchResult r{};
    r.merged.put(key, v);
    g_now += 60000;
    wake_seen(kTrv, 0x12EC, &r);
    return g_wake.pending(kTrv);
}

int main() {
    write("current_heating_setpoint", "17", num(21));
    expect("the hourly report still says 17: the 21 is kept and sent again",
           after_report("current_heating_setpoint", num(17)) == 1 && g_notified == 1);
    expect("a report of another key proves nothing", after_report("battery", num(80)) == 1);
    expect("the valve reports 21: done", after_report("current_heating_setpoint", num(21)) == 0);

    write("current_heating_setpoint", "17", num(21));
    expect("somebody turned the knob to 19: the 21 is dropped", after_report("current_heating_setpoint", num(19)) == 0);

    write("preset", "auto", text("manual"));
    expect("a word: the old one keeps the write", after_report("preset", text("auto")) == 1);
    expect("  the new one ends it", after_report("preset", text("manual")) == 0);

    const std::string week(400, '6');   // a week as JSON text, longer than a shadow slot
    write("schedule", week.c_str(), text("[1]"));
    const std::string reported = std::string(1, kZclJsonMark) + week;
    expect("a long text, reported again as JSON: kept", after_report("schedule", text(reported.c_str())) == 1);
    expect("  changed: dropped", after_report("schedule", text("[1]")) == 0);

    write("child_lock", "", text("LOCK"));
    expect("nothing shown before: any report ends it, as ever", after_report("child_lock", text("UNLOCK")) == 0);

    // A water valve that heard the ON and closed again by its own timer must not be opened a second time.
    write("state", "0", flag(true));
    expect("switched on: a report of off ends it", after_report("state", flag(false)) == 0);
    write("state", "0", count(1));   // what a rule's `zigbee.set Valve state ON` sends
    expect("switched on by a rule, as the number 1: the same", after_report("state", flag(false)) == 0);
    write("state", "OFF", text("ON"));
    expect("the words ON and OFF: the same", after_report("state", text("OFF")) == 0);
    write("state", "OFF", count(1));
    expect("a rule's 1 for a key that shows words: the same", after_report("state", text("OFF")) == 0);
    write("state", "1", flag(false));
    write("state", "0", count(1));   // off and on again before it woke
    expect("off, then on: a report of off ends it", after_report("state", flag(false)) == 0);
    write("state", "1", flag(false));
    expect("switched off: a report of on keeps it", after_report("state", flag(true)) == 1);
    expect("  a report of off ends it", after_report("state", flag(false)) == 0);
    write("local_temperature_calibration", "0", count(1));
    expect("a calibration from 0 to 1 is a setting: a report of 0 keeps it",
           after_report("local_temperature_calibration", num(0)) == 1);
    expect("  a report of 1 ends it", after_report("local_temperature_calibration", num(1)) == 0);
    write("system_mode", "off", text("heat"));
    expect("a mode from off to heat is a setting: kept", after_report("system_mode", text("off")) == 1 &&
           after_report("system_mode", text("heat")) == 0);

    g_log.clear();
    for (std::size_t i = 0; i < zhac_wake::kSlots; ++i) {
        g_now++;
        write(("k" + std::to_string(i)).c_str(), "1", num(2));
    }
    expect("a full queue is no news", g_log.empty());
    write("late", "1", num(2));
    expect("one too many: the log names the write that went",
           g_log.find("ec1bbdfffe2dad79 k0 ") != std::string::npos && g_wake.pending(kTrv) == zhac_wake::kSlots);

    std::printf("%s\n", g_failures ? "FAILED" : "OK");
    return g_failures ? 1 : 0;
}
