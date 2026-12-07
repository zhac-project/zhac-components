// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <cstdlib>
#define MALLOC_CAP_SPIRAM   0x0400
#define MALLOC_CAP_8BIT     0x0004
#define MALLOC_CAP_INTERNAL 0x0800
// Host-test switch: while true, every allocation that asks for PSRAM fails (out-of-memory paths).
inline bool g_stub_spiram_fail = false;
static inline bool stub_fails(unsigned caps) { return g_stub_spiram_fail && (caps & MALLOC_CAP_SPIRAM); }
static inline void* heap_caps_malloc(size_t s, unsigned caps) { return stub_fails(caps) ? nullptr : malloc(s); }
static inline void* heap_caps_calloc(size_t n, size_t s, unsigned caps) { return stub_fails(caps) ? nullptr : calloc(n, s); }
static inline void* heap_caps_realloc(void* p, size_t s, unsigned caps) { return stub_fails(caps) ? nullptr : realloc(p, s); }
static inline void  heap_caps_free(void* p) { free(p); }
