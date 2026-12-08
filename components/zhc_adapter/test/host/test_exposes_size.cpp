// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Every definition in the hub's merged registry (merge_registries, cut out of zhc_adapter.cpp at build time) through
// the real exposes writer and zhac_adapter_exposes_json (round 2026-12-07 C4): a device's exposes reach the device
// page, MQTT, Home Assistant and the alarm whole, whatever their size; none is cut or dropped. Prints the largest.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "zhc_adapter.h"
#include "definitions/_generic/_shared.hpp"
#include "definitions/tuya/_shared.hpp"
#include "zhc/runtime/definition.hpp"
#include "zhc/runtime/expose_range.hpp"

#define EXT_RAM_BSS_ATTR
#define MALLOC_CAP_SPIRAM (1u << 10)
template <class... A> static void log_sink(const char*, A&&...) {}
#define ESP_LOGW(tag, ...) log_sink(tag, __VA_ARGS__)
static const char* TAG = "zhc_adapter";

// PSRAM: the heap here; what the helper keeps is checked below.
static std::size_t g_last_size = 0;
static void* heap_caps_malloc(std::size_t n, unsigned caps) {
    g_last_size = caps == MALLOC_CAP_SPIRAM ? n : 0;
    return std::malloc(n);
}
static void* heap_caps_realloc(void* p, std::size_t n, unsigned caps) {
    g_last_size = caps == MALLOC_CAP_SPIRAM ? n : 0;
    return std::realloc(p, n);
}
static void heap_caps_free(void* p) { std::free(p); }

// The lookups: the definition under test, no supplement, no hub-local device.
static zhac_local_exposes_fn s_local_exposes = nullptr;
static const zhc::PreparedDefinition* g_def = nullptr;
static const zhc::PreparedDefinition* resolve_definition(uint64_t, const char*, const char*) { return g_def; }
static const zhc::PreparedDefinition* resolve_supplement(uint64_t, const char*, const char*,
                                                         const zhc::PreparedDefinition*) { return nullptr; }

#include "adapter_registry.inc"

static int g_fail = 0;
static void expect(const char* what, bool ok) {
    if (!ok) std::printf("FAIL %s\n", what);
    if (!ok) g_fail++;
}

// `def`'s exposes through the helper, which must give the writer's own whole output; the length of that.
static std::vector<char> g_big(1u << 20);
static std::size_t through_helper(const zhc::PreparedDefinition* def, const char* name) {
    g_def = def;
    const std::size_t want = zhac_adapter_build_exposes_json(0, "m", "v", g_big.data(), g_big.size());
    std::size_t len = 1;
    char* json = zhac_adapter_exposes_json(0, "m", "v", &len);
    const bool whole = json && want && len == want && std::memcmp(json, g_big.data(), want) == 0 && json[len] == '\0';
    if (!whole) std::printf("FAIL %s: exposes %zu B, the helper gave %s (%zu B)\n", name, want, json ? "a different list" : "none", len);
    if (!whole) g_fail++;
    else expect("the helper keeps a PSRAM buffer the size of the list", g_last_size == len + 1);
    std::free(json);
    return want;
}

// The longest enum value `def` exposes (its datapoint map's rows too): what a rule's zigbee.set may have to send.
static std::size_t longest_enum_value(const zhc::PreparedDefinition* def) {
    std::unique_ptr<zhc::Expose[]> synth;
    std::unique_ptr<const char*[]> labels;
    const std::size_t synth_n = def->exposes && def->exposes_count ? 0 : synth_tuya_exposes(def, synth, labels);
    std::size_t m = 0;
    auto scan = [&](const zhc::Expose* e, std::size_t n) {
        for (std::size_t i = 0; e && i < n; i++)
            for (std::uint8_t j = 0; e[i].enum_values && j < e[i].enum_count; j++)
                if (e[i].enum_values[j]) m = std::max(m, std::strlen(e[i].enum_values[j]));
    };
    scan(def->exposes, def->exposes_count);
    scan(synth.get(), synth_n);
    return m;
}

int main() {
    merge_registries();
    expect("the merged registry holds every definition (kMaxRegistry not reached)",
           g_merged_count > 5000 && g_merged_count < kMaxRegistry);

    struct Size { std::size_t n; const zhc::PreparedDefinition* def; };
    std::vector<Size> sizes;
    std::size_t over_2048 = 0, enum_max = 0;
    const zhc::PreparedDefinition* enum_def = nullptr;
    for (std::size_t i = 0; i < g_merged_count; i++) {
        const zhc::PreparedDefinition* d = g_merged[i];
        char name[96];
        std::snprintf(name, sizeof(name), "%s / %s", d->vendor ? d->vendor : "?", d->model ? d->model : "?");
        const std::size_t n = through_helper(d, name);
        if (n >= 2048) over_2048++;   // the callers' old 2048-byte buffers held 2047 and the NUL
        sizes.push_back({n, d});
        if (const std::size_t e = longest_enum_value(d); e > enum_max) { enum_max = e; enum_def = d; }
    }
    std::printf("longest enum value: %zu characters (%s / %s); a rule's zigbee.set value takes %u\n", enum_max,
                enum_def && enum_def->vendor ? enum_def->vendor : "?", enum_def && enum_def->model ? enum_def->model : "?",
                static_cast<unsigned>(ATTR_STR_MAX - 1));
    expect("every enum value fits a rule's zigbee.set value (ATTR_STR_MAX - 1)", enum_max <= ATTR_STR_MAX - 1u);
    std::sort(sizes.begin(), sizes.end(), [](const Size& a, const Size& b) { return a.n > b.n; });
    std::printf("%zu definitions; %zu with exposes over 2047 B (dropped whole by the old 2048-byte buffers)\n",
                g_merged_count, over_2048);
    for (std::size_t i = 0; i < 10 && i < sizes.size(); i++)
        std::printf("  %6zu B  %s / %s\n", sizes[i].n, sizes[i].def->vendor ? sizes[i].def->vendor : "?",
                    sizes[i].def->model ? sizes[i].def->model : "?");
    expect("the largest real list stays far below the safety limit", !sizes.empty() && sizes[0].n * 4 < ZHAC_EXPOSES_JSON_MAX);

    // A synthetic list over 2 KB (60-value enums, the size this round's per-channel keys reach) comes out whole.
    static const char* kValues[60];
    static char labels[60][24];
    for (int i = 0; i < 60; i++) {
        std::snprintf(labels[i], sizeof(labels[i]), "button_%d_double_press", i);
        kValues[i] = labels[i];
    }
    static const zhc::Expose kBig[] = {
        {"action", zhc::ExposeType::Enum, zhc::Access::State, nullptr, nullptr, kValues, 60},
        {"action_2", zhc::ExposeType::Enum, zhc::Access::State, nullptr, nullptr, kValues, 60},
    };
    zhc::PreparedDefinition big{};
    big.model = "BIG";
    big.vendor = "Test";
    big.exposes = kBig;
    big.exposes_count = 2;
    const std::size_t n = through_helper(&big, "synthetic 60-value enums");
    expect("a list over 2 KB comes out whole", n > 2048);

    // Past the safety limit: none, never a cut list.
    static char long_label[1200];
    std::memset(long_label, 'x', sizeof(long_label) - 1);
    static const char* kLong[60];
    for (auto& v : kLong) v = long_label;
    static const zhc::Expose kHuge[] = {{"action", zhc::ExposeType::Enum, zhc::Access::State, nullptr, nullptr, kLong, 60}};
    big.exposes = kHuge;
    big.exposes_count = 1;
    g_def = &big;
    std::size_t len = 1;
    char* json = zhac_adapter_exposes_json(0, "m", "v", &len);
    expect("a list past ZHAC_EXPOSES_JSON_MAX gives none, length 0", !json && len == 0);
    std::free(json);

    std::printf("%s\n", g_fail ? "FAILED" : "all passed");
    return g_fail ? 1 : 0;
}
