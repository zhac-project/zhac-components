// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
typedef struct { char version[32]; } esp_app_desc_t;
static inline const esp_app_desc_t* esp_app_get_description() { static const esp_app_desc_t d = {"test"}; return &d; }
