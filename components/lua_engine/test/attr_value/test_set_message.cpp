// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// zhac.set_attr's table form (src/lua_set_message.h, W6-T2): {key = value, ...} is one set message.
extern "C" {
#include "lauxlib.h"
#include "lualib.h"
}
#include "lua_set_message.h"

#include <cstdio>
#include <cstring>

static int g_fail = 0;
static void expect(const char* what, bool ok) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_fail++;
}

// Runs `chunk` (which returns a table) and converts it.
static int convert(lua_State* L, const char* chunk, DevCmdKeyValue* out, size_t cap) {
    lua_settop(L, 0);
    if (luaL_dostring(L, chunk) != LUA_OK) return -2;
    return lua_to_set_message(L, 1, out, cap);
}
static const DevCmdKeyValue* find(const DevCmdKeyValue* kv, int n, const char* key) {
    for (int i = 0; i < n; ++i)
        if (std::strcmp(kv[i].key, key) == 0) return &kv[i];
    return nullptr;
}

int main() {
    lua_State* L = luaL_newstate();
    DevCmdKeyValue kv[DEVCMD_MAX_KEYS];

    int n = convert(L, "return {gradient = '[\"#ff0000\"]', gradient_style = 'linear', brightness = 200, "
                       "level = 2.0, offset = 1.5, state = true}", kv, DEVCMD_MAX_KEYS);
    expect("a table of six keys is a message of six", n == 6);
    const DevCmdKeyValue* g = find(kv, n, "gradient_style");
    expect("text stays text", g && g->v.kind == DEVCMD_STR && std::strcmp(g->v.s, "linear") == 0);
    const DevCmdKeyValue* b = find(kv, n, "brightness");
    expect("an integer is an integer", b && b->v.kind == DEVCMD_INT && b->v.i == 200);
    const DevCmdKeyValue* l = find(kv, n, "level");
    expect("2.0 is the integer 2", l && l->v.kind == DEVCMD_INT && l->v.i == 2);
    const DevCmdKeyValue* o = find(kv, n, "offset");
    expect("1.5 stays a decimal", o && o->v.kind == DEVCMD_FLOAT && o->v.f == 1.5);
    const DevCmdKeyValue* s = find(kv, n, "state");
    expect("a boolean is a boolean", s && s->v.kind == DEVCMD_BOOL && s->v.b);

    expect("a number key is refused", convert(L, "return {[1] = 5}", kv, DEVCMD_MAX_KEYS) == -1);
    expect("a table value is refused", convert(L, "return {a = {}}", kv, DEVCMD_MAX_KEYS) == -1);
    expect("an empty table is refused", convert(L, "return {}", kv, DEVCMD_MAX_KEYS) == -1);
    expect("more keys than the message holds are refused", convert(L, "return {a = 1, b = 2, c = 3}", kv, 2) == -1);
    expect("the stack is left as it was", lua_gettop(L) == 1);

    lua_close(L);
    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
