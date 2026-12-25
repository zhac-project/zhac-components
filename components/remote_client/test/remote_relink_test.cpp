// SPDX-FileCopyrightText: 2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// remote_client.cpp's task, cut out at build time (CMakeLists.txt), when somebody presses Connect while the link is up,
// on its way, or waiting for its next try: a new address or token replaces the link at once.
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "remote_nvs.h"
#include "remote_state.h"

namespace {

// ── A clock, and what happens at which millisecond ──
uint32_t g_now = 0;
std::multimap<uint32_t, std::function<void()>> g_plan;
struct Done {};
void after(uint32_t ms, std::function<void()> f) { g_plan.emplace(g_now + ms, std::move(f)); }
uint32_t esp_log_timestamp() { return g_now; }

// ── FreeRTOS ──
using EventBits_t = uint32_t;
constexpr int pdTRUE = 1, pdFALSE = 0;
#define pdMS_TO_TICKS(ms) (ms)
EventBits_t g_bits = 0;
int s_remote_evt = 0;
void xEventGroupSetBits(int, EventBits_t b) { g_bits |= b; }
[[maybe_unused]] void xEventGroupClearBits(int, EventBits_t b) { g_bits &= ~b; }
EventBits_t xEventGroupWaitBits(int, EventBits_t want, int clear, int, uint32_t ms) {
    const uint32_t end = g_now + ms;
    while (!(g_bits & want)) {
        if (g_plan.empty()) throw Done{};
        if (g_plan.begin()->first > end) { g_now = end; break; }
        auto next = g_plan.extract(g_plan.begin());
        g_now = next.key();
        next.mapped()();
    }
    const EventBits_t got = g_bits;
    if (clear) g_bits &= ~want;
    return got;
}
struct RxItem { char* json; size_t len; };
int g_rx = 0;   // answers to the sign-in that wait
int s_rx_queue = 0, s_tx_queue = 0, s_alert_queue = 0;
int xQueueReceive(int, RxItem*, int) { return g_rx ? (g_rx--, pdTRUE) : pdFALSE; }
void heap_caps_free(void*) {}
void* s_task = nullptr;
void vTaskDelete(void*) { throw Done{}; }
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag))
const char* const TAG = "remote_client";
#define CONFIG_ZHAC_REMOTE_BACKOFF_MAX_S 60

// ── The rest of remote_client.cpp that the task uses ──
#include "remote_relink_decl.inc"
RemoteCfg s_cfg = {};
std::atomic<bool> s_running{false}, s_rx_lost{false};
std::atomic<RemoteState> s_state{REMOTE_STATE_DISABLED};
std::atomic<uint32_t> s_connected_since{0};
uint8_t s_attempt = 0;
uint32_t s_auth_id = 0, s_auth_enter_ms = 0;
bool uplink_has_ip() { return true; }
void drain_tx_queue() {}
void rx_frame_reset() {}
bool send_queued(int, bool) { return true; }
uint32_t esp_random() { return 0; }
uint32_t remote_backoff_compute(uint8_t, uint32_t max_s, uint32_t) { return max_s; }   // the longest wait

RemoteCfg g_nvs = {};
bool remote_nvs_load(bool* en, char* url, size_t ucap, char* tok, size_t tcap, char* dev, size_t dcap) {
    *en = g_nvs.enabled;
    snprintf(url, ucap, "%s", g_nvs.url);
    snprintf(tok, tcap, "%s", g_nvs.token);
    snprintf(dev, dcap, "%s", g_nvs.devid);
    return true;
}

// ── The websocket client and the servers ──
struct Client { std::string url; bool connected; };
Client* s_ws = nullptr;
std::set<std::string> g_up, g_silent;   // servers that answer; servers that do not even refuse
std::vector<std::string> g_log;         // "open <url>", "auth <token>"
void start_ws_client() {
    s_ws = new Client{s_cfg.url, false};
    g_log.push_back("open " + s_ws->url);
    if (g_silent.count(s_ws->url)) return;
    after(100, [c = s_ws] {
        if (c != s_ws) return;
        c->connected = g_up.count(c->url) != 0;
        xEventGroupSetBits(0, EVB_WSS_EVENT);
    });
}
bool esp_websocket_client_is_connected(Client* c) { return c->connected; }
void esp_websocket_client_stop(Client* c) {   // an event of the old client may still be there
    c->connected = false;
    xEventGroupSetBits(0, EVB_WSS_EVENT);
}
void esp_websocket_client_destroy(Client* c) { delete c; }
void send_auth_frame() {
    g_log.push_back(std::string("auth ") + s_cfg.token);
    s_auth_id = 1;
    after(50, [c = s_ws] { if (c == s_ws) { g_rx++; xEventGroupSetBits(0, EVB_TX); } });
}
void handle_rx_frame(const char*, size_t) {   // the server takes every token
    if (s_state != REMOTE_STATE_AUTHENTICATING || !s_auth_id) return;
    s_auth_id = 0;
    s_state = REMOTE_STATE_READY;
    xEventGroupSetBits(0, EVB_AUTH_OK);
}

#include "remote_relink_task.inc"

int g_failures = 0;
void check(const char* what, std::vector<std::string> log, RemoteState st) {
    if (g_log == log && s_state == st) { printf("  ok:   %s\n", what); }
    else {
        g_failures++;
        printf("  FAIL: %s: %s", what, remote_state_name(s_state));
        for (auto& l : g_log) printf(", %s", l.c_str());
        printf("\n");
    }
    g_log.clear();
}
void press_connect(const char* url, const char* token) {   // what the settings page does
    g_nvs.enabled = true;
    snprintf(g_nvs.url, sizeof(g_nvs.url), "%s", url);
    snprintf(g_nvs.token, sizeof(g_nvs.token), "%s", token);
    xEventGroupSetBits(0, EVB_RELOAD_CFG | EVB_ENABLE);
}

}  // namespace

int main() {
    constexpr auto READY = REMOTE_STATE_READY;
    g_up = {"a", "b"};
    g_silent = {"silent"};
    after(0,     [] { press_connect("a", "t1"); });
    after(3000,  [] { check("linked", {"open a", "auth t1"}, READY); press_connect("a", "t1"); });
    after(6000,  [] { check("the same address and token: the link stays", {}, READY); press_connect("b", "t1"); });
    after(9000,  [] {
        check("a new address: linked there", {"open b", "auth t1"}, READY);
        if (s_connected_since < 6) { g_failures++; printf("  FAIL: \"connected since\" is from the old link\n"); }
        press_connect("b", "t2");
    });
    after(12000, [] { check("a new token: signed in again", {"open b", "auth t2"}, READY); press_connect("down", "t2"); });
    after(15000, [] { check("an address that refuses: a long wait", {"open down"}, REMOTE_STATE_BACKOFF); press_connect("b", "t2"); });
    after(18000, [] { check("  the right address ends the wait", {"open b", "auth t2"}, READY); g_up = {}; press_connect("a", "t2"); });
    after(21000, [] { check("a server that is off: a long wait", {"open a"}, REMOTE_STATE_BACKOFF); g_up = {"a"}; press_connect("a", "t2"); });
    after(24000, [] { check("  Connect tries again at once", {"open a", "auth t2"}, READY); press_connect("silent", "t2"); });
    after(27000, [] { check("an address that does not answer", {"open silent"}, REMOTE_STATE_CONNECTING); press_connect("a", "t2"); });
    after(30000, [] { check("  a new one does not wait for it", {"open a", "auth t2"}, READY); xEventGroupSetBits(0, EVB_DISABLE | EVB_RELOAD_CFG | EVB_ENABLE); });
    after(33000, [] { check("Disconnect and Connect in one go", {"open a", "auth t2"}, READY); xEventGroupSetBits(0, EVB_DISABLE); });
    after(36000, [] { g_failures++; printf("  FAIL: Disconnect did not end the task\n"); });
    try { task_remote_body(nullptr); } catch (Done&) {}
    if (s_ws || s_state != REMOTE_STATE_DISABLED) { g_failures++; printf("  FAIL: Disconnect left the link open\n"); }
    printf("remote_relink: %s\n", g_failures ? "FAILED" : "OK");
    return g_failures ? 1 : 0;
}
