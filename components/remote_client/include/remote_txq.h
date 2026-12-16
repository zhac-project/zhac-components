// SPDX-FileCopyrightText: 2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The cloud link's outgoing queue rules (review 2026-12-16 R17). Alerts (remote_event_held_offline) have a queue of
// their own, so a burst of state pushes cannot push one out, and it is sent first. A send that fails stops the loop
// (the caller reconnects): an alert goes back to the front of its queue for the next connection, anything else is
// dropped and counted, as a reconnect sends the state again. Over a FreeRTOS queue in the firmware, a fake one in
// test/remote_txq_test.cpp.
#pragma once

#include <cstddef>

// One queued frame: a PSRAM copy of the whole envelope, owned by the queue.
struct TxItem {
    char*  json;
    size_t len;
};

// Sends what `q` holds, oldest first (Q: bool pop(TxItem*), bool push_front(const TxItem&)). True when the queue is
// empty and every send worked; false at the first failed send, after putting that item back (`keep`) or freeing it
// and calling drop().
template <class Q, class Send, class Free, class Drop>
bool remote_txq_send(Q& q, bool keep, Send send, Free free_item, Drop drop) {
    TxItem tx{};
    while (q.pop(&tx)) {
        if (send(tx)) {
            free_item(tx);
            continue;
        }
        if (!(keep && q.push_front(tx))) {
            free_item(tx);
            drop();
        }
        return false;
    }
    return true;
}
