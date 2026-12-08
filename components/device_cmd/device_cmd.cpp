// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "device_cmd.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "device_shadow.h"
#include "zap_common.h"
#include "zcl_attribute.h"
#include "zhc_adapter.h"
#include "zigbee_pool.h"

const char* device_cmd_result_str(DevCmdResult r) {
    switch (r) {
        case DEVCMD_OK:           return "ok";
        case DEVCMD_BAD_ARGS:     return "missing key or value";
        case DEVCMD_BAD_VALUE:    return "value must be bool / number / string";
        case DEVCMD_NOT_FOUND:    return "device not found";
        case DEVCMD_NO_CONVERTER: return "no zhc converter";
        case DEVCMD_BAD_NAME:     return "name must be 1-29 characters without quotes, backslashes or control characters";
        case DEVCMD_RADIO:        return "radio refused";
        case DEVCMD_BAD_COLOUR:   return "colour must be #rrggbb, not black";
        case DEVCMD_LOCAL:        return "hub I/O device: change its pins in Settings > I/O";
        case DEVCMD_TIMER_ORDER:  return "Turn-off time is before turn-on time";
        case DEVCMD_TIMER_FULL:   return "Too many timers";
        case DEVCMD_TOO_LONG:     return "text value too long (max 1023 bytes)";
        case DEVCMD_NOT_KEPT:     return "the hub could not keep the value (device table full)";
    }
    return "failed";
}

DevCmdValue device_cmd_number(double d) {
    if (d == std::floor(d) && std::fabs(d) < 9.2e18) return device_cmd_int(static_cast<int64_t>(d));
    return device_cmd_float(d);
}

namespace {
// "color_hex" or "color_hex_<label>": the suffix after the base name, else nullptr.
const char* suffix_of(const char* key, const char* base) {
    const size_t n = std::strlen(base);
    if (std::strncmp(key, base, n) != 0) return nullptr;
    return (key[n] == '\0' || key[n] == '_') ? key + n : nullptr;
}
// The suffix of a light channel: "" for the only one, "_l2" for the second.
// Not "_startup" (color_temp_startup is a setting, not the light's temperature).
bool is_channel_suffix(const char* sfx) { return sfx && (sfx[0] == '\0' || (sfx[0] == '_' && sfx[1] == 'l')); }
bool is_hex_colour(const char* s) {
    if (!s || s[0] != '#' || std::strlen(s) != 7) return false;
    for (int i = 1; i < 7; i++) if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
    return true;
}
// The keys a colour write uses (the shared converter's): the channel suffix
// of `key` when it is one of them, else nullptr.
const char* colour_suffix(const char* key) {
    static constexpr const char* kColourKeys[] = {
        "color_hex", "color", "color_xy", "color_hs", "color_x", "color_y", "hue", "saturation"};
    for (const char* base : kColourKeys)
        if (const char* sfx = suffix_of(key, base); is_channel_suffix(sfx)) return sfx;
    return nullptr;
}
void mirror_str(uint64_t ieee, const char* base, const char* suffix, const char* text) {
    char key[ATTR_KEY_MAX];
    std::snprintf(key, sizeof(key), "%s%s", base, suffix);
    device_shadow_update_optimistic_str(ieee, key, text);
}
// The colour and its mode as the hub will publish them, from the converter's
// colour memory the write just updated: the colour at full brightness, not the
// text that was picked, so the optimistic value and the next report agree.
void mirror_colour(uint64_t ieee, const char* model, const char* manu, const char* suffix) {
    char hex[8];
    const char* mode = nullptr;
    if (!zhac_adapter_color_state(ieee, model, manu, hex, &mode)) return;
    if (hex[0]) mirror_str(ieee, "color_hex", suffix, hex);
    if (mode) mirror_str(ieee, "color_mode", suffix, mode);
}
// Commands, not states: the shadow must never grow an attribute named after
// them (the optimistic write upserts). brightness_step(_onoff) is mirrored
// separately, into brightness (and state).
bool is_command_only(const char* key) {
    static constexpr const char* kKeys[] = {
        "brightness_move", "brightness_move_onoff", "brightness_step", "brightness_step_onoff",
        "color_temp_move", "colortemp_move", "color_temp_step",
        "hue_move", "hue_step", "saturation_move", "saturation_step"};
    for (const char* k : kKeys)
        if (std::strcmp(key, k) == 0) return true;
    return false;
}
// The brightness (and, for _onoff, the state) a brightness_step of `delta`
// leads to, as z2m's light_brightness_step computes it from the shadow's
// brightness and state: it moves a light that is on (always for _onoff),
// stops at 254, and at 1 unless it may turn off (_onoff, or a light that is
// off). A state the shadow does not hold counts as on. Nothing is mirrored
// without a known brightness or for a step of 0 (z2m reads the level back:
// the encoder queues that read).
void mirror_brightness_step(uint64_t ieee, bool onoff, int64_t delta) {
    ShadowAttr b{}, st{};
    if (delta == 0 || !device_shadow_get_attr(ieee, "brightness", &b) || b.val_type != VAL_INT) return;
    const bool off = device_shadow_get_attr(ieee, "state", &st) &&
                     (st.val_type == VAL_STR ? std::strcmp(st.str_val, "OFF") == 0 : st.int_val == 0);
    int64_t level = b.int_val;
    if (onoff || !off) level += delta < -1000 ? -1000 : delta > 1000 ? 1000 : delta;   // 254 at most: no overflow
    if (level > 254) level = 254;
    const int64_t floor_level = (onoff || off) ? 0 : 1;
    if (level < floor_level) level = floor_level;
    device_shadow_update_optimistic(ieee, "brightness", VAL_INT, static_cast<int32_t>(level));
    if (onoff) device_shadow_update_optimistic(ieee, "state", VAL_BOOL, level != 0 ? 1 : 0);
}
// The rule hop the next kept write on this task carries (device_cmd_set_hop).
thread_local uint8_t t_hop = 0;

// A state-only write as a confirmed state change: bool, integer ("state" as a bool), decimal x100, or text (a long
// one through the long-text table). device_shadow_keep: past the pipeline, nothing when the value is already held.
// False when the shadow could not keep it (its table full, or the long-text table): the set reports DEVCMD_NOT_KEPT.
bool keep_value(uint64_t ieee, const char* key, const DevCmdValue* v) {
    ZclAttribute a{};
    switch (v->kind) {
        case DEVCMD_BOOL:  zcl_attr_set_int(&a, key, v->b ? 1 : 0, VAL_BOOL); break;
        case DEVCMD_INT:
            zcl_attr_set_int(&a, key, static_cast<int32_t>(v->i), std::strcmp(key, "state") == 0 ? VAL_BOOL : VAL_INT);
            break;
        case DEVCMD_FLOAT: zcl_attr_set_int(&a, key, static_cast<int32_t>(std::lround(v->f * 100.0)), VAL_FLOAT); break;
        case DEVCMD_STR:
            zcl_attr_set_str(&a, key, "");
            if (!device_shadow_text_put(ieee, key, v->s, std::strlen(v->s), a.str_val)) return false;
            break;
    }
    a.hop = t_hop;
    return device_shadow_keep(ieee, &a);
}
}  // namespace

void device_cmd_set_hop(uint8_t hop) { t_hop = hop; }

static device_cmd_local_fn s_local = nullptr;
void device_cmd_set_local_handler(device_cmd_local_fn fn) { s_local = fn; }
static device_cmd_pre_fn s_pre = nullptr;
void device_cmd_set_pre_hook(device_cmd_pre_fn fn) { s_pre = fn; }

DevCmdResult device_cmd_set_attr(uint64_t ieee, uint8_t ep, const char* key, const DevCmdValue* v) {
    return device_cmd_set_attr_ex(ieee, ep, key, v, -1);
}

DevCmdResult device_cmd_set_attr_ex(uint64_t ieee, uint8_t ep, const char* key, const DevCmdValue* v,
                                    int32_t transition_ds) {
    if (!key || !key[0] || !v) return DEVCMD_BAD_ARGS;
    if (v->kind == DEVCMD_STR && !v->s) return DEVCMD_BAD_VALUE;
    if (v->kind > DEVCMD_STR) return DEVCMD_BAD_VALUE;
    if (v->kind == DEVCMD_FLOAT && v->f != v->f) return DEVCMD_BAD_VALUE;   // NaN
    // Every transport's text stops here at ZHAC_TEXT_MAX - 1 bytes, so no converter gets more (C10 fix round 1, I2).
    if (v->kind == DEVCMD_STR && std::strlen(v->s) >= ZHAC_TEXT_MAX) return DEVCMD_TOO_LONG;
    // 0xFFFF is the adapter's "none", so 65534 is the largest fade.
    if (transition_ds != -1 && (transition_ds < 0 || transition_ds > 65534)) return DEVCMD_BAD_VALUE;

    // A colour is "#rrggbb" and not black (no colour; off is the power's job):
    // refused here, before the pool lookup, the send and the shadow, so garbage
    // never reaches a converter or a UI, and every caller hears why.
    const char* hex_sfx = suffix_of(key, "color_hex");
    if (is_channel_suffix(hex_sfx) &&
        (v->kind != DEVCMD_STR || !is_hex_colour(v->s) || std::strcmp(v->s, "#000000") == 0))
        return DEVCMD_BAD_COLOUR;

    // The hub's own keys (device timers) stop here. No lock is held, so the
    // hook may call set_attr itself.
    if (device_cmd_pre_fn pre = s_pre) {
        DevCmdResult out = DEVCMD_OK;
        if (pre(ieee, ep, key, v, &out)) return out;
    }

    // Copy what the send needs under the pool lock, then let go of it: the
    // radio dispatch blocks, and device reports must not wait on it.
    uint64_t ieee_cp = 0; uint16_t nwk_cp = 0; uint8_t ep_cp = ep;
    char model_cp[64], manu_cp[64];
    zigbee_pool_lock();
    ZapDevice* dev = pool_find_by_ieee(ieee);
    if (!dev) { zigbee_pool_unlock(); return DEVCMD_NOT_FOUND; }
    const bool local = dev->protocol == PROTO_LOCAL;
    ieee_cp = dev->ieee_addr;
    nwk_cp  = dev->nwk_addr;
    if (ep_cp == 0) ep_cp = dev->endpoints[0] ? dev->endpoints[0] : 1;
    std::snprintf(model_cp, sizeof(model_cp), "%s", dev->model_id);
    std::snprintf(manu_cp,  sizeof(manu_cp),  "%s", dev->manufacturer_name);
    zigbee_pool_unlock();
    if (local) return s_local ? s_local(ieee_cp, key, v) : DEVCMD_NO_CONVERTER;

    // The fade: this command's own, else the device's option, else none (the
    // option answers 0xFFFF for none, the adapter's sentinel).
    const uint16_t td = transition_ds >= 0 ? static_cast<uint16_t>(transition_ds)
                                           : device_shadow_get_transition_ds(ieee_cp);

    bool ok = false;
    switch (v->kind) {
        case DEVCMD_BOOL:
            ok = zhac_adapter_send_bool(ieee_cp, model_cp, manu_cp, nwk_cp, ep_cp, key, v->b, td);
            break;
        case DEVCMD_INT:
            ok = v->i >= 0
                ? zhac_adapter_send_uint(ieee_cp, model_cp, manu_cp, nwk_cp, ep_cp, key, static_cast<uint64_t>(v->i),
                                       td)
                : zhac_adapter_send_number(ieee_cp, model_cp, manu_cp, nwk_cp, ep_cp, key, static_cast<double>(v->i),
                                         td);
            break;
        case DEVCMD_FLOAT:
            ok = zhac_adapter_send_float(ieee_cp, model_cp, manu_cp, nwk_cp, ep_cp, key, v->f, td);
            break;
        case DEVCMD_STR:
            ok = zhac_adapter_send_string(ieee_cp, model_cp, manu_cp, nwk_cp, ep_cp, key, v->s, td);
            break;
    }
    if (!ok) return DEVCMD_NO_CONVERTER;

    // A state-only write (the converter kept the value, nothing went on air): final, not optimistic -- a confirmed
    // state change, the way a device report goes, so rules and Lua see it (C10 fix round 1, M1).
    if (zhac_adapter_last_send_kept()) return keep_value(ieee_cp, key, v) ? DEVCMD_OK : DEVCMD_NOT_KEPT;

    // A move or step is a command, not a state: no shadow attribute is made
    // for it (brightness_step still shifts the brightness it leads to).
    if (is_command_only(key)) {
        const bool onoff = std::strcmp(key, "brightness_step_onoff") == 0;
        if ((onoff || std::strcmp(key, "brightness_step") == 0) && v->kind == DEVCMD_INT)
            mirror_brightness_step(ieee_cp, onoff, v->i);
        return DEVCMD_OK;
    }

    // Optimistic shadow: many devices (the whole no-report Tuya class) send
    // nothing back after obeying, so without this the UI and the cloud show
    // the old value until the next physical change. A real report overrides.
    // A light's white and colour are mirrored in the shape its next report
    // takes: the mireds it was sent (rounded, clamped to its range) and the
    // colour from the converter's memory, each with the light's colour mode.
    // A text pick ("warm", "2700K") is the library's to convert (the same conversion that made the frame,
    // so the presets and the light's range live in one place): the shadow gets the mireds it was sent, or
    // nothing when the adapter cannot say. Text never goes into the numeric attribute.
    const char* ct_sfx = suffix_of(key, "color_temp");
    const bool is_white_key = is_channel_suffix(ct_sfx);
    const bool white_num = is_white_key && (v->kind == DEVCMD_INT || v->kind == DEVCMD_FLOAT);
    const bool white_text = is_white_key && v->kind == DEVCMD_STR;
    const int32_t ct_sent = white_num ? zhac_adapter_color_temp_sent(ieee_cp, model_cp, manu_cp,
                                            v->kind == DEVCMD_INT ? static_cast<double>(v->i) : v->f)
                          : white_text ? zhac_adapter_color_temp_text_sent(ieee_cp, model_cp, manu_cp, v->s)
                                       : -1;
    const bool white = white_num || (white_text && ct_sent >= 0);
    switch (v->kind) {
        case DEVCMD_BOOL:
            device_shadow_update_optimistic(ieee_cp, key, VAL_BOOL, v->b ? 1 : 0);
            break;
        case DEVCMD_INT: {
            const uint8_t vt = (std::strcmp(key, "state") == 0) ? VAL_BOOL : VAL_INT;
            device_shadow_update_optimistic(ieee_cp, key, vt, ct_sent >= 0 ? ct_sent : static_cast<int32_t>(v->i));
            break;
        }
        case DEVCMD_FLOAT:
            if (ct_sent >= 0) device_shadow_update_optimistic(ieee_cp, key, VAL_INT, ct_sent);
            else device_shadow_update_optimistic(ieee_cp, key, VAL_FLOAT, static_cast<int32_t>(std::lround(v->f * 100.0)));
            break;
        case DEVCMD_STR:
            // Kept for a key the device reported as text (an enum such as
            // keep_time), and created for a setting its definition exposes as
            // state (z2m STATE_SET: convertSet returns it as state), which a
            // Tuya light never reports; other text waits for the device's
            // report. A colour is mirrored below, as the light will report it, and a
            // white pick as the mireds it was sent.
            if (white_text) {
                if (ct_sent >= 0) device_shadow_update_optimistic(ieee_cp, key, VAL_INT, ct_sent);
            } else if (!colour_suffix(key)) {
                device_shadow_update_optimistic_text(ieee_cp, key, v->s,
                    zhac_adapter_key_is_state(ieee_cp, model_cp, manu_cp, key));
            }
            break;
    }
    if (white) mirror_str(ieee_cp, "color_mode", ct_sfx, "color_temp");
    if (const char* sfx = colour_suffix(key)) mirror_colour(ieee_cp, model_cp, manu_cp, sfx);
    return DEVCMD_OK;
}

