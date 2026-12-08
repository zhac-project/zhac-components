// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "device_cmd_json.h"

#include "esp_heap_caps.h"
#include "zcl_attribute.h"   // ZHAC_TEXT_MAX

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
