// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// zhac_lua_module.cpp — native Lua bindings for ZHAC.
//
// `zhac` module — the canonical scripting surface for ZHAC.
// Registrations (`on_attr_change`, `on_cron`, `on_mqtt`, `on_boot`)
// stash Lua function refs in the registry; the scheduler's event
// dispatcher (lua_scheduler.cpp) iterates them when EventBus frames
// arrive.

#include "sdkconfig.h"

#if CONFIG_LUA_ENGINE_ENABLED

#include <cinttypes>
#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "device_cmd.h"
#include "lua_script_migrate.h"   // LuaWdtPause
#include "lua_set_message.h"
#include "esp_timer.h"

#include "cron_parser.h"
#include "device_shadow.h"
#include "event_bus.h"
#include "mqtt_gw.h"
#include "tg_gw.h"
#include "zap_common.h"
#include "zap_store.h"
#include "zhc_adapter.h"
#include "zigbee_pool.h"

extern "C" {
#include "lua_internal.h"
#include "lua_scheduler.h"
}

static const char* TAG = "zhac_lua";

// Registry keys for the on_* handler tables. The scheduler reads the
// same keys by name — keep in sync with lua_scheduler.cpp::reg_key_for.
#define REG_ON_ATTR   "zhac_on_attr_refs"
#define REG_ON_CRON   "zhac_on_cron_refs"
#define REG_ON_MQTT   "zhac_on_mqtt_refs"
#define REG_ON_BOOT   "zhac_on_boot_refs"
#define REG_ON_RAW    "zhac_on_raw_refs"

namespace {

// Parse "0x…" / decimal / colon-separated 16-hex-char IEEE → uint64.
uint64_t parse_ieee_hex(const char* s) {
    if (!s) return 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    uint64_t v = 0;
    for (; *s; ++s) {
        char c = *s;
        if (c == ':' || c == '-') continue;
        if (c >= '0' && c <= '9')      v = (v << 4) | (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v = (v << 4) | (uint64_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = (v << 4) | (uint64_t)(c - 'A' + 10);
        else return 0;
    }
    return v;
}

int register_handler(lua_State* L, const char* reg_key) {
    luaL_checktype(L, 1, LUA_TFUNCTION);
    lua_getfield(L, LUA_REGISTRYINDEX, reg_key);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, reg_key);
    }
    const lua_Integer len = luaL_len(L, -1);
    lua_pushvalue(L, 1);
    lua_seti(L, -2, len + 1);
    lua_pop(L, 1);
    return 0;
}

// Documented form: on_x(filter1 [, filter2], fn). The entry becomes a table
// {fn=fn, a=filter1, b=filter2}; the scheduler checks the filter before it
// spawns a coroutine (lua_scheduler.cpp, entry_matches). A bare fn, the
// old form, is still accepted and receives every event. A nil filter
// matches anything. For cron the expression is parsed here (a bad one is a
// Lua error at registration, not a silent never-fires) and kept as `c`.
int register_filtered(lua_State* L, const char* reg_key, int nfilters, bool cron) {
    if (lua_gettop(L) == 1 && lua_isfunction(L, 1)) {
        if (cron) {
            // Old scripts may still call on_cron(fn); it never fired. Warn
            // instead of failing the whole script load.
            ESP_LOGW("lua_script", "zhac.on_cron(fn) without an expression is ignored; use on_cron(\"<cron>\", fn)");
            return 0;
        }
        return register_handler(L, reg_key);
    }
    luaL_checktype(L, nfilters + 1, LUA_TFUNCTION);
    for (int i = 1; i <= nfilters; ++i) {
        if (!lua_isnil(L, i)) luaL_checkstring(L, i);
    }
    lua_getfield(L, LUA_REGISTRYINDEX, reg_key);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, reg_key);
    }
    lua_createtable(L, 0, 4);
    lua_pushvalue(L, nfilters + 1);
    lua_setfield(L, -2, "fn");
    static const char* const kNames[] = { "a", "b" };
    for (int i = 1; i <= nfilters; ++i) {
        if (lua_isnil(L, i)) continue;
        lua_pushvalue(L, i);
        lua_setfield(L, -2, kNames[i - 1]);
    }
    if (cron) {
        auto* ce = static_cast<CronExpr*>(lua_newuserdatauv(L, sizeof(CronExpr), 0));
        if (!cron_parse(lua_tostring(L, 1), *ce)) {
            return luaL_error(L, "zhac.on_cron: bad cron expression '%s'", lua_tostring(L, 1));
        }
        lua_setfield(L, -2, "c");
    }
    const lua_Integer len = luaL_len(L, -2);
    lua_seti(L, -2, len + 1);
    lua_pop(L, 1);
    return 0;
}

}  // namespace

// ── zhac.log(level_or_msg [, msg]) ────────────────────────────────────
static int l_zhac_log(lua_State* L) {
    const int top = lua_gettop(L);
    const char* msg;
    char level = 'I';
    if (top >= 2) {
        level = luaL_checkstring(L, 1)[0];
        msg   = luaL_checkstring(L, 2);
    } else {
        msg = luaL_checkstring(L, 1);
    }
    switch (level) {
        case 'e': case 'E': ESP_LOGE("lua_script", "%s", msg); break;
        case 'w': case 'W': ESP_LOGW("lua_script", "%s", msg); break;
        case 'd': case 'D': ESP_LOGD("lua_script", "%s", msg); break;
        default:            ESP_LOGI("lua_script", "%s", msg); break;
    }
    return 0;
}

// ── zhac.millis() → integer ───────────────────────────────────────────
static int l_zhac_millis(lua_State* L) {
    lua_pushinteger(L, (lua_Integer)(esp_timer_get_time() / 1000LL));
    return 1;
}

// ── zhac.sleep(ms) — yield until the timer fires. Coroutine-only. ────
static int l_zhac_sleep(lua_State* L) {
    const lua_Integer delay = luaL_checkinteger(L, 1);
    if (delay < 0) return luaL_error(L, "zhac.sleep: negative delay");

    if (lua_pushthread(L) == 1) {
        lua_pop(L, 1);
        return luaL_error(L, "zhac.sleep must be called from a coroutine");
    }
    const int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    if (ref == LUA_NOREF) return luaL_error(L, "zhac.sleep: out of registry");

    if (!lua_scheduler_sleep(ref, (uint32_t)delay)) {
        luaL_unref(L, LUA_REGISTRYINDEX, ref);
        return luaL_error(L, "zhac.sleep: timer pool exhausted");
    }
    return lua_yield(L, 0);
}

// ── zhac.set_attr(ieee_hex, key, value) → true | "queued" | false [, reason when false] ──
// ── zhac.set_attr(ieee_hex, {key = value, ...}) → the same, for one message of several keys ──
// bool / integer / decimal / string, through device_cmd. The table form is ONE message (device_cmd_set_many): a
// converter that takes two keys together (Hue gradient + gradient_style) gets both; false and the first reason
// when any key failed. "queued" (truthy, so `if zhac.set_attr(...)` still holds): a Shelly RPC setting the hub sends
// in the background; its state changes once the device confirms (W6-B fix round 4).
static int l_zhac_set_attr(lua_State* L) {
    const char* ieee_s = luaL_checkstring(L, 1);
    const bool table = lua_istable(L, 2);
    const char* key = table ? nullptr : luaL_checkstring(L, 2);
    const uint64_t ieee = parse_ieee_hex(ieee_s);
    if (!ieee) {
        ESP_LOGW(TAG, "set_attr: bad ieee '%s'", ieee_s);
        lua_pushboolean(L, 0);
        return 1;
    }
    // One attribute-set path for every transport (device_cmd): pool
    // snapshot, value dispatch, optimistic shadow. bool / integer / decimal /
    // string go to the converter as such; an integer-only converter refuses
    // a decimal and this returns false.
    DevCmdKeyValue kv[DEVCMD_MAX_KEYS];
    int n = 1;
    if (table) {
        n = lua_to_set_message(L, 2, kv, DEVCMD_MAX_KEYS);
        if (n < 0) return luaL_error(L, "zhac.set_attr: a table of 1..%d string keys with bool/number/string values",
                                     DEVCMD_MAX_KEYS);
    } else {
        kv[0].key = key;
        if (!lua_to_devcmd_value(L, 3, &kv[0].v)) return luaL_error(L, "zhac.set_attr: value must be bool/number/string");
    }
    // With the radio out of buffers each frame waits up to 4 s: longer in all than the watchdog allows TaskLua.
    DevCmdResult r;
    const int64_t sent_at = esp_timer_get_time();
    {
        LuaWdtPause wdt;
        r = device_cmd_set_many(ieee, 0, kv, static_cast<size_t>(n), -1, nullptr);
    }
    lua_scheduler_radio_waited(L, esp_timer_get_time() - sent_at);
    if (r == DEVCMD_NOT_FOUND) ESP_LOGW(TAG, "set_attr: device 0x%016" PRIx64 " not in pool", ieee);
    else if (!device_cmd_accepted(r)) ESP_LOGW(TAG, "set_attr: 0x%016" PRIx64 " %s: %s", ieee, table ? "(message)" : key,
                                               device_cmd_result_str(r));
    if (r == DEVCMD_QUEUED) {
        lua_pushliteral(L, "queued");
        return 1;
    }
    lua_pushboolean(L, r == DEVCMD_OK);
    if (r == DEVCMD_OK) return 1;
    lua_pushstring(L, device_cmd_result_str(r));   // false, and why (C10 fix round 2)
    return 2;
}

// ── zhac.get_attr(ieee_hex, key) → int|string|bool|nil ───────────────
static int l_zhac_get_attr(lua_State* L) {
    const char* ieee_s = luaL_checkstring(L, 1);
    const char* key    = luaL_checkstring(L, 2);
    const uint64_t ieee = parse_ieee_hex(ieee_s);
    if (!ieee) { lua_pushnil(L); return 1; }

    ShadowAttr a;   // one slot by key: every key of the device, not the first 32, and no array on this stack
    if (!device_shadow_get_attr(ieee, key, &a)) {
        lua_pushnil(L);
        return 1;
    }
    switch (a.val_type) {
        case VAL_BOOL: lua_pushboolean(L, a.int_val != 0); break;
        case VAL_STR: {   // a long text whole (C10); one whose text is gone reads as nil
            ShadowText t;
            if (device_shadow_text(ieee, key, a.str_val, &t)) lua_pushlstring(L, t.s, t.len);
            else lua_pushnil(L);
            break;
        }
        default:       lua_pushinteger(L, (lua_Integer)a.int_val); break;
    }
    return 1;
}

// ── zhac.publish(topic, payload [, qos [, retain]]) ──────────────────
static int l_zhac_publish(lua_State* L) {
    const char* topic        = luaL_checkstring(L, 1);
    size_t      payload_len  = 0;
    const char* payload      = luaL_checklstring(L, 2, &payload_len);
    const int   qos          = (int)luaL_optinteger(L, 3, 0);
    const bool  retain       = lua_toboolean(L, 4) != 0;
    mqtt_gw_publish(topic, payload, payload_len, qos, retain);
    return 0;
}

// ── zhac.event(name) — fire a named RULE_EVENT ───────────────────────
static int l_zhac_event(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    Event ev{};
    ev.type = EventType::RULE_EVENT;
    auto* p = reinterpret_cast<RuleEventPayload*>(ev.data);
    std::strncpy(p->name, name, sizeof(p->name) - 1);
    p->name[sizeof(p->name) - 1] = '\0';
    event_bus_publish(ev);
    return 0;
}

// ── zhac.telegram_settoken(token) ────────────────────────────────────
static int l_zhac_telegram_settoken(lua_State* L) {
    const char* token = luaL_checkstring(L, 1);
    bool ok = tg_gw_settoken(token);
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

// ── zhac.telegram_setchat(chat_id) ───────────────────────────────────
static int l_zhac_telegram_setchat(lua_State* L) {
    const char* chat = luaL_checkstring(L, 1);
    bool ok = tg_gw_setchat(chat);
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

// ── zhac.telegram_send(text [, chat [, parse_mode]]) ───────────────
static int l_zhac_telegram_send(lua_State* L) {
    const char* text = luaL_checkstring(L, 1);
    const char* chat = lua_isnoneornil(L, 2) ? nullptr : luaL_checkstring(L, 2);
    const char* pm   = lua_isnoneornil(L, 3) ? nullptr : luaL_checkstring(L, 3);
    bool ok = tg_gw_send(text, chat, pm);
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

// ── on_* registrations ───────────────────────────────────────────────
// on_attr_change(ieee_hex, key, fn) · on_mqtt(topic, fn) · on_cron(expr, fn);
// each also takes a bare fn (every event; not for cron).
static int l_zhac_on_attr_change(lua_State* L) { return register_filtered(L, REG_ON_ATTR, 2, false); }
static int l_zhac_on_cron       (lua_State* L) { return register_filtered(L, REG_ON_CRON, 1, true); }
static int l_zhac_on_mqtt       (lua_State* L) { return register_filtered(L, REG_ON_MQTT, 1, false); }
static int l_zhac_on_boot       (lua_State* L) { return register_handler(L, REG_ON_BOOT); }
static int l_zhac_on_zcl_raw    (lua_State* L) { return register_handler(L, REG_ON_RAW);  }

// ── Module table ──────────────────────────────────────────────────────
static const luaL_Reg kZhacLib[] = {
    {"log",              l_zhac_log},
    {"millis",           l_zhac_millis},
    {"sleep",            l_zhac_sleep},
    {"set_attr",         l_zhac_set_attr},
    {"get_attr",         l_zhac_get_attr},
    {"publish",          l_zhac_publish},
    {"mqtt_publish",     l_zhac_publish},
    {"event",            l_zhac_event},
    {"telegram_settoken", l_zhac_telegram_settoken},
    {"telegram_setchat",  l_zhac_telegram_setchat},
    {"telegram_send",     l_zhac_telegram_send},
    {"on_attr_change",   l_zhac_on_attr_change},
    {"on_cron",          l_zhac_on_cron},
    {"on_mqtt",          l_zhac_on_mqtt},
    {"on_boot",          l_zhac_on_boot},
    {"on_zcl_raw",       l_zhac_on_zcl_raw},
    {NULL, NULL},
};

static const luaL_Reg* s_zhac_ext = nullptr;
extern "C" void lua_engine_set_zhac_extension(const luaL_Reg* fns) { s_zhac_ext = fns; }

extern "C" int luaopen_zhac(lua_State* L) {
    luaL_newlib(L, kZhacLib);
    if (s_zhac_ext) luaL_setfuncs(L, s_zhac_ext, 0);
    return 1;
}

#endif
