// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// LU-01 (review 2026-10-24): a bare `coroutine.yield()` (not via zhac.sleep)
// used to leak one slot of CONFIG_LUA_ENGINE_MAX_COROUTINES — the thread was
// orphaned but the live-coroutine count was never decremented, so after 64 such
// yields the whole engine refused every handler/cron/run forever.
//
// This pulls in the REAL scheduler (src/lua_scheduler.cpp) so it drives the
// actual static resume_and_settle() / spawn_coroutine() against the vendored
// Lua, and reads the real lua_scheduler_live_count(). Its ESP/FreeRTOS includes
// resolve to the host stubs in ./stubs.
//
// Fails on the pre-fix scheduler: the bare-yield path skipped
// lua_scheduler_coroutine_exit(), so the count stayed elevated.
//
// It also covers LU-02's scheduler half (cases D/E): the real runaway hook must
// set the over-budget flag the sandbox's pcall/xpcall read (the real
// lua_sandbox.c is linked too), arm_resume_deadline must clear it, and under the
// real hook a pcall-wrapped runaway is killed rather than caught.
// test_runaway.cpp covers the sandbox half with a stand-in flag.
//
// Run with PATH=/usr/bin first if ESP-IDF is active (its `as` breaks g++).
#include <cassert>
#include <chrono>
#include <cstdio>

// The whole scheduler TU — brings in its statics (resume_and_settle, ...).
#include "../../src/lua_scheduler.cpp"
#include "mqtt_payload.h"

#include <string>

// ── host stand-ins for symbols defined in other firmware TUs ──────────
// None are exercised by the yield paths under test; they only need to link.
extern "C" lua_State* g_L = nullptr;
extern "C" size_t   lua_engine_heap_used_bytes(void) { return 0; }
extern "C" size_t   lua_engine_heap_peak_bytes(void) { return 0; }
extern "C" lua_State* lua_engine_new_state(lua_CFunction) { return nullptr; }
extern "C" uint16_t lua_script_cache_list(LuaScriptEntry*, uint16_t) { return 0; }
extern "C" int      lua_script_cache_read(const char*, char*, size_t) { return -1; }
// A real monotonic clock: the LU-01 yields finish far inside the 50 ms budget,
// while cases D/E run a resume past it so the real hook fires. Case G moves it.
static int64_t s_moved_us = 0;
int64_t esp_timer_get_time(void) {
    using namespace std::chrono;
    return s_moved_us + duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}
esp_reset_reason_t esp_reset_reason(void) { return ESP_RST_POWERON; }

// A zhac.sleep-style binding: arms a timer slot (the real continuation path),
// then yields. Exercises s_sleep_armed so the fix must NOT exit this coroutine.
static int test_sleep(lua_State* L) {
    lua_pushthread(L);
    const int r = luaL_ref(L, LUA_REGISTRYINDEX);
    lua_scheduler_sleep(r, 0);
    return lua_yield(L, 0);
}

// zhac.set_attr with the radio out of buffers: 4 s pass inside the call.
static int s_radio_waits = 0;
static int test_radio_wait(lua_State* L) {
    s_moved_us += 4000000;
    s_radio_waits++;
    lua_scheduler_radio_waited(L, 4000000);
    return 0;
}

// Spawn the chunk `src` as a scheduler coroutine and drive one resume.
static void spawn_and_settle(lua_State* L, const char* src, const char* ctx) {
    assert(luaL_loadstring(L, src) == LUA_OK);   // the chunk is the coroutine body
    int ref = LUA_NOREF;
    lua_State* co = spawn_coroutine(L, &ref);
    assert(co);
    resume_and_settle(L, co, ref, 0, ctx, nullptr);
}

// zhac.on_cron(expr, function() <body> end), as the binding stores it.
static void on_cron(lua_State* L, const char* expr, const char* body) {
    if (lua_getfield(L, LUA_REGISTRYINDEX, "zhac_on_cron_refs") != LUA_TTABLE) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, "zhac_on_cron_refs");
    }
    lua_newtable(L);
    assert(cron_parse(expr, *static_cast<CronExpr*>(lua_newuserdatauv(L, sizeof(CronExpr), 0))));
    lua_setfield(L, -2, "c");
    assert(luaL_loadstring(L, body) == LUA_OK);
    lua_setfield(L, -2, "fn");
    lua_seti(L, -2, luaL_len(L, -2) + 1);
    lua_pop(L, 1);
}
static std::string ran(lua_State* L) {   // what the handlers added to `ran`, and start again
    lua_getglobal(L, "ran");
    const std::string s = lua_tostring(L, -1);
    lua_pop(L, 1);
    lua_pushliteral(L, "");
    lua_setglobal(L, "ran");
    return s;
}

int main() {
    g_L = luaL_newstate();
    assert(g_L);
    luaL_openlibs(g_L);
    lua_pushcfunction(g_L, test_sleep);
    lua_setglobal(g_L, "test_sleep");

    // A: a bare coroutine.yield() must balance the live count (orphan released).
    const uint16_t base = lua_scheduler_live_count();
    assert(luaL_loadstring(g_L, "coroutine.yield()") == LUA_OK);
    int ref = LUA_NOREF;
    lua_State* co = spawn_coroutine(g_L, &ref);
    assert(co && lua_scheduler_live_count() == base + 1);   // spawn counted it
    resume_and_settle(g_L, co, ref, 0, "bare-yield", nullptr);
    assert(lua_scheduler_live_count() == base);             // FAILS pre-fix (stays base+1)
    std::printf("  ok: bare coroutine.yield() balances the live count (%u)\n",
                (unsigned)lua_scheduler_live_count());

    // B: a zhac.sleep-style yield keeps its slot (the timer continuation owns it).
    const uint16_t base2 = lua_scheduler_live_count();
    spawn_and_settle(g_L, "test_sleep()", "sleep-yield");
    assert(lua_scheduler_live_count() == base2 + 1);        // still parked, not exited
    std::printf("  ok: zhac.sleep-style yield keeps its slot (%u)\n",
                (unsigned)lua_scheduler_live_count());

    // C: 100 bare yields do not accrete (pre-fix this blows past the 64 cap).
    const uint16_t base3 = lua_scheduler_live_count();
    for (int i = 0; i < 100; ++i) spawn_and_settle(g_L, "coroutine.yield()", "bare-yield-loop");
    assert(lua_scheduler_live_count() == base3);            // FAILS pre-fix (base3 + 100)
    std::printf("  ok: 100 bare yields leave the live count flat (%u)\n",
                (unsigned)lua_scheduler_live_count());

    // D (LU-02, real hook): a resume driven past LUA_RESUME_DEADLINE_US sets the
    // over-budget flag the sandbox's pcall/xpcall read; arm_resume_deadline,
    // which every resume starts with, clears it again.
    lua_State* L2 = luaL_newstate();
    assert(L2);
    luaL_openlibs(L2);
    assert(lua_engine_sandbox_apply(L2));                  // the real kill-aware pcall/xpcall
    assert(!lua_scheduler_resume_over_budget());
    const uint16_t base4 = lua_scheduler_live_count();
    spawn_and_settle(L2, "while true do end", "runaway"); // the real hook raises at the deadline
    assert(lua_scheduler_resume_over_budget());            // FAILS if the hook stops setting it
    assert(lua_scheduler_live_count() == base4);           // the killed coroutine was settled
    lua_State* t = lua_newthread(L2);
    arm_resume_deadline(t);
    lua_pop(L2, 1);
    assert(!lua_scheduler_resume_over_budget());           // FAILS if arm stops clearing it
    std::printf("  ok: the real hook sets the over-budget flag; arm_resume_deadline clears it\n");

    // E (LU-02, end to end): under the real hook a pcall-wrapped runaway is
    // killed, not caught — the statement after the pcall never runs.
    const uint32_t errs = lua_scheduler_error_count();
    spawn_and_settle(L2, "pcall(function() while true do end end) caught = true", "pcall-runaway");
    lua_getglobal(L2, "caught");
    assert(lua_isnil(L2, -1));                             // FAILS if the pcall swallowed the kill
    lua_pop(L2, 1);
    assert(lua_scheduler_error_count() == errs + 1);       // the resume ended in the kill
    assert(lua_scheduler_live_count() == base4);
    std::printf("  ok: a pcall-wrapped runaway under the real hook is killed, not caught\n");

    // G: the time a command waits for the radio is not the script's own: the rest of a long scene still goes out.
    // A loop of such commands does end, with the first one past 30 s of waiting.
    lua_pushcfunction(L2, test_radio_wait);
    lua_setglobal(L2, "radio_wait");
    const uint32_t errs2 = lua_scheduler_error_count();
    spawn_and_settle(L2, "for i = 1, 5 do radio_wait(); for j = 1, 2000 do end end scene = true", "scene");
    lua_getglobal(L2, "scene");
    assert(lua_toboolean(L2, -1));                         // FAILS if the wait counts
    lua_pop(L2, 1);
    assert(lua_scheduler_error_count() == errs2);
    // 7 x 4 s fit in 30 s, the eighth does not. A thousand instructions between two looks of the hook are ~200
    // commands: without the look right after the wait the first loop ran for 11 minutes.
    uint32_t killed = errs2;
    for (const char* loop : {"while true do radio_wait() end", "for lamp = 1, 60 do radio_wait() end all = true",
                             "while true do pcall(radio_wait) end"}) {
        s_radio_waits = 0;
        spawn_and_settle(L2, loop, "command-runaway");
        std::printf("     %d waits: %s\n", s_radio_waits, loop);
        assert(lua_scheduler_error_count() == ++killed);
        assert(s_radio_waits == 8);
    }
    lua_getglobal(L2, "all");
    assert(lua_isnil(L2, -1));
    lua_pop(L2, 1);
    // A handler that used the whole allowance and sleeps: its next resume is looked at every 1000 instructions again,
    // not at every one.
    lua_pushcfunction(L2, [](lua_State* L) { s_moved_us += 2000000; lua_scheduler_radio_waited(L, 2000000); return 0; });
    lua_setglobal(L2, "radio_wait_2");
    lua_pushcfunction(L2, [](lua_State* L) { lua_pushinteger(L, lua_gethookcount(L)); return 1; });
    lua_setglobal(L2, "hook_count");
    lua_pushcfunction(L2, test_sleep);
    lua_setglobal(L2, "test_sleep");
    assert(luaL_loadstring(L2, "for i = 1, 7 do radio_wait() end radio_wait_2() before = hook_count() test_sleep() "
                               "after = hook_count()") == LUA_OK);
    int ref2 = LUA_NOREF;
    lua_State* co2 = spawn_coroutine(L2, &ref2);
    resume_and_settle(L2, co2, ref2, 0, "allowance used", nullptr);
    resume_and_settle(L2, co2, ref2, 0, "allowance used, next resume", nullptr);
    assert(lua_scheduler_error_count() == killed);
    lua_getglobal(L2, "before");
    lua_getglobal(L2, "after");
    assert(lua_tointeger(L2, -2) == 1);
    assert(lua_tointeger(L2, -1) == LUA_RESUME_HOOK_COUNT);
    lua_pop(L2, 2);
    std::printf("  ok: waiting for the radio does not count as run time, up to 30 s\n");

    // H: a handler that waits for the radio keeps this loop away from the clock: what came due meanwhile runs, once
    // and in the order of the clock. An hour the clock was set ahead does not.
    lua_pushliteral(L2, "");
    lua_setglobal(L2, "ran");
    on_cron(L2, "30 0 7 * * *", "ran = ran .. 'C'");
    on_cron(L2, "0 0 7 * * *", "ran = ran .. 'A'");
    on_cron(L2, "* * * * * *", "ran = ran .. '*'");
    setenv("TZ", "UTC0", 1);
    tzset();
    constexpr time_t kSeven = 1798761600 + 7 * 3600;   // 2027-01-01
    cron_tick(L2, kSeven - 1, 1000);
    assert(ran(L2) == "*");
    cron_tick(L2, kSeven - 1, 1000);
    assert(ran(L2).empty());
    cron_tick(L2, kSeven + 69, 1070);
    assert(ran(L2) == "A*C");                              // FAILS when only 5 s are caught up
    cron_tick(L2, kSeven + 86400 - 1800, 1071);
    assert(ran(L2) == "*");
    cron_tick(L2, kSeven + 86400 + 1800, 1072);
    assert(ran(L2) == "*");
    std::printf("  ok: schedules due during a long wait run once each, those of a clock set ahead do not\n");
    lua_close(L2);

    // F (LU-05): MQTT and raw-frame strings reach Lua bounded by their fields. A producer that fills a
    // field to its end, with no NUL, must not make the push read on into the next field or past the event.
    {
        struct { EventArgs e; char after[8]; } b;
        std::memset(&b, 'x', sizeof(b));
        b.after[sizeof(b.after) - 1] = '\0';
        size_t n = 0;
        b.e.kind = LUA_EVT_MQTT;
        assert(push_event_args(g_L, &b.e) == 2);
        lua_tolstring(g_L, -2, &n); assert(n == sizeof(MqttMsgEvent::topic));     // FAILS pre-fix (103)
        lua_tolstring(g_L, -1, &n); assert(n == sizeof(MqttMsgEvent::payload));   // FAILS pre-fix (39)
        lua_pop(g_L, 2);
        b.e.kind = LUA_EVT_RAW;
        assert(push_event_args(g_L, &b.e) == 1);
        lua_getfield(g_L, -1, "hex");
        lua_tolstring(g_L, -1, &n); assert(n == sizeof(ZclRawEvent::payload_hex)); // FAILS pre-fix (87)
        lua_pop(g_L, 2);
        std::printf("  ok: MQTT topic/payload and raw hex are bounded by their fields\n");
    }

    // F2 (research 2026-11-18 A12): a payload too long for the event's field reaches Lua whole, from
    // mqtt_payload, while it is one of the last 16 long ones; a short one as before.
    {
        EventArgs e{};
        e.kind = LUA_EVT_MQTT;
        auto& m = *reinterpret_cast<MqttMsgEvent*>(e.payload);
        std::strcpy(m.topic, "zhac/x");
        const std::string json = R"({"temperature":21.5,"humidity":48.2,"battery":90})";
        mqtt_msg_set_payload(m, json.data(), json.size());
        size_t n = 0;
        assert(push_event_args(g_L, &e) == 2);
        const char* got = lua_tolstring(g_L, -1, &n);
        assert(n == json.size() && std::memcmp(got, json.data(), n) == 0);   // FAILS pre-fix (27)
        lua_tolstring(g_L, -2, &n); assert(n == 6);
        lua_pop(g_L, 2);
        mqtt_msg_set_payload(m, "on", 2);
        assert(push_event_args(g_L, &e) == 2);
        got = lua_tolstring(g_L, -1, &n);
        assert(n == 2 && std::memcmp(got, "on", 2) == 0);
        lua_pop(g_L, 2);
        std::printf("  ok: a long MQTT payload reaches Lua whole\n");
    }

    lua_close(g_L);
    std::printf("lua_coro_leak_tests: ok\n");
    return 0;
}
