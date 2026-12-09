// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "device_cmd_json.h"

#include "esp_heap_caps.h"
#include "zcl_attribute.h"   // ZHAC_TEXT_MAX

#include <cstdio>
#include <cstring>

bool device_cmd_value_from_json(JsonVariantConst v, DevCmdValue* out, DevCmdText* text) {
    if (!out) return false;
    if (text && (v.is<JsonObjectConst>() || v.is<JsonArrayConst>())) {
        const size_t n = measureJson(v);
        if (n >= ZHAC_TEXT_MAX) return false;
        std::free(text->s);
        // The command's while, at most 1 KB: PSRAM, else wherever there is room (C10 fix round 1). free() takes both.
        text->s = static_cast<char*>(heap_caps_malloc(n + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!text->s) text->s = static_cast<char*>(std::malloc(n + 1));
        if (!text->s) return false;
        serializeJson(v, text->s, n + 1);
        *out = device_cmd_str(text->s);
        return true;
    }
    if (v.is<bool>())        { *out = device_cmd_bool(v.as<bool>()); return true; }
    if (v.is<const char*>()) { *out = device_cmd_str(v.as<const char*>()); return true; }
    if (v.is<long long>() || v.is<unsigned long long>()) { *out = device_cmd_int(v.as<long long>()); return true; }
    if (v.is<float>())       { *out = device_cmd_number(v.as<double>()); return true; }
    return false;
}

DevCmdResult device_cmd_set_json(uint64_t ieee, JsonVariantConst values, int32_t transition_ds, char* queued,
                                 size_t cap) {
    if (queued && cap) queued[0] = '\0';
    if (!values.is<JsonObjectConst>()) return DEVCMD_BAD_ARGS;
    DevCmdKeyValue kv[DEVCMD_MAX_KEYS];
    DevCmdText     text[DEVCMD_MAX_KEYS];   // an object or array value's JSON text, owned until the set returns
    size_t n = 0;
    for (JsonPairConst p : values.as<JsonObjectConst>()) {
        if (std::strcmp(p.key().c_str(), "transition") == 0) continue;
        if (n == DEVCMD_MAX_KEYS) return DEVCMD_BAD_ARGS;
        kv[n].key = p.key().c_str();
        if (!device_cmd_value_from_json(p.value(), &kv[n].v, &text[n])) return DEVCMD_BAD_VALUE;
        n++;
    }
    if (!n) return DEVCMD_BAD_ARGS;
    DevCmdResult res[DEVCMD_MAX_KEYS];
    const DevCmdResult r = device_cmd_set_many(ieee, 0, kv, n, transition_ds, res);
    if (!queued || !cap || device_cmd_accepted(r)) return r;
    size_t at = 0;
    for (size_t i = 0; i < n; ++i) {
        if (res[i] != DEVCMD_QUEUED) continue;
        const int w = std::snprintf(queued + at, cap - at, "%s%s", at ? ", " : "", kv[i].key);
        if (w < 0 || static_cast<size_t>(w) >= cap - at) break;   // cut at the last whole key
        at += static_cast<size_t>(w);
    }
    queued[at] = '\0';
    return r;
}
