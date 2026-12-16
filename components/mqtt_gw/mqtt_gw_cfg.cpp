// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// mqtt_gw_cfg.cpp — see mqtt_gw_cfg.h. Moved here from zhac-wired-core's
// mqtt_glue.cpp so the single-chip build shares it.
#include "mqtt_gw_cfg.h"

#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "mqtt_gw.h"
#include "mqtt_gw_url.h"
#include "nvs.h"
#include "zap_tls_policy.h"

static const char* TAG = "mqtt_cfg";

namespace {

constexpr const char* kNs = "mqtt_cfg";   // same namespace + keys as net-core

struct Cfg {
    uint8_t enabled = 0;
    char    url[128] = {};
    char    root[32] = {};
    char    cid[32]  = {};
    char    pin[65]  = {};   // the broker certificate pin, 64 lower-case hex digits, or "" (HS-13)
};

// A broker URL, root topic or client id is printable ASCII or it is nothing:
// ArduinoJson writes other bytes into status JSON unescaped, and the web page
// cannot parse that. Anything else is dropped as a whole.
void clean_ascii(char* s) {
    for (char* p = s; *p; p++) {
        if (static_cast<unsigned char>(*p) < 0x20 || static_cast<unsigned char>(*p) > 0x7E) { s[0] = '\0'; return; }
    }
}

Cfg read_cfg() {
    Cfg c;
    nvs_handle_t h;
    if (nvs_open(kNs, NVS_READONLY, &h) != ESP_OK) return c;
    nvs_get_u8(h, "enabled", &c.enabled);
    size_t n = sizeof(c.url);  nvs_get_str(h, "broker_url", c.url, &n);
    n = sizeof(c.root);        nvs_get_str(h, "root_topic", c.root, &n);
    n = sizeof(c.cid);         nvs_get_str(h, "client_id", c.cid, &n);
    n = sizeof(c.pin);         nvs_get_str(h, "tls_pin", c.pin, &n);
    nvs_close(h);
    clean_ascii(c.url); clean_ascii(c.root); clean_ascii(c.cid);
    uint8_t raw[32];
    if (!zap_tls_pin_parse(c.pin, raw)) c.pin[0] = '\0';
    return c;
}

// False when NVS did not keep it (R19: the request then answers an error, not OK).
bool write_str(const char* key, const char* v) {
    nvs_handle_t h;
    if (nvs_open(kNs, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t e = nvs_set_str(h, key, v);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK;
}

bool write_u8(const char* key, uint8_t v) {
    nvs_handle_t h;
    if (nvs_open(kNs, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t e = nvs_set_u8(h, key, v);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK;
}

}  // namespace

void mqtt_gw_cfg_boot(void) {
    Cfg c = read_cfg();
    if (c.root[0]) mqtt_gw_set_root_topic(c.root);
    if (c.pin[0])  mqtt_gw_set_tls_pin(c.pin);   // before the client starts
    if (c.enabled && c.url[0]) mqtt_gw_configure(c.url, c.root, c.cid);
    else if (c.cid[0])         mqtt_gw_set_client_id(c.cid);
    char safe[128];
    mqtt_url_strip_userinfo(c.url, safe, sizeof(safe));
    ESP_LOGI(TAG, "MQTT %s broker=%s root=%s", (c.enabled && c.url[0]) ? "enabled" : "disabled",
             safe[0] ? safe : "(none)", mqtt_gw_get_root_topic());
}

bool mqtt_gw_cfg_check(JsonDocument& doc) {
    const char* url  = doc["broker_url"]      | (const char*)nullptr;
    const char* root = doc["mqtt_root_topic"] | (const char*)nullptr;
    const char* cid  = doc["mqtt_client_id"]  | (const char*)nullptr;
    const char* pin  = doc["mqtt_tls_pin"]    | (const char*)nullptr;
    uint8_t raw[32];
    return (!url || !url[0] || mqtt_cfg_text_ok(url, 127, false)) &&
           (!root || !root[0] || mqtt_cfg_text_ok(root, 32, true)) &&
           (!cid || !cid[0] || mqtt_cfg_text_ok(cid, 32, false)) && (!pin || !pin[0] || zap_tls_pin_parse(pin, raw));
}

bool mqtt_gw_cfg_apply(JsonDocument& doc) {
    const char* url  = doc["broker_url"]      | (const char*)nullptr;
    const char* root = doc["mqtt_root_topic"] | (const char*)nullptr;
    const char* cid  = doc["mqtt_client_id"]  | (const char*)nullptr;
    bool saved = true;
    if (root && root[0] && strlen(root) < 32) { saved = write_str("root_topic", root) && saved; mqtt_gw_set_root_topic(root); }
    // The broker certificate pin (HS-13), before a URL change restarts the client; "" removes it. A pin that is no
    // fingerprint never gets here: mqtt_gw_cfg_check refuses the request first (R19).
    if (const char* pin = doc["mqtt_tls_pin"] | (const char*)nullptr) {
        uint8_t raw[32];
        char hex[65] = "";
        if (!pin[0] || zap_tls_pin_parse(pin, raw)) {
            if (pin[0]) zap_tls_pin_format(raw, hex);
            saved = write_str("tls_pin", hex) && saved;
            mqtt_gw_set_tls_pin(hex);
        }
    }
    if (cid && cid[0] && strlen(cid) < 32)    { saved = write_str("client_id", cid) && saved;   mqtt_gw_set_client_id(cid); }
    if (url && url[0] && strlen(url) < 127) {
        const Cfg stored = read_cfg();
        // The address the status showed, without its user name and password,
        // sent back: the broker is unchanged, so the stored URL with them stays
        // (review LOW M6). Otherwise a Save of any other field lost them.
        const bool echo = mqtt_url_is_echo(url, stored.url);
        if (!echo) saved = write_str("broker_url", url) && saved;
        // Only a running client picks it up now; a disabled one gets it from
        // NVS when enabled (mqtt_gw_configure would arm it). A save of the
        // same address reconnects, as it always did.
        if (stored.enabled) mqtt_gw_set_broker_url(echo ? stored.url : url);
    }
    if (doc["mqtt_enabled"].is<bool>()) {
        const bool en = doc["mqtt_enabled"].as<bool>();
        saved = write_u8("enabled", en ? 1 : 0) && saved;
        if (en) {
            const Cfg c = read_cfg();
            if (c.url[0]) { mqtt_gw_configure(c.url, c.root, c.cid); mqtt_gw_on_sta_up(); }
        } else {
            mqtt_gw_stop();
        }
    }
    if (!saved) ESP_LOGE(TAG, "MQTT settings applied but not all saved: a restart brings the old ones back");
    return saved;
}

void mqtt_gw_cfg_fill_status(JsonObject d) {
    // Not const: ArduinoJson keeps a `const char*` by reference but copies a
    // `char*`, and `c` dies before the document is serialised.
    Cfg c = read_cfg();
    char safe[128];
    mqtt_url_strip_userinfo(c.url, safe, sizeof(safe));
    d["mqtt_enabled"]   = c.enabled != 0;
    d["mqtt_broker"]    = safe;
    d["mqtt_client_id"] = c.cid;
    d["mqtt_tls_pin"]   = c.pin;   // a fingerprint is no secret: the broker shows its certificate to anyone
    // The stored URL sends its user name and password in clear (mqtt:// or ws://): Settings warns (HS-13).
    d["mqtt_cleartext_credentials"] = zap_url_cleartext_credentials(c.url);
}
