// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "device_cmd.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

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
        case DEVCMD_NO_MEMORY:    return "the hub is out of memory";
        case DEVCMD_BUSY:         return "the hub is busy sending other device settings: try again in a few seconds";
        case DEVCMD_QUEUED:       return "sent; shown once the device confirms";
        case DEVCMD_NOT_SAVED:    return "the hub could not save the timer: nothing sent, try again";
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
    // A secret is never kept nor echoed (device_shadow_keep's rule), and must not reach the long-text table on the
    // way there either (secret-keys review N1).
    if (zcl_attr_key_is_secret(key)) return true;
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
    if (!v) return DEVCMD_BAD_ARGS;
    const DevCmdKeyValue kv = {key, *v};
    return device_cmd_set_many(ieee, ep, &kv, 1, transition_ds, nullptr);
}

namespace {
// What one key of a message is refused for before anything is sent, or DEVCMD_OK.
DevCmdResult check_value(const char* key, const DevCmdValue* v) {
    if (!key || !key[0]) return DEVCMD_BAD_ARGS;
    if (v->kind == DEVCMD_STR && !v->s) return DEVCMD_BAD_VALUE;
    if (v->kind > DEVCMD_STR) return DEVCMD_BAD_VALUE;
    if (v->kind == DEVCMD_FLOAT && v->f != v->f) return DEVCMD_BAD_VALUE;   // NaN
    // Every transport's text stops here at ZHAC_TEXT_MAX - 1 bytes, so no converter gets more (C10 fix round 1, I2).
    if (v->kind == DEVCMD_STR && std::strlen(v->s) >= ZHAC_TEXT_MAX) return DEVCMD_TOO_LONG;
    // A colour is "#rrggbb" and not black (no colour; off is the power's job):
    // refused here, before the pool lookup, the send and the shadow, so garbage
    // never reaches a converter or a UI, and every caller hears why.
    const char* hex_sfx = suffix_of(key, "color_hex");
    if (is_channel_suffix(hex_sfx) &&
        (v->kind != DEVCMD_STR || !is_hex_colour(v->s) || std::strcmp(v->s, "#000000") == 0))
        return DEVCMD_BAD_COLOUR;
    return DEVCMD_OK;
}

zhac_set_item_t item_of(const char* key, const DevCmdValue* v) {
    zhac_set_item_t it{};
    it.key = key;
    switch (v->kind) {
        case DEVCMD_BOOL:  it.kind = ZHAC_VAL_BOOL; it.b = v->b; break;
        case DEVCMD_INT:
            if (v->i >= 0) { it.kind = ZHAC_VAL_UINT; it.u = static_cast<uint64_t>(v->i); }
            else           { it.kind = ZHAC_VAL_INT;  it.i = v->i; }
            break;
        case DEVCMD_FLOAT: it.kind = ZHAC_VAL_FLOAT; it.f = v->f; break;
        case DEVCMD_STR:   it.kind = ZHAC_VAL_STR; it.s = v->s; break;
    }
    return it;
}

// A brightness / brightness_percent whose level the adapter reported (the genLevelCtrl frame that went, alone or with
// state; a Tuya dimmer's with state ON): the level the light was sent, as z2m publishes it (light_onoff_brightness:
// `brightness`, 0 -> 1, 255 -> 254, a percent mapped, 1 -> 2 for turnsOffAtBrightness1), under `brightness` with
// the key's endpoint suffix -- never the percent, never the value as asked.
void mirror_level(uint64_t ieee, const char* key, int32_t level) {
    const char* sfx = std::strncmp(key, "brightness_percent", 18) == 0 ? key + 18 : key + 10;
    char k[ATTR_KEY_MAX];
    std::snprintf(k, sizeof(k), "brightness%s", sfx);
    device_shadow_update_optimistic(ieee, k, VAL_INT, level);
}

// After a key's frame went out (its own, or a sibling's that carried it): the shadow's optimistic value.
// `ct_sent`: the mireds a colour-temperature command left with (the adapter's outcome), -1 for none.
void mirror_sent(uint64_t ieee, const char* model, const char* manu, const char* key, const DevCmdValue* v,
                 int32_t ct_sent) {
    // A move or step is a command, not a state: no shadow attribute is made
    // for it (brightness_step still shifts the brightness it leads to).
    if (is_command_only(key)) {
        const bool onoff = std::strcmp(key, "brightness_step_onoff") == 0;
        if ((onoff || std::strcmp(key, "brightness_step") == 0) && v->kind == DEVCMD_INT)
            mirror_brightness_step(ieee, onoff, v->i);
        return;
    }

    // Optimistic shadow: many devices (the whole no-report Tuya class) send
    // nothing back after obeying, so without this the UI and the cloud show
    // the old value until the next physical change. A real report overrides.
    // A light's white and colour are mirrored in the shape its next report
    // takes: the mireds it was sent (rounded, clamped to its range) and the
    // colour from the converter's memory, each with the light's colour mode.
    // A text pick ("warm", "2700K") is the library's to convert (the same conversion that made the frame,
    // so the presets and the light's range live in one place): the shadow gets the mireds it was sent, or
    // nothing when the adapter cannot say. Text never goes into the numeric attribute. The mode mirrored with
    // it is what a light that keeps no colour memory of its own (Tuya led_control) reads after a hub restart.
    const char* ct_sfx = suffix_of(key, "color_temp");
    const bool is_white_key = is_channel_suffix(ct_sfx);
    const bool white_num = is_white_key && (v->kind == DEVCMD_INT || v->kind == DEVCMD_FLOAT);
    const bool white_text = is_white_key && v->kind == DEVCMD_STR;
    if (!is_white_key) ct_sent = -1;
    const bool white = white_num || (white_text && ct_sent >= 0);
    switch (v->kind) {
        case DEVCMD_BOOL:
            device_shadow_update_optimistic(ieee, key, VAL_BOOL, v->b ? 1 : 0);
            break;
        case DEVCMD_INT: {
            const uint8_t vt = (std::strcmp(key, "state") == 0) ? VAL_BOOL : VAL_INT;
            device_shadow_update_optimistic(ieee, key, vt, ct_sent >= 0 ? ct_sent : static_cast<int32_t>(v->i));
            break;
        }
        case DEVCMD_FLOAT:
            if (ct_sent >= 0) device_shadow_update_optimistic(ieee, key, VAL_INT, ct_sent);
            else device_shadow_update_optimistic(ieee, key, VAL_FLOAT, static_cast<int32_t>(std::lround(v->f * 100.0)));
            break;
        case DEVCMD_STR:
            // Kept for a key the device reported as text (an enum such as
            // keep_time), and created for a setting its definition exposes as
            // state (z2m STATE_SET: convertSet returns it as state), which a
            // Tuya light never reports; other text waits for the device's
            // report. A colour is mirrored below, as the light will report it, and a
            // white pick as the mireds it was sent.
            if (white_text) {
                if (ct_sent >= 0) device_shadow_update_optimistic(ieee, key, VAL_INT, ct_sent);
            } else if (!colour_suffix(key)) {
                device_shadow_update_optimistic_text(ieee, key, v->s, zhac_adapter_key_is_state(ieee, model, manu, key));
            }
            break;
    }
    if (white) mirror_str(ieee, "color_mode", ct_sfx, "color_temp");
    if (const char* sfx = colour_suffix(key)) mirror_colour(ieee, model, manu, sfx);
}

// A queued RPC key is done (the adapter's RPC task, W6-B fix round 3): the device took every frame, so its state is
// mirrored as a sent key's is; refused or not answered, nothing changes (the adapter logged it).
void rpc_done(uint64_t ieee, const zhac_set_item_t* it, bool ok) {
    if (!ok || !it || !it->key) return;
    char model[64], manu[64];
    zigbee_pool_lock();
    const ZapDevice* dev = pool_find_by_ieee(ieee);
    const bool found = dev != nullptr;
    if (found) {
        std::snprintf(model, sizeof(model), "%s", dev->model_id);
        std::snprintf(manu, sizeof(manu), "%s", dev->manufacturer_name);
    }
    zigbee_pool_unlock();
    if (!found) return;
    DevCmdValue v;
    switch (it->kind) {
        case ZHAC_VAL_BOOL:  v = device_cmd_bool(it->b); break;
        case ZHAC_VAL_UINT:  v = device_cmd_int(static_cast<int64_t>(it->u)); break;
        case ZHAC_VAL_INT:   v = device_cmd_int(it->i); break;
        case ZHAC_VAL_FLOAT: v = device_cmd_float(it->f); break;
        case ZHAC_VAL_STR:   if (!it->s) return; v = device_cmd_str(it->s); break;
        default: return;
    }
    mirror_sent(ieee, model, manu, it->key, &v, -1);
}
}  // namespace

static_assert(DEVCMD_MAX_KEYS == ZHAC_SET_MAX_KEYS, "a device_cmd message fits one adapter message");

DevCmdResult device_cmd_set_many(uint64_t ieee, uint8_t ep, const DevCmdKeyValue* kv, size_t n,
                                 int32_t transition_ds, DevCmdResult* results) {
    if (!kv || n == 0 || n > DEVCMD_MAX_KEYS) {
        for (size_t i = 0; results && i < n; ++i) results[i] = DEVCMD_BAD_ARGS;
        return DEVCMD_BAD_ARGS;
    }
    static const bool s_rpc_hooked = (zhac_adapter_register_rpc_done(rpc_done), true);   // before any RPC is queued
    (void)s_rpc_hooked;
    // The message's working set, ~1.2 KB on 32-bit: from the heap, not the caller's task stack (web server, MQTT,
    // the rule engine and the alarm on 8 KB tasks, device timers re-entering through the pre-hook; fix round 1 I3).
    struct Msg {
        DevCmdResult       res[DEVCMD_MAX_KEYS];
        bool               pending[DEVCMD_MAX_KEYS];
        char               model[64], manu[64];
        zhac_set_item_t    items[DEVCMD_MAX_KEYS];
        zhac_set_outcome_t outc[DEVCMD_MAX_KEYS];
        uint8_t            at[DEVCMD_MAX_KEYS];   // items[k] is kv[at[k]]
    };
    const std::unique_ptr<Msg> msg(new (std::nothrow) Msg{});
    if (!msg) {
        for (size_t i = 0; results && i < n; ++i) results[i] = DEVCMD_NO_MEMORY;
        return DEVCMD_NO_MEMORY;
    }
    DevCmdResult* const res = msg->res;
    bool* const pending = msg->pending;
    // 0xFFFF is the adapter's "none", so 65534 is the largest fade.
    const bool bad_fade = transition_ds != -1 && (transition_ds < 0 || transition_ds > 65534);
    size_t npending = 0;
    for (size_t i = 0; i < n; ++i) {
        res[i] = check_value(kv[i].key, &kv[i].v);
        if (res[i] == DEVCMD_OK && bad_fade) res[i] = DEVCMD_BAD_VALUE;
        // The hub's own keys (device timers) stop here. No lock is held, so the
        // hook may call set_attr itself.
        if (res[i] == DEVCMD_OK) {
            if (device_cmd_pre_fn pre = s_pre) {
                DevCmdResult out = DEVCMD_OK;
                if (pre(ieee, ep, kv[i].key, &kv[i].v, &out)) { res[i] = out; continue; }
            }
            pending[i] = true;
            npending++;
        }
    }

    if (npending) {
        // Copy what the send needs under the pool lock, then let go of it: the
        // radio dispatch blocks, and device reports must not wait on it.
        uint64_t ieee_cp = 0; uint16_t nwk_cp = 0; uint8_t ep_cp = ep;
        char* const model_cp = msg->model;
        char* const manu_cp  = msg->manu;
        zigbee_pool_lock();
        ZapDevice* dev = pool_find_by_ieee(ieee);
        const bool found = dev != nullptr;
        bool local = false;
        if (dev) {
            local   = dev->protocol == PROTO_LOCAL;
            ieee_cp = dev->ieee_addr;
            nwk_cp  = dev->nwk_addr;
            if (ep_cp == 0) ep_cp = dev->endpoints[0] ? dev->endpoints[0] : 1;
            std::snprintf(model_cp, sizeof(msg->model), "%s", dev->model_id);
            std::snprintf(manu_cp,  sizeof(msg->manu),  "%s", dev->manufacturer_name);
        }
        zigbee_pool_unlock();
        if (!found || local) {
            for (size_t i = 0; i < n; ++i) {
                if (!pending[i]) continue;
                res[i] = !found ? DEVCMD_NOT_FOUND
                                : s_local ? s_local(ieee_cp, kv[i].key, &kv[i].v) : DEVCMD_NO_CONVERTER;
            }
        } else {
            // The fade: this command's own, else the device's option, else none (the
            // option answers 0xFFFF for none, the adapter's sentinel).
            const uint16_t td = transition_ds >= 0 ? static_cast<uint16_t>(transition_ds)
                                                   : device_shadow_get_transition_ds(ieee_cp);
            size_t m = 0;
            for (size_t i = 0; i < n; ++i) {
                if (!pending[i]) continue;
                msg->at[m] = static_cast<uint8_t>(i);
                msg->items[m++] = item_of(kv[i].key, &kv[i].v);
            }
            // One message: the converters see every key (gradient + gradient_style is one frame).
            zhac_adapter_send_message(ieee_cp, model_cp, manu_cp, nwk_cp, ep_cp, msg->items, m, td, msg->outc);
            for (size_t k = 0; k < m; ++k) {
                const size_t i = msg->at[k];
                switch (msg->outc[k].status) {
                    case ZHAC_SET_SENT:
                    case ZHAC_SET_CARRIED:   // went out with a sibling's frame: mirrored as sent
                        if (msg->outc[k].level >= 0) mirror_level(ieee_cp, kv[i].key, msg->outc[k].level);
                        else mirror_sent(ieee_cp, model_cp, manu_cp, kv[i].key, &kv[i].v, msg->outc[k].ct_mireds);
                        res[i] = DEVCMD_OK;
                        break;
                    // A state-only write (the converter kept the value, nothing went on air): final, not
                    // optimistic -- a confirmed state change, the way a device report goes, so rules and Lua see
                    // it (C10 fix round 1, M1).
                    case ZHAC_SET_KEPT:
                        res[i] = keep_value(ieee_cp, kv[i].key, &kv[i].v) ? DEVCMD_OK : DEVCMD_NOT_KEPT;
                        break;
                    case ZHAC_SET_IGNORED:   // void in this message (a brightness with state OFF): done, nothing kept
                        res[i] = DEVCMD_OK;
                        break;
                    case ZHAC_SET_NO_MEMORY:
                        res[i] = DEVCMD_NO_MEMORY;
                        break;
                    // An RPC (Shelly Gen4 settings) waits for the adapter's RPC task, which mirrors it only once the
                    // device took it (rpc_done): accepted now, not done; the caller never waits for the device (W6-B
                    // fix rounds 3 and 4).
                    case ZHAC_SET_QUEUED:
                        res[i] = DEVCMD_QUEUED;
                        break;
                    case ZHAC_SET_BUSY:
                        res[i] = DEVCMD_BUSY;
                        break;
                    default:
                        res[i] = DEVCMD_NO_CONVERTER;
                        break;
                }
            }
        }
    }
    DevCmdResult first = DEVCMD_OK;
    bool queued = false;
    for (size_t i = 0; i < n; ++i) {
        if (results) results[i] = res[i];
        queued = queued || res[i] == DEVCMD_QUEUED;
        if (first == DEVCMD_OK && !device_cmd_accepted(res[i])) first = res[i];
    }
    return first == DEVCMD_OK && queued ? DEVCMD_QUEUED : first;
}
