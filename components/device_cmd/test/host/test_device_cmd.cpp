// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// The attribute-set contract, pinned once for every transport.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include "device_cmd.h"
#include "device_cmd_json.h"
#include "esp_timer.h"
#include "zap_store.h"
#include "zcl_attribute.h"
#include "zhc_adapter.h"   // ZHAC_TRANSITION_UNSET
#include "test_stubs.h"

static int g_fail = 0;
#define CHECK(c, m) do { if (c) std::printf("PASS: %s\n", m); else { std::printf("FAIL: %s\n", m); g_fail++; } } while (0)
static const uint64_t IEEE = 0x00158D0007A1B2C3ULL;

static void arm() { stub_reset(); stub_pool_set(IEEE, 0x3F1A, 2, "TS0601", "_TZE200_abc"); }

static uint64_t    g_local_ieee = 0;
static char        g_local_key[32];
static DevCmdValue g_local_v{};

static int      g_removed_calls = 0;
static uint64_t g_removed_ieee  = 0;

int main() {
    // bool: adapter bool, shadow VAL_BOOL, device default endpoint, lock released before the send
    arm();
    DevCmdValue v = device_cmd_bool(true);
    CHECK(device_cmd_set_attr(IEEE, 0, "state", &v) == DEVCMD_OK, "bool state -> OK");
    CHECK(std::strcmp(g_send.kind, "bool") == 0 && g_send.b && g_send.ep == 2 && g_send.nwk == 0x3F1A &&
          std::strcmp(g_send.model, "TS0601") == 0 && std::strcmp(g_send.manu, "_TZE200_abc") == 0,
          "bool reaches the adapter with the device's identity and default endpoint");
    CHECK(!g_send.locked_during_send, "pool lock is released before the radio send");
    CHECK(g_send.transition_ds == ZHAC_TRANSITION_UNSET, "bool: no transition is handed to the adapter when no option is set");
    CHECK(g_shadow.writes == 1 && g_shadow.vt == VAL_BOOL && g_shadow.val == 1 && std::strcmp(g_shadow.key, "state") == 0,
          "bool mirrors into the shadow as VAL_BOOL");

    // integer: uint path; "state" as an integer still mirrors as VAL_BOOL
    arm(); v = device_cmd_int(128);
    CHECK(device_cmd_set_attr(IEEE, 0, "brightness", &v) == DEVCMD_OK && std::strcmp(g_send.kind, "uint") == 0 && g_send.u == 128,
          "integer 128 -> adapter uint 128");
    CHECK(g_send.transition_ds == ZHAC_TRANSITION_UNSET, "uint: no transition is handed to the adapter when no option is set");
    CHECK(g_shadow.writes == 1 && g_shadow.vt == VAL_INT && g_shadow.val == 128, "integer mirrors as VAL_INT");
    arm(); v = device_cmd_int(0);
    device_cmd_set_attr(IEEE, 0, "state", &v);
    CHECK(g_shadow.vt == VAL_BOOL && g_shadow.val == 0, "integer 0 on \"state\" mirrors as VAL_BOOL");

    // negative integer: not a uint; goes as a number (Int), shadow VAL_INT -5
    arm(); v = device_cmd_int(-5);
    CHECK(device_cmd_set_attr(IEEE, 0, "offset", &v) == DEVCMD_OK && std::strcmp(g_send.kind, "number") == 0 && g_send.f == -5.0,
          "negative integer -> adapter number -5");
    CHECK(g_send.transition_ds == ZHAC_TRANSITION_UNSET, "number: no transition is handed to the adapter when no option is set");
    CHECK(g_shadow.vt == VAL_INT && g_shadow.val == -5, "negative integer mirrors as VAL_INT -5");

    // decimal: float path, shadow VAL_FLOAT x100
    arm(); v = device_cmd_float(21.5);
    CHECK(device_cmd_set_attr(IEEE, 0, "current_heating_setpoint", &v) == DEVCMD_OK &&
          std::strcmp(g_send.kind, "float") == 0 && g_send.f == 21.5, "decimal 21.5 -> adapter float 21.5");
    CHECK(g_send.transition_ds == ZHAC_TRANSITION_UNSET, "float: no transition is handed to the adapter when no option is set");
    CHECK(g_shadow.writes == 1 && g_shadow.vt == VAL_FLOAT && g_shadow.val == 2150, "decimal mirrors as VAL_FLOAT 2150");

    // string: string path; offered to the shadow as text, which keeps it only
    // for a key the device itself reported as text
    arm(); v = device_cmd_str("restore");
    CHECK(device_cmd_set_attr(IEEE, 0, "power_outage_memory", &v) == DEVCMD_OK &&
          std::strcmp(g_send.kind, "string") == 0 && std::strcmp(g_send.s, "restore") == 0, "string -> adapter string");
    CHECK(g_send.transition_ds == ZHAC_TRANSITION_UNSET, "string: no transition is handed to the adapter when no option is set");
    CHECK(g_shadow.writes == 0 && g_shadow.str_writes == 0 && g_shadow.text_writes == 1 &&
          std::strcmp(g_shadow.text_val, "restore") == 0 && std::strcmp(g_shadow.text_key, "power_outage_memory") == 0,
          "string offered to the shadow as text");
    CHECK(!g_shadow.text_create && std::strcmp(g_state_key_asked, "power_outage_memory") == 0,
          "a key the definition does not expose as state is not created");

    // a setting the light never reports (z2m STATE_SET, convertSet returns it as
    // state): the shadow may create it, so the UI shows what was set
    arm(); v = device_cmd_str("previous"); g_state_key = true;
    CHECK(device_cmd_set_attr(IEEE, 0, "color_power_on_behavior", &v) == DEVCMD_OK &&
          g_shadow.text_writes == 1 && g_shadow.text_create &&
          std::strcmp(g_shadow.text_val, "previous") == 0, "a state setting is created in the shadow");

    // color_hex: refused before any send when it is not #rrggbb, or is black
    arm(); v = device_cmd_str("orange");
    CHECK(device_cmd_set_attr(IEEE, 0, "color_hex", &v) == DEVCMD_BAD_COLOUR && g_send.calls == 0,
          "bad colour refused, nothing sent");
    CHECK(std::strcmp(device_cmd_result_str(DEVCMD_BAD_COLOUR), "colour must be #rrggbb, not black") == 0,
          "bad colour wording names black");
    arm(); v = device_cmd_str("#000000");
    CHECK(device_cmd_set_attr(IEEE, 0, "color_hex", &v) == DEVCMD_BAD_COLOUR &&
          device_cmd_set_attr(IEEE, 0, "color_hex_l2", &v) == DEVCMD_BAD_COLOUR &&
          g_send.calls == 0 && g_shadow.writes == 0 && g_shadow.str_writes == 0,
          "black refused before anything is sent or stored");
    // color_hex: sent as a string; mirrored as the light will report it (the
    // adapter's colour state: the colour at full brightness), with its mode
    arm(); v = device_cmd_str("#34C759");
    CHECK(device_cmd_set_attr(IEEE, 0, "color_hex", &v) == DEVCMD_OK && std::strcmp(g_send.kind, "string") == 0 &&
          std::strcmp(g_send.s, "#34C759") == 0, "colour goes to the adapter as a string");
    CHECK(g_shadow.str_writes == 2 && std::strcmp(g_shadow.str_key[0], "color_hex") == 0 &&
          std::strcmp(g_shadow.str_val[0], "#45ff74") == 0 && std::strcmp(g_shadow.str_key[1], "color_mode") == 0 &&
          std::strcmp(g_shadow.str_val[1], "xy") == 0, "colour mirrored as the light will report it, with its mode");
    CHECK(g_shadow.text_writes == 0, "a colour is not offered as text (the picked text is not what the light reports)");
    // a channel suffix carries over to both keys
    arm(); v = device_cmd_str("#00ff00");
    CHECK(device_cmd_set_attr(IEEE, 0, "color_hex_l2", &v) == DEVCMD_OK &&
          std::strcmp(g_shadow.str_key[0], "color_hex_l2") == 0 && std::strcmp(g_shadow.str_key[1], "color_mode_l2") == 0,
          "suffix carried");
    // no mode known: only the colour; no colour known: only the mode; not the
    // shared colour converter: nothing
    arm(); g_state_mode = nullptr; v = device_cmd_str("#00ff00");
    CHECK(device_cmd_set_attr(IEEE, 0, "color_hex", &v) == DEVCMD_OK && g_shadow.str_writes == 1 &&
          std::strcmp(g_shadow.str_key[0], "color_hex") == 0, "mode only when known");
    arm(); g_state_hex = ""; v = device_cmd_str("#00ff00");
    CHECK(device_cmd_set_attr(IEEE, 0, "color_hex", &v) == DEVCMD_OK && g_shadow.str_writes == 1 &&
          std::strcmp(g_shadow.str_key[0], "color_mode") == 0, "colour only when known");
    arm(); g_colour_light = false; v = device_cmd_str("#00ff00");
    CHECK(device_cmd_set_attr(IEEE, 0, "color_hex", &v) == DEVCMD_OK && g_shadow.str_writes == 0,
          "nothing mirrored when the shared colour converter did not take it");
    // a refused send mirrors nothing (and asks nothing)
    arm(); g_send_result = false; v = device_cmd_str("#00ff00");
    CHECK(device_cmd_set_attr(IEEE, 0, "color_hex", &v) == DEVCMD_NO_CONVERTER && g_shadow.str_writes == 0 &&
          g_state_calls == 0, "failed colour mirrors nothing");
    // every other colour key leaves the colour and its mode too (Home Assistant's
    // color_xy / color_hs, Lua and rules' hue / saturation / color_x / color_y)
    {
        struct W { const char* key; DevCmdValue v; const char* hex_key; const char* mode_key; };
        W writes[] = {
            {"color_xy", device_cmd_str("0.15,0.06"), "color_hex", "color_mode"},
            {"color_hs", device_cmd_str("120,100"), "color_hex", "color_mode"},
            {"hue", device_cmd_int(85), "color_hex", "color_mode"},
            {"saturation_l2", device_cmd_int(254), "color_hex_l2", "color_mode_l2"},
            {"color_x", device_cmd_float(0.64), "color_hex", "color_mode"},
            {"color_y_l1", device_cmd_float(0.33), "color_hex_l1", "color_mode_l1"},
        };
        bool all = true;
        for (W& w : writes) {
            arm(); g_state_hex = "#ff0000"; g_state_mode = "hs";
            all = all && device_cmd_set_attr(IEEE, 0, w.key, &w.v) == DEVCMD_OK && g_shadow.str_writes == 2 &&
                  std::strcmp(g_shadow.str_key[0], w.hex_key) == 0 && std::strcmp(g_shadow.str_val[0], "#ff0000") == 0 &&
                  std::strcmp(g_shadow.str_key[1], w.mode_key) == 0 && std::strcmp(g_shadow.str_val[1], "hs") == 0;
        }
        CHECK(all, "every colour key mirrors color_hex and color_mode");
        arm(); v = device_cmd_int(85);
        device_cmd_set_attr(IEEE, 0, "hue", &v);
        CHECK(g_shadow.writes == 1 && std::strcmp(g_shadow.key, "hue") == 0 && g_shadow.val == 85,
              "and the key itself as before");
        arm(); v = device_cmd_int(3);
        CHECK(device_cmd_set_attr(IEEE, 0, "hue_move", &v) == DEVCMD_OK && g_shadow.str_writes == 0,
              "a key that only starts like a colour key is no colour");
    }
    // color_temp: the mireds the light was sent (the adapter's answer: rounded,
    // clamped to its range) as an integer, and color_mode = color_temp
    arm(); g_ct_sent = 370; v = device_cmd_int(500);
    CHECK(device_cmd_set_attr(IEEE, 0, "color_temp", &v) == DEVCMD_OK && g_ct_asked == 500.0 &&
          g_shadow.writes == 1 && g_shadow.vt == VAL_INT && g_shadow.val == 370 &&
          g_shadow.str_writes == 1 && std::strcmp(g_shadow.str_key[0], "color_mode") == 0 &&
          std::strcmp(g_shadow.str_val[0], "color_temp") == 0, "white mirrored as sent (clamped), with its mode");
    arm(); g_ct_sent = 301; v = device_cmd_float(300.5);
    CHECK(device_cmd_set_attr(IEEE, 0, "color_temp", &v) == DEVCMD_OK && g_ct_asked == 300.5 &&
          g_shadow.vt == VAL_INT && g_shadow.val == 301 && g_shadow.str_writes == 1 &&
          std::strcmp(g_shadow.str_key[0], "color_mode") == 0, "decimal white pick mirrored as the integer sent");
    // not the shared converter (a Tuya datapoint, say): the value as given
    arm(); v = device_cmd_int(300);
    CHECK(device_cmd_set_attr(IEEE, 0, "color_temp", &v) == DEVCMD_OK && g_shadow.vt == VAL_INT && g_shadow.val == 300 &&
          g_shadow.str_writes == 1 && std::strcmp(g_shadow.str_val[0], "color_temp") == 0, "white mode mirrored");
    arm(); v = device_cmd_float(300.5);
    CHECK(device_cmd_set_attr(IEEE, 0, "color_temp", &v) == DEVCMD_OK && g_shadow.vt == VAL_FLOAT &&
          g_shadow.val == 30050, "decimal as given when the adapter cannot say");
    // color_temp_startup is not color_temp
    arm(); g_ct_sent = 370; v = device_cmd_int(300);
    CHECK(device_cmd_set_attr(IEEE, 0, "color_temp_startup", &v) == DEVCMD_OK && g_shadow.str_writes == 0 &&
          g_shadow.val == 300, "startup temperature: as given, mode left alone");
    arm(); v = device_cmd_int(300);
    CHECK(device_cmd_set_attr(IEEE, 0, "color_temp_l2", &v) == DEVCMD_OK &&
          std::strcmp(g_shadow.str_key[0], "color_mode_l2") == 0 && std::strcmp(g_shadow.str_val[0], "color_temp") == 0,
          "white pick on a channel mirrors that channel's mode");
    // a refused white pick mirrors nothing, its mode included
    arm(); g_send_result = false; v = device_cmd_int(300);
    CHECK(device_cmd_set_attr(IEEE, 0, "color_temp", &v) == DEVCMD_NO_CONVERTER && g_shadow.writes == 0 &&
          g_shadow.str_writes == 0, "refused white pick mirrors no mode");
    // L1-T2b: `color` ("rgb(r,g,b)" / "#rrggbb") is a colour key like color_hex: the colour and its
    // mode are mirrored as the light will report them; the picked text is not stored as `color`
    arm(); v = device_cmd_str("rgb(52, 199, 89)");
    CHECK(device_cmd_set_attr(IEEE, 0, "color", &v) == DEVCMD_OK && std::strcmp(g_send.kind, "string") == 0 &&
          std::strcmp(g_send.key, "color") == 0 && std::strcmp(g_send.s, "rgb(52, 199, 89)") == 0,
          "color rgb() goes to the adapter as a string");
    CHECK(g_shadow.str_writes == 2 && std::strcmp(g_shadow.str_key[0], "color_hex") == 0 &&
          std::strcmp(g_shadow.str_val[0], "#45ff74") == 0 && std::strcmp(g_shadow.str_key[1], "color_mode") == 0 &&
          std::strcmp(g_shadow.str_val[1], "xy") == 0 && g_shadow.text_writes == 0 && g_shadow.writes == 0,
          "color rgb(): color_hex and color_mode mirrored, no text under `color`");
    arm(); v = device_cmd_str("#34C759");
    CHECK(device_cmd_set_attr(IEEE, 0, "color_l2", &v) == DEVCMD_OK &&
          std::strcmp(g_shadow.str_key[0], "color_hex_l2") == 0 && std::strcmp(g_shadow.str_key[1], "color_mode_l2") == 0,
          "color on a channel mirrors that channel's colour and mode");
    arm(); g_send_result = false; v = device_cmd_str("rgb(52,199,89)");
    CHECK(device_cmd_set_attr(IEEE, 0, "color", &v) == DEVCMD_NO_CONVERTER && g_shadow.str_writes == 0 &&
          g_state_calls == 0, "a refused color mirrors nothing");
    // a text white pick ("warm", "2700K"): the mireds the light was sent (the adapter's answer: the library's
    // own conversion, clamped to the light's range) as an integer, with color_mode = color_temp
    arm(); g_ct_text_sent = 370; g_state_key = true; v = device_cmd_str("warm");
    CHECK(device_cmd_set_attr(IEEE, 0, "color_temp", &v) == DEVCMD_OK && std::strcmp(g_send.kind, "string") == 0 &&
          std::strcmp(g_ct_text_asked, "warm") == 0, "color_temp warm: the adapter is asked for the mireds it sent");
    CHECK(g_shadow.writes == 1 && std::strcmp(g_shadow.key, "color_temp") == 0 && g_shadow.vt == VAL_INT &&
          g_shadow.val == 370 && g_shadow.text_writes == 0 && g_shadow.str_writes == 1 &&
          std::strcmp(g_shadow.str_key[0], "color_mode") == 0 && std::strcmp(g_shadow.str_val[0], "color_temp") == 0,
          "color_temp warm on a 160-370 light: 370 mireds (an integer, never the text) and color_mode color_temp");
    arm(); g_ct_text_sent = 370; v = device_cmd_str("2700K");
    CHECK(device_cmd_set_attr(IEEE, 0, "color_temp_l2", &v) == DEVCMD_OK && g_shadow.vt == VAL_INT && g_shadow.val == 370 &&
          std::strcmp(g_shadow.key, "color_temp_l2") == 0 && std::strcmp(g_shadow.str_key[0], "color_mode_l2") == 0 &&
          std::strcmp(g_ct_text_asked, "2700K") == 0, "Kelvin text on a channel: its integer mireds and its mode");
    // the adapter cannot say (not the shared converter) or the text is no white: no text under a numeric
    // key, no mode; the light's own report follows
    arm(); g_state_key = true; v = device_cmd_str("warm");
    CHECK(device_cmd_set_attr(IEEE, 0, "color_temp", &v) == DEVCMD_OK && g_shadow.writes == 0 &&
          g_shadow.text_writes == 0 && g_shadow.str_writes == 0, "no mireds known: nothing stored, no text");
    arm(); g_send_result = false; g_ct_text_sent = 370; v = device_cmd_str("warm");
    CHECK(device_cmd_set_attr(IEEE, 0, "color_temp", &v) == DEVCMD_NO_CONVERTER && g_shadow.writes == 0 &&
          g_shadow.str_writes == 0, "a refused text white pick mirrors nothing");
    // color_temp_startup text is a setting, not the light's white: left to the text path as before
    arm(); g_ct_text_sent = 370; g_state_key = true; v = device_cmd_str("previous");
    CHECK(device_cmd_set_attr(IEEE, 0, "color_temp_startup", &v) == DEVCMD_OK && g_shadow.writes == 0 &&
          g_shadow.str_writes == 0 && g_ct_text_asked[0] == '\0', "color_temp_startup text is no white pick");
    // every other way a colour can be malformed: short, long, non-hex digit, no '#', bare '#', not text, suffixed key
    arm();
    {
        const char* bad[] = { "#ff8a3", "#ff8a3d0", "#gg8a3d", "ff8a3dx", "#", "" };
        bool all = true;
        for (const char* s : bad) { v = device_cmd_str(s); all = all && device_cmd_set_attr(IEEE, 0, "color_hex", &v) == DEVCMD_BAD_COLOUR; }
        v = device_cmd_int(255);
        all = all && device_cmd_set_attr(IEEE, 0, "color_hex", &v) == DEVCMD_BAD_COLOUR;
        v = device_cmd_str("orange");
        all = all && device_cmd_set_attr(IEEE, 0, "color_hex_l2", &v) == DEVCMD_BAD_COLOUR;
        CHECK(all && g_send.calls == 0 && g_shadow.str_writes == 0, "malformed colours refused, nothing sent or stored");
    }

    // ── transition (R-9a..c): explicit value > the device option > unset ──
    // explicit_transition_wins: the per-command value travels, over the option, for every value kind
    arm(); g_option_ds = 20; v = device_cmd_int(128);
    CHECK(device_cmd_set_attr_ex(IEEE, 0, "brightness", &v, 5) == DEVCMD_OK && g_send.transition_ds == 5,
          "explicit_transition_wins: an explicit 5 beats the option 20");
    arm(); g_option_ds = 20; v = device_cmd_int(128);
    CHECK(device_cmd_set_attr_ex(IEEE, 0, "brightness", &v, 0) == DEVCMD_OK && g_send.transition_ds == 0,
          "explicit_transition_wins: an explicit 0 (instant) beats the option too");
    arm(); g_option_ds = 20; v = device_cmd_int(128);
    CHECK(device_cmd_set_attr_ex(IEEE, 0, "brightness", &v, 65534) == DEVCMD_OK && g_send.transition_ds == 65534,
          "explicit_transition_wins: 65534 is the largest value");
    {
        bool all = true;
        for (int kind = 0; kind < 5; kind++) {
            arm(); g_option_ds = 20;
            DevCmdValue k = kind == 0 ? device_cmd_bool(true) : kind == 1 ? device_cmd_int(7) : kind == 2 ? device_cmd_int(-7)
                          : kind == 3 ? device_cmd_float(1.5) : device_cmd_str("on");
            all = all && device_cmd_set_attr_ex(IEEE, 0, "x", &k, 9) == DEVCMD_OK && g_send.transition_ds == 9;
        }
        CHECK(all, "explicit_transition_wins: bool, uint, number, float and string all carry it");
    }
    // option_used_when_absent: -1, and the old entry point, take the device option
    arm(); g_option_ds = 20; v = device_cmd_bool(true);
    CHECK(device_cmd_set_attr_ex(IEEE, 0, "state", &v, -1) == DEVCMD_OK && g_send.transition_ds == 20,
          "option_used_when_absent: -1 takes the device option");
    arm(); g_option_ds = 20; v = device_cmd_bool(true);
    CHECK(device_cmd_set_attr(IEEE, 0, "state", &v) == DEVCMD_OK && g_send.transition_ds == 20,
          "option_used_when_absent: device_cmd_set_attr (rules, Lua, HA, MQTT) takes it too");
    arm(); g_option_ds = 0; v = device_cmd_bool(true);
    CHECK(device_cmd_set_attr(IEEE, 0, "state", &v) == DEVCMD_OK && g_send.transition_ds == 0,
          "option_used_when_absent: an option of 0 is a value, not 'none'");
    // unset_passes_sentinel: no explicit value and no option
    arm(); v = device_cmd_bool(true);
    CHECK(device_cmd_set_attr_ex(IEEE, 0, "state", &v, -1) == DEVCMD_OK && g_send.transition_ds == ZHAC_TRANSITION_UNSET,
          "unset_passes_sentinel: nothing given, nothing set: ZHAC_TRANSITION_UNSET");
    // bad_transition_refused: outside 0..65534 (other than -1): nothing sent, nothing stored
    {
        const int32_t bad[] = { -2, -100, 65535, 65536, 100000, INT32_MIN, INT32_MAX };
        bool all = true;
        for (int32_t t : bad) {
            arm(); g_option_ds = 20; v = device_cmd_int(128);
            all = all && device_cmd_set_attr_ex(IEEE, 0, "brightness", &v, t) == DEVCMD_BAD_VALUE &&
                  g_send.calls == 0 && g_shadow.writes == 0;
        }
        CHECK(all, "bad_transition_refused: -2, 65535, 65536 ... answer BAD_VALUE, nothing sent or stored");
    }

    // move_step_keys_not_mirrored: a command is not a state; the shadow must not grow an attribute for it
    arm(); v = device_cmd_int(50);
    CHECK(device_cmd_set_attr(IEEE, 0, "brightness_move", &v) == DEVCMD_OK && g_send.calls == 1 &&
          std::strcmp(g_send.key, "brightness_move") == 0 && g_shadow.writes == 0 && g_shadow.str_writes == 0 &&
          g_shadow.text_writes == 0, "move_step_keys_not_mirrored: brightness_move 50 is sent and creates no shadow attr");
    {
        const char* keys[] = { "brightness_move", "brightness_move_onoff", "color_temp_move", "colortemp_move",
                               "color_temp_step", "hue_move", "saturation_move", "hue_step", "saturation_step" };
        bool all = true;
        for (const char* k : keys) {
            arm(); g_ct_sent = 370; v = device_cmd_int(-3);
            all = all && device_cmd_set_attr(IEEE, 0, k, &v) == DEVCMD_OK && g_send.calls == 1 &&
                  g_shadow.writes == 0 && g_shadow.str_writes == 0 && g_shadow.text_writes == 0;
            arm(); g_state_key = true; v = device_cmd_str("stop");
            all = all && device_cmd_set_attr(IEEE, 0, k, &v) == DEVCMD_OK && g_send.calls == 1 &&
                  g_shadow.writes == 0 && g_shadow.str_writes == 0 && g_shadow.text_writes == 0;
        }
        CHECK(all, "move_step_keys_not_mirrored: the whole move / step family, numbers and \"stop\"");
    }

    // brightness_step_mirrors_brightness: z2m's formula, from the shadow's brightness and state
    arm(); g_shadow_brightness = 100; g_shadow_state = 1; v = device_cmd_int(30);
    CHECK(device_cmd_set_attr(IEEE, 0, "brightness_step", &v) == DEVCMD_OK && g_shadow.writes == 1 &&
          std::strcmp(g_shadow.log_key[0], "brightness") == 0 && g_shadow.log_vt[0] == VAL_INT && g_shadow.log_val[0] == 130,
          "brightness_step_mirrors_brightness: 100 + 30 = 130, brightness only");
    arm(); g_shadow_brightness = 100; g_shadow_state = 1; v = device_cmd_int(-200);
    CHECK(device_cmd_set_attr(IEEE, 0, "brightness_step", &v) == DEVCMD_OK && g_shadow.writes == 1 &&
          g_shadow.log_val[0] == 1, "brightness_step_mirrors_brightness: -200 with the light ON stops at 1");
    arm(); g_shadow_brightness = 250; g_shadow_state = 1; v = device_cmd_int(30);
    device_cmd_set_attr(IEEE, 0, "brightness_step", &v);
    CHECK(g_shadow.log_val[0] == 254, "brightness_step_mirrors_brightness: the top is 254");
    arm(); g_shadow_brightness = 100; g_shadow_state = 1; v = device_cmd_int(-200);
    CHECK(device_cmd_set_attr(IEEE, 0, "brightness_step_onoff", &v) == DEVCMD_OK && g_shadow.writes == 2 &&
          std::strcmp(g_shadow.log_key[0], "brightness") == 0 && g_shadow.log_vt[0] == VAL_INT && g_shadow.log_val[0] == 0 &&
          std::strcmp(g_shadow.log_key[1], "state") == 0 && g_shadow.log_vt[1] == VAL_BOOL && g_shadow.log_val[1] == 0,
          "brightness_step_mirrors_brightness: _onoff -200 reaches 0 and the state goes OFF");
    arm(); g_shadow_brightness = 0; g_shadow_state = 0; v = device_cmd_int(40);
    CHECK(device_cmd_set_attr(IEEE, 0, "brightness_step_onoff", &v) == DEVCMD_OK && g_shadow.writes == 2 &&
          g_shadow.log_val[0] == 40 && std::strcmp(g_shadow.log_key[1], "state") == 0 && g_shadow.log_val[1] == 1,
          "brightness_step_mirrors_brightness: _onoff +40 on an OFF light turns it ON at 40");
    arm(); g_shadow_brightness = 100; g_shadow_state = 0; v = device_cmd_int(30);
    CHECK(device_cmd_set_attr(IEEE, 0, "brightness_step", &v) == DEVCMD_OK && g_shadow.writes == 1 &&
          g_shadow.log_val[0] == 100, "brightness_step_mirrors_brightness: a plain step on an OFF light moves nothing");
    arm(); g_shadow_brightness = 100; v = device_cmd_int(30);
    CHECK(device_cmd_set_attr(IEEE, 0, "brightness_step", &v) == DEVCMD_OK && g_shadow.log_val[0] == 130,
          "brightness_step_mirrors_brightness: a state the shadow does not hold counts as ON");
    // nothing to build on, or a value the encoder reads back instead: no mirror
    arm(); v = device_cmd_int(30);
    CHECK(device_cmd_set_attr(IEEE, 0, "brightness_step", &v) == DEVCMD_OK && g_shadow.writes == 0,
          "brightness_step_mirrors_brightness: no brightness in the shadow, nothing invented");
    arm(); g_shadow_brightness = 100; g_shadow_state = 1; v = device_cmd_int(0);
    CHECK(device_cmd_set_attr(IEEE, 0, "brightness_step", &v) == DEVCMD_OK && g_shadow.writes == 0,
          "brightness_step_mirrors_brightness: step 0 is a read-back, not a mirror");
    arm(); g_shadow_brightness = 100; g_shadow_state = 1; g_send_result = false; v = device_cmd_int(30);
    CHECK(device_cmd_set_attr(IEEE, 0, "brightness_step", &v) == DEVCMD_NO_CONVERTER && g_shadow.writes == 0,
          "brightness_step_mirrors_brightness: a refused step mirrors nothing");
    arm(); g_shadow_brightness = 100; g_shadow_state = 1; v = device_cmd_int(INT64_MAX);
    CHECK(device_cmd_set_attr(IEEE, 0, "brightness_step", &v) == DEVCMD_OK && g_shadow.log_val[0] == 254,
          "brightness_step_mirrors_brightness: a huge step saturates, no overflow");

    // explicit endpoint wins over the device default
    arm(); v = device_cmd_bool(false);
    device_cmd_set_attr(IEEE, 3, "state", &v);
    CHECK(g_send.ep == 3, "explicit endpoint 3 reaches the adapter");

    // not found: no adapter call, no shadow
    arm(); stub_pool_clear(); v = device_cmd_bool(true);
    CHECK(device_cmd_set_attr(IEEE, 0, "state", &v) == DEVCMD_NOT_FOUND && g_send.calls == 0 && g_shadow.writes == 0,
          "unknown device -> NOT_FOUND, nothing sent, nothing mirrored");

    // converter refuses: NO_CONVERTER, no shadow (never lie about a command that did not go out)
    arm(); g_send_result = false; v = device_cmd_float(21.5);
    CHECK(device_cmd_set_attr(IEEE, 0, "brightness", &v) == DEVCMD_NO_CONVERTER && g_shadow.writes == 0,
          "refused decimal -> NO_CONVERTER, no shadow write");

    // bad arguments and values
    arm(); v = device_cmd_bool(true);
    CHECK(device_cmd_set_attr(IEEE, 0, nullptr, &v) == DEVCMD_BAD_ARGS && device_cmd_set_attr(IEEE, 0, "", &v) == DEVCMD_BAD_ARGS &&
          device_cmd_set_attr(IEEE, 0, "state", nullptr) == DEVCMD_BAD_ARGS, "missing key or value -> BAD_ARGS");
    v = device_cmd_float(0.0 / 0.0);
    CHECK(device_cmd_set_attr(IEEE, 0, "x", &v) == DEVCMD_BAD_VALUE, "NaN -> BAD_VALUE");
    v = device_cmd_str(nullptr);
    CHECK(device_cmd_set_attr(IEEE, 0, "x", &v) == DEVCMD_BAD_VALUE && g_send.calls == 0, "null string -> BAD_VALUE, nothing sent");

    // C10 fix round 1 (I2): a text of ZHAC_TEXT_MAX bytes or more is refused before anything reaches a converter,
    // whatever the transport; 1023 bytes go through.
    {
        const std::string over(ZHAC_TEXT_MAX, 'x'), max(ZHAC_TEXT_MAX - 1, 'x');
        arm(); v = device_cmd_str(over.c_str());
        CHECK(device_cmd_set_attr(IEEE, 0, "plan", &v) == DEVCMD_TOO_LONG && g_send.calls == 0,
              "a 1024-byte text -> TOO_LONG, nothing sent");
        CHECK(std::strcmp(device_cmd_result_str(DEVCMD_TOO_LONG), "text value too long (max 1023 bytes)") == 0,
              "  in words the transports answer with");
        arm(); v = device_cmd_str(max.c_str());
        CHECK(device_cmd_set_attr(IEEE, 0, "plan", &v) == DEVCMD_OK && g_send.calls == 1, "a 1023-byte text is sent");
    }

    // C10 fix round 1 (M1): a write the adapter kept without a frame (state-only) is a confirmed state change: the
    // shadow takes it the way a device report goes (device_shadow_process_ieee: ZCL_ATTR, rules and Lua see it), not
    // as an optimistic value.
    {
        arm(); g_kept = true; v = device_cmd_int(1);
        CHECK(device_cmd_set_attr(IEEE, 0, "linkage", &v) == DEVCMD_OK && g_shadow.kept == 1 &&
                  std::strcmp(g_shadow.kept_key, "linkage") == 0 && g_shadow.kept_vt == VAL_INT &&
                  g_shadow.kept_val == 1 && g_shadow.writes == 0,
              "kept integer -> a confirmed VAL_INT state change, no optimistic write");
        arm(); g_kept = true; v = device_cmd_str("contact");
        CHECK(device_cmd_set_attr(IEEE, 0, "sensor_mode", &v) == DEVCMD_OK && g_shadow.kept == 1 &&
                  g_shadow.kept_vt == VAL_STR && std::strcmp(g_shadow.kept_str, "contact") == 0 &&
                  g_shadow.text_writes == 0,
              "kept text -> confirmed VAL_STR (also for a key the device never reported)");
        arm(); g_kept = true; v = device_cmd_float(21.5);
        CHECK(device_cmd_set_attr(IEEE, 0, "temporary_temp", &v) == DEVCMD_OK && g_shadow.kept_vt == VAL_FLOAT &&
                  g_shadow.kept_val == 2150,
              "kept decimal -> confirmed VAL_FLOAT x100");
        arm(); g_kept = true; v = device_cmd_bool(true);
        CHECK(device_cmd_set_attr(IEEE, 0, "state", &v) == DEVCMD_OK && g_shadow.kept_vt == VAL_BOOL && g_shadow.kept_val == 1,
              "kept bool -> confirmed VAL_BOOL");
        // C10 phase B fix round 1 (M9): a value the shadow could not keep (its table full) is an error, not OK.
        arm(); g_kept = true; g_keep_result = false; v = device_cmd_str("two");
        CHECK(device_cmd_set_attr(IEEE, 0, "sensor_mode", &v) == DEVCMD_NOT_KEPT &&
                  std::strcmp(device_cmd_result_str(DEVCMD_NOT_KEPT), "failed") != 0,
              "kept value the shadow could not store -> DEVCMD_NOT_KEPT");
        g_keep_result = true;
        // W6-B7 (secret-keys review N1): a secret a converter kept without a frame never reaches the shadow, not even
        // its long-text table (where it would sit in PSRAM and push out another device's long text).
        const std::string pin(200, '7');
        arm(); g_kept = true; v = device_cmd_str(pin.c_str());
        CHECK(device_cmd_set_attr(IEEE, 0, "pin_code", &v) == DEVCMD_OK && g_text_puts == 0 && g_shadow.kept == 0,
              "kept secret text -> OK, nothing in the shadow or its long-text table");
        arm(); g_kept = true; v = device_cmd_str("1234");
        CHECK(device_cmd_set_attr(IEEE, 0, "pin_code_l1", &v) == DEVCMD_OK && g_text_puts == 0 && g_shadow.kept == 0,
              "  an endpoint's secret (pin_code_l1) too");
        arm(); v = device_cmd_int(1);
        CHECK(device_cmd_set_attr(IEEE, 0, "linkage", &v) == DEVCMD_OK && g_shadow.kept == 0 && g_shadow.writes == 1,
              "a write with a frame stays optimistic");
        // Fix round 2 (N2): the rule hop a kept write comes from travels with it (device_cmd_set_hop, set by the rule
        // engine around its actions), so the rule engine can cut a loop of state-only writes.
        arm(); g_kept = true; v = device_cmd_int(2);
        device_cmd_set_hop(3);
        CHECK(device_cmd_set_attr(IEEE, 0, "linkage", &v) == DEVCMD_OK && g_shadow.kept_hop == 3,
              "a kept write carries the hop of the rule that made it");
        device_cmd_set_hop(0);
        arm(); g_kept = true;
        CHECK(device_cmd_set_attr(IEEE, 0, "linkage", &v) == DEVCMD_OK && g_shadow.kept_hop == 0,
              "  0 from any other caller");
    }

    // JSON values, as the transports receive them
    JsonDocument d;
    deserializeJson(d, R"({"b":true,"i":12,"n":-3,"f":21.5,"w":4.0,"s":"12","e":"restore","z":null,"o":{},"a":[]})");
    DevCmdValue o{};
    CHECK(device_cmd_value_from_json(d["b"], &o) && o.kind == DEVCMD_BOOL && o.b, "JSON true -> BOOL");
    CHECK(device_cmd_value_from_json(d["i"], &o) && o.kind == DEVCMD_INT && o.i == 12, "JSON 12 -> INT 12");
    CHECK(device_cmd_value_from_json(d["n"], &o) && o.kind == DEVCMD_INT && o.i == -3, "JSON -3 -> INT -3");
    CHECK(device_cmd_value_from_json(d["f"], &o) && o.kind == DEVCMD_FLOAT && o.f == 21.5, "JSON 21.5 -> FLOAT");
    CHECK(device_cmd_value_from_json(d["w"], &o) && o.kind == DEVCMD_INT && o.i == 4, "JSON 4.0 -> INT 4 (integral)");
    CHECK(device_cmd_value_from_json(d["s"], &o) && o.kind == DEVCMD_STR && std::strcmp(o.s, "12") == 0, "JSON \"12\" stays a string");
    CHECK(device_cmd_value_from_json(d["e"], &o) && o.kind == DEVCMD_STR, "JSON \"restore\" -> STR");
    CHECK(!device_cmd_value_from_json(d["z"], &o) && !device_cmd_value_from_json(d["o"], &o) && !device_cmd_value_from_json(d["a"], &o),
          "JSON null / object / array -> unsupported without a text holder");
    // C10: an object or array is the converter's as its JSON text (z2m composite writes: Ubisys LD6
    // configure_device_setup), up to ZHAC_TEXT_MAX - 1 bytes.
    {
        JsonDocument c;
        deserializeJson(c, R"({"v":{"input_configurations":[0,1,2],"input_actions":[[0,13,1,6,0,2]]},"a":[1,"x"],"z":null})");
        DevCmdText t;
        CHECK(device_cmd_value_from_json(c["v"], &o, &t) && o.kind == DEVCMD_STR &&
                  std::strcmp(o.s, R"({"input_configurations":[0,1,2],"input_actions":[[0,13,1,6,0,2]]})") == 0,
              "JSON object -> STR with its JSON text");
        DevCmdText ta;
        CHECK(device_cmd_value_from_json(c["a"], &o, &ta) && std::strcmp(o.s, R"([1,"x"])") == 0, "JSON array -> its JSON text");
        DevCmdText tz;
        CHECK(!device_cmd_value_from_json(c["z"], &o, &tz), "JSON null stays unsupported");
        JsonDocument big;
        JsonArray arr = big["v"].to<JsonArray>();
        for (int i = 0; i < 300; i++) arr.add(1000);   // 1501 bytes of JSON
        DevCmdText tb;
        CHECK(!device_cmd_value_from_json(big["v"], &o, &tb) && !tb.s, "an object of ZHAC_TEXT_MAX bytes or more is refused");
        JsonDocument edge;
        JsonArray e = edge["v"].to<JsonArray>();
        e.add(std::string(ZHAC_TEXT_MAX - 5, 'q'));   // ["qqq..."] = ZHAC_TEXT_MAX - 1 bytes
        DevCmdText te;
        CHECK(device_cmd_value_from_json(edge["v"], &o, &te) && std::strlen(o.s) == ZHAC_TEXT_MAX - 1,
              "  1023 bytes are taken");
    }

    // the words every transport answers with
    CHECK(std::strcmp(device_cmd_result_str(DEVCMD_NOT_FOUND), "device not found") == 0 &&
          std::strcmp(device_cmd_result_str(DEVCMD_NO_CONVERTER), "no zhc converter") == 0 &&
          std::strcmp(device_cmd_result_str(DEVCMD_BAD_VALUE), "value must be bool / number / string") == 0,
          "result words are the ones the UI and docs know");

    // ── rename ──
    device_cmd_set_changed_hook([](uint64_t ieee) { g_store.changed_calls++; g_store.changed_ieee = ieee; });
    arm();
    CHECK(device_cmd_rename(IEEE, "Kitchen light") == DEVCMD_OK, "rename -> OK");
    CHECK(g_store.dirty_marks == 1 && g_store.dirty_pri == ZAP_PERSIST_HIGH && std::strcmp(g_store.dirty_name, "Kitchen light") == 0,
          "rename persists the new name at HIGH priority");
    CHECK(g_store.changed_calls == 1 && g_store.changed_ieee == IEEE, "rename calls the changed hook once with the ieee");
    CHECK(g_send.lock_depth == 0, "rename leaves the pool lock balanced");
    arm();
    CHECK(device_cmd_rename(IEEE, "") == DEVCMD_BAD_NAME && device_cmd_rename(IEEE, "a\"b") == DEVCMD_BAD_NAME &&
          device_cmd_rename(IEEE, "a\\b") == DEVCMD_BAD_NAME && device_cmd_rename(IEEE, "a\tb") == DEVCMD_BAD_NAME,
          "rename refuses empty, quote, backslash, control character");
    CHECK(device_cmd_rename(IEEE, "123456789012345678901234567890") == DEVCMD_BAD_NAME &&
          device_cmd_rename(IEEE, "12345678901234567890123456789") == DEVCMD_OK,
          "rename refuses 30 bytes, accepts 29 (friendly_name is 30 with the terminator)");
    CHECK(g_store.dirty_marks == 1 && g_store.changed_calls == 1, "refused names touch neither store nor hook");
    stub_reset(); stub_pool_clear();
    CHECK(device_cmd_rename(IEEE, "x") == DEVCMD_NOT_FOUND && g_store.dirty_marks == 0, "rename of an unknown device -> not found, nothing persisted");
    CHECK(device_cmd_rename(0, "x") == DEVCMD_BAD_ARGS && device_cmd_rename(IEEE, nullptr) == DEVCMD_BAD_ARGS, "rename with no ieee / no name -> bad args");
    device_cmd_set_changed_hook(nullptr);
    arm();
    CHECK(device_cmd_rename(IEEE, "y") == DEVCMD_OK, "rename works with no hook registered");

    // ── permit join ──
    stub_reset(); g_fake_time_us = 1000000;
    CHECK(device_cmd_permit_join(255) == DEVCMD_OK && g_store.permit_secs == 254, "255 (permanent) is clamped to 254");
    bool open = false; int rem = 0;
    device_cmd_permit_join_status(&open, &rem);
    CHECK(open && rem == 254, "window open for 254 s right after the call");
    g_fake_time_us += 253500000;
    device_cmd_permit_join_status(&open, &rem);
    CHECK(open && rem == 1, "remaining rounds up (0.5 s left -> 1)");
    g_fake_time_us += 1000000;
    device_cmd_permit_join_status(&open, &rem);
    CHECK(!open && rem == 0, "window closed once the deadline passes");
    CHECK(device_cmd_permit_join(60) == DEVCMD_OK && g_store.permit_secs == 60, "60 s passes through");
    g_radio_result = false;
    CHECK(device_cmd_permit_join(30) == DEVCMD_RADIO, "radio refusal -> DEVCMD_RADIO");
    device_cmd_permit_join_status(&open, &rem);
    CHECK(open && rem == 60, "a failed open leaves the earlier window's deadline alone");
    g_radio_result = true;
    CHECK(device_cmd_permit_join(0) == DEVCMD_OK && g_store.permit_secs == 0, "0 closes");
    device_cmd_permit_join_status(&open, &rem);
    CHECK(!open && rem == 0, "closed after 0");

    // ── remove, soft ──
    arm();
    CHECK(device_cmd_remove(IEEE, false) == DEVCMD_OK, "soft remove -> OK");
    CHECK(stub_pool_has_device() && stub_pool_removed_flag(), "soft remove tombstones the pool entry, keeps the slot");
    CHECK(g_store.leave_reqs == 1 && g_store.leave_nwk == 0x3F1A && g_store.leave_ieee == IEEE, "soft remove asks the device to leave");
    CHECK(g_store.dirty_marks == 1 && g_store.dirty_pri == ZAP_PERSIST_LOW && (g_store.dirty_flags & ZAP_DEV_REMOVED),
          "soft remove persists the tombstone at LOW priority");
    CHECK(g_store.deletes == 0 && g_store.shadow_removes == 0 && g_store.pool_removes == 0, "soft remove wipes nothing");
    CHECK(g_store.held_drops == 1 && g_store.fallback_clears == 0,
          "soft remove drops the settings that wait for the device's next wake-up, and keeps its clusters");
    CHECK(g_store.leave_events == 1 && g_store.leave_event_ieee == IEEE, "soft remove publishes DEVICE_LEAVE (UI row, HA entities, rules)");
    CHECK(g_send.lock_depth == 0, "soft remove leaves the pool lock balanced");
    stub_reset(); stub_pool_clear();
    CHECK(device_cmd_remove(IEEE, false) == DEVCMD_NOT_FOUND && g_store.leave_reqs == 0 && g_store.leave_events == 0, "soft remove of an unknown device -> not found, no event");

    // ── remove, hard: no backend ──
    arm();
    CHECK(device_cmd_remove(IEEE, true) == DEVCMD_OK, "hard remove -> OK");
    CHECK(g_store.leave_reqs == 1, "hard remove asks the device to leave");
    CHECK(!stub_pool_has_device() && g_store.pool_removes == 1, "hard remove frees the pool slot");
    CHECK(g_store.deletes == 1 && g_store.shadow_removes == 1 && g_store.def_cache_invalidates == 1 && g_store.fallback_clears == 1,
          "hard remove wipes stored row, shadow, def cache and fallback data");
    CHECK(g_store.dirty_marks == 0, "hard remove does not re-persist the row it deletes");
    CHECK(g_store.leave_events == 1, "hard remove publishes DEVICE_LEAVE");
    CHECK(!g_store.pool_had_device_at_delete,
          "hard remove takes the device out of the pool before its record (a flush then cannot write it back, R-11)");
    // ── remove, hard: backend owns the leave ──
    arm(); g_have_backend = true;
    CHECK(device_cmd_remove(IEEE, true) == DEVCMD_OK && g_store.backend_removes == 1 && g_store.leave_reqs == 0,
          "with a backend, hard remove goes through backend->remove_device (no direct leave)");
    CHECK(!stub_pool_has_device() && g_store.deletes == 1 && g_store.shadow_removes == 1, "sweep still runs after the backend (idempotent)");
    // ── remove, hard: unknown ieee still cleans leftovers ──
    stub_reset(); stub_pool_clear();
    CHECK(device_cmd_remove(IEEE, true) == DEVCMD_OK && g_store.leave_reqs == 0 && g_store.deletes == 1 && g_store.shadow_removes == 1,
          "hard remove of an unknown device -> OK, leftovers wiped, no leave sent");
    CHECK(device_cmd_remove(0, true) == DEVCMD_BAD_ARGS, "remove with ieee 0 -> bad args");
    // soft remove of a device whose nwk is unknown (0) sends no leave to the coordinator
    arm(); stub_pool_set(IEEE, 0, 1, "m", "n");
    CHECK(device_cmd_remove(IEEE, false) == DEVCMD_OK && g_store.leave_reqs == 0, "no leave request to nwk 0 (that is the coordinator)");

    // ── remove_forgets_the_device_log: every path that returns OK drops the device's unhandled-frame log (R4 D5) ──
    arm();
    CHECK(device_cmd_remove(IEEE, false) == DEVCMD_OK && g_store.diag_forgets == 1 && g_store.diag_forget_ieee == IEEE,
          "remove_forgets_the_device_log: soft remove forgets the log, with the IEEE");
    arm();
    CHECK(device_cmd_remove(IEEE, true) == DEVCMD_OK && g_store.diag_forgets == 1 && g_store.diag_forget_ieee == IEEE,
          "remove_forgets_the_device_log: hard remove forgets the log");
    arm(); g_have_backend = true;
    CHECK(device_cmd_remove(IEEE, true) == DEVCMD_OK && g_store.diag_forgets == 1,
          "remove_forgets_the_device_log: hard remove through a backend forgets the log once");
    stub_reset(); stub_pool_clear();
    CHECK(device_cmd_remove(IEEE, true) == DEVCMD_OK && g_store.diag_forgets == 1 && g_store.diag_forget_ieee == IEEE,
          "remove_forgets_the_device_log: hard remove of an unknown device forgets the log");
    stub_reset(); stub_pool_clear();
    CHECK(device_cmd_remove(IEEE, false) == DEVCMD_NOT_FOUND && g_store.diag_forgets == 0,
          "remove_forgets_the_device_log: soft remove of an unknown device (not found) forgets nothing");
    CHECK(device_cmd_remove(0, true) == DEVCMD_BAD_ARGS && g_store.diag_forgets == 0,
          "remove_forgets_the_device_log: ieee 0 (bad args) forgets nothing");

    // ── remove: the core's own per-device records (options, group mirror) go with a hard remove only (PB-08) ──
    device_cmd_set_removed_hook([](uint64_t ieee) { g_removed_calls++; g_removed_ieee = ieee; });
    arm(); g_removed_calls = 0;
    CHECK(device_cmd_remove(IEEE, false) == DEVCMD_OK && g_removed_calls == 0, "soft remove keeps the core's records (a rejoin keeps them)");
    arm(); g_removed_calls = 0;
    CHECK(device_cmd_remove(IEEE, true) == DEVCMD_OK && g_removed_calls == 1 && g_removed_ieee == IEEE,
          "hard remove calls the removed hook once, with the IEEE");
    stub_reset(); stub_pool_clear(); g_removed_calls = 0;
    CHECK(device_cmd_remove(IEEE, true) == DEVCMD_OK && g_removed_calls == 1, "hard remove of an unknown device still clears the core's leftovers");
    device_cmd_set_removed_hook(nullptr);

    // ── local device (Hub I/O, PROTO_LOCAL): the local handler, never the adapter ──
    device_cmd_set_local_handler([](uint64_t ieee, const char* key, const DevCmdValue* lv) {
        g_local_ieee = ieee; std::snprintf(g_local_key, sizeof g_local_key, "%s", key); g_local_v = *lv; return DEVCMD_OK; });
    arm(); stub_pool_set_protocol(PROTO_LOCAL); g_local_ieee = 0; v = device_cmd_bool(true);
    CHECK(device_cmd_set_attr(IEEE, 0, "relay", &v) == DEVCMD_OK && g_local_ieee == IEEE &&
          std::strcmp(g_local_key, "relay") == 0 && g_local_v.kind == DEVCMD_BOOL && g_local_v.b,
          "local device: set_attr reaches the local handler with key and value");
    CHECK(g_send.calls == 0 && g_shadow.writes == 0, "local device: nothing sent, no optimistic mirror (the handler publishes)");
    device_cmd_set_local_handler(nullptr);
    arm(); stub_pool_set_protocol(PROTO_LOCAL);
    CHECK(device_cmd_set_attr(IEEE, 0, "relay", &v) == DEVCMD_NO_CONVERTER && g_send.calls == 0,
          "local device without a handler: no converter, nothing sent");
    arm(); stub_pool_set_protocol(PROTO_LOCAL);
    CHECK(device_cmd_remove(IEEE, false) == DEVCMD_LOCAL && device_cmd_remove(IEEE, true) == DEVCMD_LOCAL &&
          stub_pool_has_device() && !stub_pool_removed_flag() && g_store.deletes == 0 && g_store.leave_reqs == 0,
          "local device: soft and hard remove refused, nothing touched");
    CHECK(g_store.diag_forgets == 0, "local device: a refused remove forgets no log");

    // ── pre-hook: the hub consumes its own keys (timers) before the pool lookup and the radio ──
    CHECK(std::strcmp(device_cmd_result_str(DEVCMD_TIMER_ORDER), "Turn-off time is before turn-on time") == 0 &&
          std::strcmp(device_cmd_result_str(DEVCMD_TIMER_FULL), "Too many timers") == 0,
          "result_str_timer: the two timer results have their words");
    {
        static int g_pre_calls; static uint64_t g_pre_ieee; static uint8_t g_pre_ep; static char g_pre_key[32];
        static DevCmdValue g_pre_v; static bool g_pre_take; static DevCmdResult g_pre_out;
        static int g_pre_lock_depth;
        g_pre_calls = 0; g_pre_take = true; g_pre_out = DEVCMD_TIMER_FULL;
        device_cmd_set_pre_hook([](uint64_t ieee, uint8_t ep, const char* key, const DevCmdValue* hv, DevCmdResult* out) {
            g_pre_calls++; g_pre_ieee = ieee; g_pre_ep = ep; std::snprintf(g_pre_key, sizeof g_pre_key, "%s", key);
            g_pre_v = *hv; g_pre_lock_depth = g_send.lock_depth; *out = g_pre_out; return g_pre_take; });

        arm(); v = device_cmd_int(5);
        CHECK(device_cmd_set_attr(IEEE, 0, "on_for", &v) == DEVCMD_TIMER_FULL && g_pre_calls == 1 && g_send.calls == 0 &&
              g_shadow.writes == 0 && g_shadow.text_writes == 0 && g_shadow.str_writes == 0,
              "pre_hook_consumes: true returns *out; nothing is sent or mirrored");
        CHECK(g_pre_ieee == IEEE && std::strcmp(g_pre_key, "on_for") == 0 && g_pre_v.kind == DEVCMD_INT && g_pre_v.i == 5,
              "pre_hook_consumes: the hook gets the ieee, key and value");
        CHECK(g_pre_lock_depth == 0, "pre_hook_consumes: no pool lock is held while the hook runs (it may re-enter set_attr)");
        g_pre_out = DEVCMD_OK;
        arm(); v = device_cmd_int(5);
        CHECK(device_cmd_set_attr(IEEE, 0, "on_for", &v) == DEVCMD_OK && g_send.calls == 0, "pre_hook_consumes: a consumed write can answer OK");

        // consumed before the pool lookup: an unknown device is the hook's business
        stub_reset(); stub_pool_clear(); g_pre_calls = 0; g_pre_out = DEVCMD_TIMER_ORDER;
        CHECK(device_cmd_set_attr(IEEE, 0, "off_in", &v) == DEVCMD_TIMER_ORDER && g_pre_calls == 1,
              "pre_hook_consumes: runs before the pool lookup");

        // false: the hook only observes, the write goes on as before
        g_pre_take = false; g_pre_calls = 0;
        arm(); v = device_cmd_bool(true);
        CHECK(device_cmd_set_attr(IEEE, 0, "state", &v) == DEVCMD_OK && g_pre_calls == 1 && g_send.calls == 1 &&
              std::strcmp(g_send.kind, "bool") == 0 && g_shadow.writes == 1,
              "pre_hook_passes_through: false continues to the radio and the shadow");

        // the endpoint is forwarded as the caller gave it (0 stays 0, it is not the device's default)
        g_pre_calls = 0; arm();
        device_cmd_set_attr(IEEE, 3, "state", &v);
        CHECK(g_pre_ep == 3 && g_send.ep == 3, "pre_hook_sees_ep: ep 3 is forwarded unchanged");
        arm();
        device_cmd_set_attr(IEEE, 0, "state", &v);
        CHECK(g_pre_ep == 0 && g_send.ep == 2, "pre_hook_sees_ep: ep 0 is forwarded as 0, not resolved");

        // refused arguments never reach the hook
        g_pre_calls = 0; g_pre_take = true; arm(); v = device_cmd_str("orange");
        CHECK(device_cmd_set_attr(IEEE, 0, "color_hex", &v) == DEVCMD_BAD_COLOUR &&
              device_cmd_set_attr(IEEE, 0, "", &v) == DEVCMD_BAD_ARGS && g_pre_calls == 0,
              "pre_hook: the argument checks run first");

        // nullptr clears it
        device_cmd_set_pre_hook(nullptr);
        arm(); v = device_cmd_bool(true); g_pre_calls = 0;
        CHECK(device_cmd_set_attr(IEEE, 0, "state", &v) == DEVCMD_OK && g_pre_calls == 0 && g_send.calls == 1,
              "pre_hook: nullptr clears it");
    }

    // ── W6-T2: one message, several keys ──
    {
        // gradient + gradient_style: one adapter message, both keys; the style carried by gradient's frame is
        // mirrored as sent.
        arm();
        g_status[0] = ZHAC_SET_SENT; g_status[1] = ZHAC_SET_CARRIED;
        const DevCmdKeyValue m[] = {{"gradient", device_cmd_str("[\"#ff0000\",\"#00ff00\"]")},
                                    {"gradient_style", device_cmd_str("mirrored")}};
        DevCmdResult r[2] = {DEVCMD_BAD_ARGS, DEVCMD_BAD_ARGS};
        CHECK(device_cmd_set_many(IEEE, 0, m, 2, -1, r) == DEVCMD_OK && r[0] == DEVCMD_OK && r[1] == DEVCMD_OK,
              "set_many: two keys, both OK");
        CHECK(g_send.messages == 1 && g_send.msg_n == 2 && std::strcmp(g_send.keys[0], "gradient") == 0 &&
                  std::strcmp(g_send.keys[1], "gradient_style") == 0 && g_send.ep == 2 && !g_send.locked_during_send,
              "set_many: ONE adapter message with both keys, default endpoint, pool lock released");
        CHECK(g_shadow.text_writes == 2 && std::strcmp(g_shadow.text_key, "gradient_style") == 0,
              "set_many: the carried key is mirrored as sent");

        // A key refused before the send stays out of the message; the others go.
        arm();
        const DevCmdKeyValue bad[] = {{"color_hex", device_cmd_str("#000000")}, {"state", device_cmd_bool(true)}};
        CHECK(device_cmd_set_many(IEEE, 0, bad, 2, -1, r) == DEVCMD_BAD_COLOUR && r[0] == DEVCMD_BAD_COLOUR &&
                  r[1] == DEVCMD_OK && g_send.msg_n == 1 && std::strcmp(g_send.keys[0], "state") == 0,
              "set_many: a refused key is left out, the first failure is the answer");

        // A key the adapter could not send: its result, nothing mirrored for it.
        arm();
        g_status[0] = ZHAC_SET_SENT; g_status[1] = ZHAC_SET_FAILED;
        const DevCmdKeyValue two[] = {{"state", device_cmd_bool(true)}, {"nonsense", device_cmd_int(3)}};
        CHECK(device_cmd_set_many(IEEE, 0, two, 2, -1, r) == DEVCMD_NO_CONVERTER && r[0] == DEVCMD_OK &&
                  r[1] == DEVCMD_NO_CONVERTER && g_shadow.writes == 1 && std::strcmp(g_shadow.key, "state") == 0,
              "set_many: a failed key answers no converter, only the sent one is mirrored");

        // A kept key inside a message is kept as a confirmed state change.
        arm();
        g_status[0] = ZHAC_SET_KEPT; g_status[1] = ZHAC_SET_SENT;
        const DevCmdKeyValue kept[] = {{"sensor_mode", device_cmd_str("auto")}, {"state", device_cmd_bool(true)}};
        CHECK(device_cmd_set_many(IEEE, 0, kept, 2, -1, r) == DEVCMD_OK && g_shadow.kept == 1 &&
                  std::strcmp(g_shadow.kept_key, "sensor_mode") == 0 && g_shadow.writes == 1,
              "set_many: kept key kept, sent key mirrored");

        // led_control: brightness carries color_temp; the outcome's mireds and the colour mode are mirrored, so a
        // light that keeps no colour memory reads white after a hub restart.
        arm();
        g_status[0] = ZHAC_SET_SENT; g_status[1] = ZHAC_SET_CARRIED; g_ct_sent = 370;
        const DevCmdKeyValue ct[] = {{"brightness", device_cmd_int(200)}, {"color_temp", device_cmd_int(400)}};
        CHECK(device_cmd_set_many(IEEE, 0, ct, 2, -1, r) == DEVCMD_OK && g_shadow.writes == 2 &&
                  std::strcmp(g_shadow.log_key[1], "color_temp") == 0 && g_shadow.log_val[1] == 370 &&
                  g_shadow.str_writes == 1 && std::strcmp(g_shadow.str_key[0], "color_mode") == 0 &&
                  std::strcmp(g_shadow.str_val[0], "color_temp") == 0,
              "set_many: a carried color_temp mirrors the mireds sent and color_mode");

        // Fix round 1: a brightness an OFF voided is done and not mirrored; an adapter without memory says so.
        arm();
        g_status[0] = ZHAC_SET_SENT; g_status[1] = ZHAC_SET_IGNORED;
        const DevCmdKeyValue off[] = {{"state", device_cmd_str("OFF")}, {"brightness", device_cmd_int(128)}};
        CHECK(device_cmd_set_many(IEEE, 0, off, 2, -1, r) == DEVCMD_OK && r[1] == DEVCMD_OK &&
                  g_shadow.writes == 0 && g_shadow.text_writes == 1 && std::strcmp(g_shadow.text_key, "state") == 0,
              "set_many: an ignored brightness is OK and mirrors nothing");
        // Phase C (library review I1/I2): a level sent with state ON in one frame mirrors the level z2m publishes
        // (0 -> 1, 255 -> 254, brightness_percent mapped to 0-254), under `brightness`.
        arm();
        g_status[0] = ZHAC_SET_SENT; g_status[1] = ZHAC_SET_CARRIED; g_level[1] = 254;
        const DevCmdKeyValue on255[] = {{"state", device_cmd_str("ON")}, {"brightness", device_cmd_int(255)}};
        CHECK(device_cmd_set_many(IEEE, 0, on255, 2, -1, r) == DEVCMD_OK && g_shadow.writes == 1 &&
                  std::strcmp(g_shadow.log_key[0], "brightness") == 0 && g_shadow.log_val[0] == 254,
              "set_many: ON + brightness 255 mirrors 254, the level sent");
        arm();
        g_status[0] = ZHAC_SET_SENT; g_status[1] = ZHAC_SET_CARRIED; g_level[1] = 128;
        const DevCmdKeyValue pct[] = {{"state_l2", device_cmd_str("ON")}, {"brightness_percent_l2", device_cmd_int(50)}};
        CHECK(device_cmd_set_many(IEEE, 0, pct, 2, -1, r) == DEVCMD_OK && g_shadow.writes == 1 &&
                  std::strcmp(g_shadow.log_key[0], "brightness_l2") == 0 && g_shadow.log_val[0] == 128,
              "set_many: ON + brightness_percent 50 mirrors brightness 128 (not brightness_percent 50)");
        arm();
        g_status[0] = ZHAC_SET_SENT; g_status[1] = ZHAC_SET_CARRIED;
        const DevCmdKeyValue plain[] = {{"state", device_cmd_str("ON")}, {"brightness", device_cmd_int(90)}};
        CHECK(device_cmd_set_many(IEEE, 0, plain, 2, -1, r) == DEVCMD_OK && g_shadow.writes == 1 &&
                  std::strcmp(g_shadow.log_key[0], "brightness") == 0 && g_shadow.log_val[0] == 90,
              "set_many: no level from the adapter -> the value as given");
        arm();
        g_status[0] = ZHAC_SET_NO_MEMORY;
        CHECK(device_cmd_set_many(IEEE, 0, off, 1, -1, r) == DEVCMD_NO_MEMORY && g_shadow.text_writes == 0 &&
                  std::strcmp(device_cmd_result_str(DEVCMD_NO_MEMORY), "failed") != 0,
              "set_many: no memory in the adapter answers DEVCMD_NO_MEMORY, not no converter");

        // W6-B fix round 3: a Shelly RPC key is queued on the adapter's RPC task: accepted at once, nothing mirrored;
        // the task's done hook mirrors it after the device took every frame, never after a refusal or silence. A full
        // queue is its own answer.
        arm();
        g_status[0] = ZHAC_SET_QUEUED;
        const DevCmdKeyValue sw[] = {{"switch_type", device_cmd_str("momentary")}};
        CHECK(device_cmd_set_many(IEEE, 0, sw, 1, -1, r) == DEVCMD_QUEUED && r[0] == DEVCMD_QUEUED &&
                  g_shadow.text_writes == 0 && g_shadow.writes == 0,
              "set_many: an RPC key queued -> DEVCMD_QUEUED at once (not OK: not done), nothing mirrored yet");
        CHECK(device_cmd_accepted(DEVCMD_QUEUED) && device_cmd_accepted(DEVCMD_OK) && !device_cmd_accepted(DEVCMD_BUSY) &&
                  std::strcmp(device_cmd_result_str(DEVCMD_QUEUED), "sent; shown once the device confirms") == 0,
              "  accepted, in its own words (W6-B fix round 4)");
        arm();
        g_status[0] = ZHAC_SET_SENT; g_status[1] = ZHAC_SET_QUEUED;
        const DevCmdKeyValue mixed[] = {{"state", device_cmd_str("ON")}, {"power_on_behavior", device_cmd_str("on")}};
        CHECK(device_cmd_set_many(IEEE, 0, mixed, 2, -1, r) == DEVCMD_QUEUED && r[0] == DEVCMD_OK && r[1] == DEVCMD_QUEUED,
              "  a message of a done key and a queued one: queued");
        arm();
        g_status[0] = ZHAC_SET_QUEUED; g_status[1] = ZHAC_SET_FAILED;
        CHECK(device_cmd_set_many(IEEE, 0, mixed, 2, -1, r) == DEVCMD_NO_CONVERTER,
              "  a queued key and a failed one: the failure");
        arm();
        g_status[0] = ZHAC_SET_QUEUED;
        CHECK(g_rpc_done_hook != nullptr, "  device_cmd registered the RPC-done hook");
        zhac_set_item_t done{};
        done.key = "switch_type";
        done.kind = ZHAC_VAL_STR;
        done.s = "momentary";
        if (g_rpc_done_hook) g_rpc_done_hook(IEEE, &done, false);
        CHECK(g_shadow.text_writes == 0 && g_shadow.writes == 0, "  the device refused it or said nothing: no mirror");
        if (g_rpc_done_hook) g_rpc_done_hook(IEEE, &done, true);
        CHECK(g_shadow.text_writes == 1 && std::strcmp(g_shadow.text_key, "switch_type") == 0 &&
                  std::strcmp(g_shadow.text_val, "momentary") == 0,
              "  the device took it: mirrored as a sent key");
        stub_pool_clear();
        if (g_rpc_done_hook) g_rpc_done_hook(IEEE, &done, true);
        CHECK(g_shadow.text_writes == 1, "  a device removed meanwhile: nothing");
        arm();
        g_status[0] = ZHAC_SET_BUSY;
        CHECK(device_cmd_set_many(IEEE, 0, sw, 1, -1, r) == DEVCMD_BUSY && g_shadow.text_writes == 0 &&
                  std::strcmp(device_cmd_result_str(DEVCMD_BUSY), "failed") != 0,
              "set_many: the RPC queue full -> DEVCMD_BUSY, its own words, nothing mirrored");

        // Too many keys, or none: nothing sent.
        arm();
        DevCmdKeyValue many[DEVCMD_MAX_KEYS + 1];
        for (auto& kv : many) kv = {"state", device_cmd_bool(true)};
        CHECK(device_cmd_set_many(IEEE, 0, many, DEVCMD_MAX_KEYS + 1, -1, nullptr) == DEVCMD_BAD_ARGS &&
                  device_cmd_set_many(IEEE, 0, many, 0, -1, nullptr) == DEVCMD_BAD_ARGS && g_send.messages == 0,
              "set_many: more than DEVCMD_MAX_KEYS keys or none -> BAD_ARGS, nothing sent");

        // The JSON shape every transport hands over (z2m's set message): one message, `transition` left out.
        arm();
        JsonDocument doc;
        deserializeJson(doc, "{\"state\":\"ON\",\"gradient\":[\"#ff0000\"],\"transition\":2}");
        CHECK(device_cmd_set_json(IEEE, doc.as<JsonVariantConst>(), 20) == DEVCMD_OK && g_send.messages == 1 &&
                  g_send.msg_n == 2 && std::strcmp(g_send.keys[1], "gradient") == 0 &&
                  std::strcmp(g_send.s, "[\"#ff0000\"]") == 0 && g_send.transition_ds == 20,
              "set_json: one message of the object's keys, an array as its JSON text, transition is no key");
        arm();
        deserializeJson(doc, "[1,2]");
        CHECK(device_cmd_set_json(IEEE, doc.as<JsonVariantConst>(), -1) == DEVCMD_BAD_ARGS && g_send.messages == 0,
              "set_json: not an object -> BAD_ARGS, nothing sent");
        deserializeJson(doc, "{\"state\":null,\"brightness\":5}");
        CHECK(device_cmd_set_json(IEEE, doc.as<JsonVariantConst>(), -1) == DEVCMD_BAD_VALUE && g_send.messages == 0,
              "set_json: a null value refuses the whole message");
        // W6-B fix round 4 (m-g): the RPC queue fills on a later key: the answer names the keys queued all the same.
        arm();
        g_status[0] = ZHAC_SET_QUEUED; g_status[1] = ZHAC_SET_QUEUED; g_status[2] = ZHAC_SET_BUSY;
        deserializeJson(doc, "{\"switch_type_sw1\":\"toggle\",\"switch_type_sw2\":\"toggle\",\"transition\":1,"
                             "\"switch_type_sw3\":\"toggle\"}");
        char queued[64] = "x";
        CHECK(device_cmd_set_json(IEEE, doc.as<JsonVariantConst>(), -1, queued, sizeof(queued)) == DEVCMD_BUSY &&
                  std::strcmp(queued, "switch_type_sw1, switch_type_sw2") == 0,
              "set_json: busy on the third RPC key names the two queued ones");
        arm();
        g_status[0] = ZHAC_SET_QUEUED; g_status[1] = ZHAC_SET_QUEUED; g_status[2] = ZHAC_SET_BUSY;
        char small[20] = "x";
        CHECK(device_cmd_set_json(IEEE, doc.as<JsonVariantConst>(), -1, small, sizeof(small)) == DEVCMD_BUSY &&
                  std::strcmp(small, "switch_type_sw1") == 0,
              "  cut at the last whole key");
        arm();
        g_status[0] = ZHAC_SET_QUEUED; g_status[1] = ZHAC_SET_QUEUED; g_status[2] = ZHAC_SET_QUEUED;
        CHECK(device_cmd_set_json(IEEE, doc.as<JsonVariantConst>(), -1, queued, sizeof(queued)) == DEVCMD_QUEUED &&
                  queued[0] == '\0',
              "  all queued: QUEUED, nothing to name");

        // Unknown device: every key says so.
        arm(); stub_pool_clear();
        CHECK(device_cmd_set_many(IEEE, 0, two, 2, -1, r) == DEVCMD_NOT_FOUND && r[1] == DEVCMD_NOT_FOUND &&
                  g_send.messages == 0,
              "set_many: unknown device -> NOT_FOUND for each key");
    }

    if (g_fail) { std::printf("%d check(s) failed\n", g_fail); return 1; }
    std::printf("device_cmd contract: all checks passed\n");
    return 0;
}
