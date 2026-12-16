// SPDX-FileCopyrightText: 2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The cloud link's send loop (review 2026-12-16 R17): a failed send used to free the item and go on, so an alarm
// notice sent into a dying link was lost. remote_txq_send stops at the first failure; an alert goes back to the
// front of its own queue for the next connection, anything else is dropped and counted.
#include "remote_txq.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <string>
#include <vector>

namespace {

struct FakeQ {   // a FreeRTOS queue of `cap` items
    std::deque<TxItem> d;
    size_t cap = 4;
    bool pop(TxItem* t) {
        if (d.empty()) return false;
        *t = d.front();
        d.pop_front();
        return true;
    }
    bool push_front(const TxItem& t) {
        if (d.size() >= cap) return false;
        d.push_front(t);
        return true;
    }
};

std::vector<std::string> g_sent, g_freed;
int g_fail_at = -1;   // the send with this index fails (-1: none)
int g_sends = 0;
uint32_t g_drops = 0;

TxItem item(const char* s) { return TxItem{const_cast<char*>(s), std::char_traits<char>::length(s)}; }
bool send(const TxItem& t) {
    if (g_sends++ == g_fail_at) return false;
    g_sent.emplace_back(t.json, t.len);
    return true;
}
void free_item(const TxItem& t) { g_freed.emplace_back(t.json, t.len); }
void drop() { g_drops++; }
void reset(int fail_at) { g_sent.clear(); g_freed.clear(); g_fail_at = fail_at; g_sends = 0; g_drops = 0; }

}  // namespace

int main() {
    FakeQ q;
    // Every send works: all go, in order, each freed, nothing left.
    reset(-1);
    q.d = {item("a"), item("b"), item("c")};
    assert(remote_txq_send(q, true, send, free_item, drop));
    assert((g_sent == std::vector<std::string>{"a", "b", "c"}) && g_freed.size() == 3 && q.d.empty() && !g_drops);

    // An alert whose send fails goes back to the front, the ones after it wait behind it; nothing is dropped.
    reset(1);
    q.d = {item("a1"), item("a2"), item("a3")};
    assert(!remote_txq_send(q, true, send, free_item, drop));
    assert((g_sent == std::vector<std::string>{"a1"}) && (g_freed == std::vector<std::string>{"a1"}));
    assert(q.d.size() == 2 && std::string(q.d[0].json) == "a2" && std::string(q.d[1].json) == "a3" && !g_drops);

    // Anything else: the failed item is dropped and counted, the rest stay for after the reconnect.
    reset(0);
    q.d = {item("t1"), item("t2")};
    assert(!remote_txq_send(q, false, send, free_item, drop));
    assert(g_sent.empty() && (g_freed == std::vector<std::string>{"t1"}) && g_drops == 1);
    assert(q.d.size() == 1 && std::string(q.d[0].json) == "t2");

    // An alert that cannot go back (its queue filled up meanwhile) is dropped and counted, never leaked.
    reset(0);
    q.d = {item("x")};
    FakeQ full = q;
    full.cap = 0;
    assert(!remote_txq_send(full, true, send, free_item, drop));
    assert((g_freed == std::vector<std::string>{"x"}) && g_drops == 1);

    std::printf("remote_txq: OK\n");
    return 0;
}
