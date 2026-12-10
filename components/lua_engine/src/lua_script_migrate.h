// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Copies the *.lua files of the 6 MB-slot layout's scripts partition (0xC20000, 2 MB; now inside ota_1) into
// `dst_dir`, the mounted new one. The number copied, or -1 when there is nothing to copy from (the old table, an
// app running from ota_1, no SPIFFS there). Called once, right after the new partition was formatted.
int lua_script_migrate_old(const char* dst_dir);
