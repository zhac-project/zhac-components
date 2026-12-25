// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Characterization matrix for mqtt_gw.cpp's topic/config logic:
//
//   - root-topic module (public API):
//       mqtt_gw_set_root_topic  — clear / trailing-slash trim / truncate
//       mqtt_gw_get_root_topic  — "" → default "zhac"
//       mqtt_gw_format_topic    — "<root>/<suffix>" join, leading-'/' strip,
//                                 overflow (-1), null/empty-cap guards
//   - mqtt_gw_is_secure          — verified-TLS scheme gate (mqtts:// / wss://)
//   - mqtt_gw_publish            — F3-T19 routing: leading-'/' absolute,
//                                 already-root-prefixed pass-through, otherwise
//                                 prepend "<root>/", refused on overflow or an
//                                 invalid name; F23 QoS clamp to 0..2
#include "mqtt_gw_host.h"

// What the publish worker gets: "<qos> <topic>", or "refused".
static std::string published(const std::string& topic, int qos = 0) {
    const bool taken = mqtt_gw_publish(topic.c_str(), "1", 1, qos, false);
    const std::string got = take_queued();
    return taken && !got.empty() ? got : taken == !got.empty() ? "refused" : "taken without a message, or the reverse";
}

int main() {
    mqtt_gw_init();
    printf("test_mqtt_gw_matrix (root-topic / secure-gate / publish routing)\n");

    // ── A: get/set root topic ─────────────────────────────────────────────
    {
        // initial static state is "zhac" before any set
        CHECK(strcmp(mqtt_gw_get_root_topic(), "zhac") == 0, "default root is 'zhac'");
        mqtt_gw_set_root_topic("home");
        CHECK(strcmp(mqtt_gw_get_root_topic(), "home") == 0, "set simple root");
        mqtt_gw_set_root_topic("home/zhac-kitchen");
        CHECK(strcmp(mqtt_gw_get_root_topic(), "home/zhac-kitchen") == 0,
              "set hierarchical root (two controllers coexist)");
        // trailing slash trimmed (exactly one)
        mqtt_gw_set_root_topic("home/");
        CHECK(strcmp(mqtt_gw_get_root_topic(), "home") == 0, "trim trailing slash");
        mqtt_gw_set_root_topic("a/b//");
        CHECK(strcmp(mqtt_gw_get_root_topic(), "a/b/") == 0,
              "trim only ONE trailing slash (a/b// -> a/b/)");
        // null / empty clear the field → get falls back to "zhac"
        mqtt_gw_set_root_topic(nullptr);
        CHECK(strcmp(mqtt_gw_get_root_topic(), "zhac") == 0, "null clears -> default");
        mqtt_gw_set_root_topic("x");
        mqtt_gw_set_root_topic("");
        CHECK(strcmp(mqtt_gw_get_root_topic(), "zhac") == 0, "empty clears -> default");
        // over-long root truncated to 31 chars (buffer is 32)
        char longr[40]; memset(longr, 'a', 39); longr[39] = '\0';
        mqtt_gw_set_root_topic(longr);
        CHECK((int)strlen(mqtt_gw_get_root_topic()) == 31, "over-long root truncated to 31");
    }

    // ── B: format_topic ───────────────────────────────────────────────────
    {
        mqtt_gw_set_root_topic("zhac");   // reset to a known root for this block
        char buf[200];
        CHECK(mqtt_gw_format_topic(buf, sizeof(buf), "log/info") == 13 &&
              strcmp(buf, "zhac/log/info") == 0, "join root + suffix");
        // leading '/' on suffix stripped (exactly one) → no `zhac//log`
        CHECK(mqtt_gw_format_topic(buf, sizeof(buf), "/log/info") == 13 &&
              strcmp(buf, "zhac/log/info") == 0, "strip one leading '/' of suffix");
        // two leading slashes → only one stripped → double slash survives
        CHECK(mqtt_gw_format_topic(buf, sizeof(buf), "//x") == 7 &&
              strcmp(buf, "zhac//x") == 0, "only one leading '/' stripped (//x)");
        // empty / null suffix → "<root>/"
        CHECK(mqtt_gw_format_topic(buf, sizeof(buf), "") == 5 &&
              strcmp(buf, "zhac/") == 0, "empty suffix -> '<root>/'");
        CHECK(mqtt_gw_format_topic(buf, sizeof(buf), nullptr) == 5 &&
              strcmp(buf, "zhac/") == 0, "null suffix -> '<root>/'");
        // custom root honored
        mqtt_gw_set_root_topic("home");
        CHECK(mqtt_gw_format_topic(buf, sizeof(buf), "a") == 6 &&
              strcmp(buf, "home/a") == 0, "custom root honored");
        mqtt_gw_set_root_topic("zhac");
        // guards
        CHECK(mqtt_gw_format_topic(nullptr, 10, "x") == -1, "null out -> -1");
        CHECK(mqtt_gw_format_topic(buf, 0, "x") == -1, "cap 0 -> -1");
        // overflow: "zhac/x" needs 6 chars + NUL. cap==7 fits, cap==6 does not.
        CHECK(mqtt_gw_format_topic(buf, 7, "x") == 6, "exact-fit cap (7 for 'zhac/x')");
        CHECK(mqtt_gw_format_topic(buf, 6, "x") == -1, "off-by-one overflow -> -1");
        CHECK(mqtt_gw_format_topic(buf, 5, "log") == -1, "overflow -> -1");
    }

    // ── C: is_secure (verified-TLS scheme gate, F45) ──────────────────────
    {
        CHECK(!mqtt_gw_is_secure(), "empty url -> not secure");
        mqtt_gw_set_broker_url("mqtt://host:1883");
        CHECK(!mqtt_gw_is_secure(), "mqtt:// -> not secure");
        mqtt_gw_set_broker_url("ws://host/mqtt");
        CHECK(!mqtt_gw_is_secure(), "ws:// -> not secure");
        mqtt_gw_set_broker_url("mqtts://host:8883");
        CHECK(mqtt_gw_is_secure(), "mqtts:// -> secure");
        mqtt_gw_set_broker_url("wss://host/mqtt");
        CHECK(mqtt_gw_is_secure(), "wss:// -> secure");
        // near-miss schemes must NOT pass the gate
        mqtt_gw_set_broker_url("mqtts:/host");
        CHECK(!mqtt_gw_is_secure(), "single-slash 'mqtts:/' -> not secure");
        mqtt_gw_set_broker_url("MQTTS://host");
        CHECK(!mqtt_gw_is_secure(), "scheme match is case-sensitive");
    }

    // ── D: publish topic-prefixing / routing (F3-T19) ─────────────────────
    {
        mqtt_gw_set_root_topic("zhac");
        CHECK(published("foo/bar") == "0 zhac/foo/bar", "prepend root when unprefixed");
        CHECK(published("/abs/topic") == "0 abs/topic", "leading '/' absolute (no root)");
        CHECK(published("zhac/already") == "0 zhac/already", "already-prefixed pass-through");
        CHECK(published("zhacfoo") == "0 zhac/zhacfoo", "root substring w/o '/' -> prepend");
        CHECK(published("zhac") == "0 zhac/zhac", "topic == root exactly -> prepend");
        mqtt_gw_set_root_topic("home");
        CHECK(published("/x/y") == "0 x/y", "absolute ignores configured root");
        mqtt_gw_set_root_topic("");
        CHECK(published("foo") == "0 foo", "empty root -> bare topic (no prefix)");
        mqtt_gw_set_root_topic("zhac");
        // "zhac/" (5) + 154 = 159 is the longest topic that goes out.
        CHECK(published(std::string(154, 'a')) == "0 zhac/" + std::string(154, 'a'),
              "154-char topic prefixes to 159 (boundary accept)");
        CHECK(published(std::string(155, 'a')) == "refused", "155-char topic overflows -> refused, not sent bare");
    }

    // ── E: a topic no broker takes is refused ─────────────────────────────
    {
        CHECK(published("zhac/+/x") == "refused", "'+' in a prefixed topic");
        CHECK(published("foo#") == "refused", "'#' in an unprefixed one");
        CHECK(published("/") == "refused", "'/' alone leaves no topic");
    }

    // ── F: F23 QoS clamp to 0..2 ──────────────────────────────────────────
    {
        CHECK(published("q", -5) == "0 zhac/q", "qos -5 -> 0");
        CHECK(published("q", 1) == "1 zhac/q", "qos 1 -> 1");
        CHECK(published("q", 2) == "2 zhac/q", "qos 2 -> 2");
        CHECK(published("q", 3) == "2 zhac/q", "qos 3 -> 2 (clamped)");
        CHECK(published("q", 100) == "2 zhac/q", "qos 100 -> 2 (clamped)");
    }

    // ── G: room in the queue, and no client ───────────────────────────────
    {
        for (int i = 0; i < MQTT_PUBQ_DEPTH; i++) mqtt_gw_publish("fill", "1", 1, 0, false);
        CHECK(!mqtt_gw_publish("one/more", "1", 1, 0, false), "a full queue refuses");
        for (int i = 0; i < MQTT_PUBQ_DEPTH; i++) take_queued();
        mqtt_gw_stop();
        CHECK(published("foo") == "refused", "switched off: refused");
    }

    printf("%s (%d failure%s)\n",
           s_failures ? "FAILED" : "PASS",
           s_failures, s_failures == 1 ? "" : "s");
    return s_failures ? 1 : 0;
}
