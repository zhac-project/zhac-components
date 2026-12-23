// SPDX-FileCopyrightText: 2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The loop in remote_client.cpp's task that works off the received commands, cut out at build time (CMakeLists.txt):
// up to 32 of them wait, and a bind can take 10 s, so an alarm alert raised meanwhile goes out between two of them.
#include <atomic>
#include <cassert>
#include <cstdio>
#include <deque>
#include <string>
#include <vector>

#include "remote_state.h"

namespace {

struct RxItem { char* json; size_t len; };
constexpr int pdTRUE = 1;
const char* const TAG = "remote_client";
#define ESP_LOGW(tag, ...) ((void)(tag))

std::deque<RxItem>      g_rx;
std::deque<std::string> g_alerts;
std::deque<RxItem>*      s_rx_queue = &g_rx;
std::deque<std::string>* s_alert_queue = &g_alerts;
std::atomic<RemoteState> s_state{REMOTE_STATE_READY};
std::vector<std::string> g_out;   // what happened, in order
bool g_link_dead = false;

int xQueueReceive(std::deque<RxItem>* q, RxItem* out, int) {
    if (q->empty()) return 0;
    *out = q->front();
    q->pop_front();
    return pdTRUE;
}
void heap_caps_free(void*) {}
bool send_queued(std::deque<std::string>* q, bool keep) {
    assert(keep);                            // an alert that did not go out stays
    if (q->empty()) return true;
    if (g_link_dead) { g_out.push_back("failed"); return false; }
    for (; !q->empty(); q->pop_front()) g_out.push_back(q->front());
    return true;
}
void handle_rx_frame(const char* json, size_t) {
    g_out.push_back(json);
    if (g_out.back() == "auth") s_state = REMOTE_STATE_READY;
    if (g_out.back() == "bind") g_alerts.push_back("ALERT");   // the alarm goes off while the hub binds
}

std::vector<std::string> run(std::vector<const char*> commands) {
    g_out.clear();
    for (const char* c : commands) g_rx.push_back({const_cast<char*>(c), 1});
    auto step = [](RemoteEvent ev) { s_state = remote_state_next(s_state, ev); };
#include "remote_rx_loop.inc"
    assert(g_rx.empty());
    return g_out;
}

using Out = std::vector<std::string>;

}  // namespace

int main() {
    assert((run({"get", "bind", "set", "set"}) == Out{"get", "bind", "ALERT", "set", "set"}));

    // Not signed in yet: the alert waits for the answer.
    g_alerts = {"ALERT"};
    s_state = REMOTE_STATE_AUTHENTICATING;
    assert((run({"auth", "get"}) == Out{"auth", "ALERT", "get"}));

    // A dead link: one try, not one (up to 2 s) before each command; the alert stays for the next connection.
    g_alerts = {"ALERT"};
    g_link_dead = true;
    assert((run({"get", "set", "set"}) == Out{"failed", "get", "set", "set"}));
    assert(g_alerts.size() == 1 && s_state == REMOTE_STATE_BACKOFF);

    std::printf("remote_rx_loop: OK\n");
    return 0;
}
