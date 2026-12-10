// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The scripts of the 6 MB-slot layout (SPIFFS at 0xC20000, 2 MB) are inside ota_1 on the 7 MB-slot one and still
// there after a browser-flasher reinstall, until the first network update. lua_script_cache copies them over.

// On the new table, not running from ota_1, and the copy not yet noted as done (NVS).
bool lua_script_migrate_pending();

// Copies the old *.lua files missing from `dst_dir` (the mounted new partition). Notes the copy as done once
// it went through every file, or found no file system there; a run cut off or with a failed file runs again
// next boot. The number copied now, or -1 when not applicable / out of memory.
int lua_script_migrate_old(const char* dst_dir);

// Takes the calling task off the task watchdog for its lifetime, if it was on it: a first mount may format
// the partition (176 sector erases) and copy scripts, longer than the 10 s watchdog of TaskLua.
class LuaWdtPause {
public:
    LuaWdtPause();
    ~LuaWdtPause();
    LuaWdtPause(const LuaWdtPause&) = delete;
    LuaWdtPause& operator=(const LuaWdtPause&) = delete;
private:
    bool resume_;
};
