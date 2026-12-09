// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The JSON `value` of device.attr.set / PUT attrs / an MQTT command, as every
// transport used to parse it on its own: bool, integer, decimal or string. A
// string that looks like a number stays a string (an enum option's raw code
// is the converter's business). Kept apart from device_cmd.h so callers
// without ArduinoJson (Lua, the rule engine) do not pull it in.
#pragma once

#include <cstdlib>

#include "ArduinoJson.h"
#include "device_cmd.h"

// The JSON text of an object or array value (round 2026-12-07 C10): z2m's
// composite writes (Ubisys LD6 configure_device_setup {"input_configurations":
// [...]}) reach the converter as a DEVCMD_STR of their JSON text, which the
// converter parses (zhc StringRef). Owns that text; the DevCmdValue's `s`
// points into it, so it must live until the set returns.
struct DevCmdText {
    char* s = nullptr;
    DevCmdText() = default;
    DevCmdText(const DevCmdText&) = delete;
    DevCmdText& operator=(const DevCmdText&) = delete;
    ~DevCmdText() { std::free(s); }
};

// Returns false for null; for an object or array too unless `text` is given,
// and then when its JSON text is ZHAC_TEXT_MAX bytes or more, or memory runs
// out (DEVCMD_BAD_VALUE territory).
bool device_cmd_value_from_json(JsonVariantConst v, DevCmdValue* out, DevCmdText* text = nullptr);

// A set message as JSON, z2m's shape ({"state": "ON", "brightness": 200}, {"gradient": [...], "gradient_style":
// "linear"}): ONE device_cmd_set_many, the members in order. A member named `transition` is the command's fade
// (z2m: an option of the message, never a device key) and is left to the caller; any other value converts as
// device_cmd_value_from_json (an object or array as its JSON text). Refused whole, nothing sent: not an object, no
// key, more than DEVCMD_MAX_KEYS keys (DEVCMD_BAD_ARGS), or a value that does not convert (DEVCMD_BAD_VALUE).
// Returns what device_cmd_set_many returns. `queued` (cap bytes, may be NULL): for an answer that is neither OK nor
// QUEUED, the keys that were queued all the same and will still apply ("a, b"; W6-B fix round 4, m-g: a message whose
// later RPC key found the queue full), else "".
DevCmdResult device_cmd_set_json(uint64_t ieee, JsonVariantConst values, int32_t transition_ds,
                                 char* queued = nullptr, size_t cap = 0);
