// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// zhac.set_attr's values as device_cmd takes them: one value (bool / number / string), or a table
// {key = value, ...} that is ONE set message of several keys (device_cmd_set_many, round 2026-12-07 W6-T2:
// z2m's {"gradient": ..., "gradient_style": ...} reaches the converter together). Pure Lua C API, so it has a
// host test (test/attr_value).
#pragma once

extern "C" {
#include "lua.h"
}
#include <cmath>
#include <cstddef>

#include "device_cmd.h"

// The value at `idx`; false for anything but bool / number / string. An integral number is an integer (2.0 -> 2),
// as device_cmd_number decides.
inline bool lua_to_devcmd_value(lua_State* L, int idx, DevCmdValue* out) {
    switch (lua_type(L, idx)) {
        case LUA_TBOOLEAN: *out = device_cmd_bool(lua_toboolean(L, idx) != 0); return true;
        case LUA_TNUMBER: {
            if (lua_isinteger(L, idx)) { *out = device_cmd_int(lua_tointeger(L, idx)); return true; }
            const double d = static_cast<double>(lua_tonumber(L, idx));
            *out = d == std::floor(d) && std::fabs(d) < 9.2e18 ? device_cmd_int(static_cast<int64_t>(d))
                                                               : device_cmd_float(d);
            return true;
        }
        case LUA_TSTRING: *out = device_cmd_str(lua_tostring(L, idx)); return true;
        default: return false;
    }
}

// The table at `idx` as a set message: out[0..n) in Lua's traversal order (z2m's own order -- state first, last
// when "OFF" -- is the adapter's to apply). Returns n, or -1 for a key that is not a string, a value
// lua_to_devcmd_value refuses, an empty table or more than `cap` keys. The pointers stay valid while the table
// does (it stays on the caller's stack).
inline int lua_to_set_message(lua_State* L, int idx, DevCmdKeyValue* out, size_t cap) {
    idx = lua_absindex(L, idx);
    size_t n = 0;
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        // the key must already be a string: lua_tostring on a number key would change it under lua_next
        const bool ok = lua_type(L, -2) == LUA_TSTRING && n < cap && lua_to_devcmd_value(L, -1, &out[n].v);
        if (ok) out[n++].key = lua_tostring(L, -2);
        lua_pop(L, 1);
        if (!ok) { lua_pop(L, 1); return -1; }
    }
    return n ? static_cast<int>(n) : -1;
}
