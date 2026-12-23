// components/tg_gw/include/tg_gw.h
// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>

// The longest Telegram bot token taken. Real ones are `<bot_id>:<35-char-secret>`, about 46 characters.
#define TG_TOKEN_MAX 80

#ifdef __cplusplus
extern "C" {
#endif

void tg_gw_init(void);

// All three return true when accepted (a send: queued), false when the input is invalid or the queue is full. The
// outcome of a send is only logged.
bool tg_gw_settoken(const char* token);
bool tg_gw_setchat(const char* chat_id_str);
bool tg_gw_send(const char* text,
                const char* chat_id_or_null,
                const char* parse_mode_or_null);

#ifdef __cplusplus
}
#endif
