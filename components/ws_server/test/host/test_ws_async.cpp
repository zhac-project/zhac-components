// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Review 2026-12-16 R16: ws_server_broadcast wrote every socket in turn on the caller's task, up to SO_SNDTIMEO (3 s)
// per send to a stalled browser; on the wired hub that caller is the event pump (rules, alarm, timers wait), the
// status tick, or any task that logs (the WS log sink). Broadcasts now go through a bounded queue to one sender task.
// Checked here: a broadcast returns at once while a client stalls; frames go out in order; a full queue drops the
// oldest and counts it.
#include "ws_server.h"
#include "esp_log.h"
#include "freertos/task.h"   // g_tasks_start

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

static int g_failures = 0;
#define CHECK(cond, msg) do {                                      \
    if (cond) { printf("PASS: %s\n", msg); }                       \
    else      { printf("FAIL: %s\n", msg); g_failures++; }         \
} while (0)

static std::atomic<bool> g_hold{false};      // while set, a send blocks (a browser that reads nothing)
static std::atomic<bool> g_held{false};      // a send is blocked right now
static std::mutex g_sent_mu;
static std::vector<std::string> g_sent;      // frames written, in order

esp_err_t httpd_ws_send_frame_async(httpd_handle_t, int, httpd_ws_frame_t* f) {
    while (g_hold) { g_held = true; std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    g_held = false;
    std::lock_guard<std::mutex> l(g_sent_mu);
    g_sent.emplace_back(reinterpret_cast<const char*>(f->payload), f->len);
    return ESP_OK;
}
esp_err_t httpd_sess_trigger_close(httpd_handle_t, int) { return ESP_OK; }
void host_log(const char*, const char*, ...) {}

static std::string frame(int i) { return "{\"n\":" + std::to_string(i) + "}"; }
static void broadcast(int i) { const std::string s = frame(i); ws_server_broadcast(s.data(), s.size()); }
static size_t sent() { std::lock_guard<std::mutex> l(g_sent_mu); return g_sent.size(); }
static bool wait_sent(size_t n) {
    for (int i = 0; i < 2000 && sent() < n; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return sent() >= n;
}

int main() {
    g_tasks_start = true;                    // the sender task runs as a thread
    ws_server_init();
    httpd_req_t req{HTTP_GET, reinterpret_cast<void*>(static_cast<intptr_t>(7))};
    g_ws_uri->handler(&req);                 // fd 7 is a client
    CHECK(ws_server_client_count() == 1, "client registered");

    // A browser that reads nothing: the first frame sits in its send; the callers go on.
    g_hold = true;
    broadcast(0);
    for (int i = 0; i < 2000 && !g_held; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(g_held, "the sender is stuck in the stalled client's send");
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 1; i <= 3; i++) broadcast(i);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ms < 50, "three broadcasts return at once while the client stalls");
    g_hold = false;
    CHECK(wait_sent(4), "the frames go out once it reads again");
    {
        std::lock_guard<std::mutex> l(g_sent_mu);
        CHECK((g_sent == std::vector<std::string>{frame(0), frame(1), frame(2), frame(3)}), "in the order they were broadcast");
        g_sent.clear();
    }

    // More than the queue holds while the client stalls: the oldest waiting go, counted; the newest go out in order.
    const uint32_t dropped0 = ws_server_tx_dropped();
    g_hold = true;
    broadcast(100);                          // in flight
    for (int i = 0; i < 2000 && !g_held; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    for (int i = 101; i <= 140; i++) broadcast(i);
    CHECK(ws_server_tx_dropped() - dropped0 == 40 - WS_SERVER_TX_DEPTH, "a full queue drops the oldest frames and counts them");
    g_hold = false;
    CHECK(wait_sent(1 + WS_SERVER_TX_DEPTH), "the rest go out");
    {
        std::lock_guard<std::mutex> l(g_sent_mu);
        bool newest = g_sent.size() == 1 + WS_SERVER_TX_DEPTH && g_sent[0] == frame(100);
        for (int k = 0; newest && k < WS_SERVER_TX_DEPTH; k++) newest = g_sent[1 + k] == frame(141 - WS_SERVER_TX_DEPTH + k);
        CHECK(newest, "the frame in flight, then the newest ones, in order");
    }

    // Big frames: what waits stays within WS_SERVER_TX_BYTES (12 frames of 10 KB fit in 128 KB, a 13th does not).
    {
        std::lock_guard<std::mutex> l(g_sent_mu);
        g_sent.clear();
    }
    const uint32_t dropped1 = ws_server_tx_dropped();
    const std::string big = "{\"x\":\"" + std::string(10 * 1024 - 8, 'x') + "\"}";
    g_hold = true;
    broadcast(200);                          // in flight
    for (int i = 0; i < 2000 && !g_held; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    for (int i = 0; i < 20; i++) ws_server_broadcast(big.data(), big.size());
    CHECK(ws_server_tx_dropped() - dropped1 == 8, "20 frames of 10 KB waiting: the oldest 8 go, 120 KB stay");
    g_hold = false;
    CHECK(wait_sent(13), "the in-flight frame and the 12 that fit go out");
    printf("%s\n", g_failures ? "FAILED" : "ALL PASSED");
    return g_failures ? 1 : 0;
}
