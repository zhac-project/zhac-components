// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include "zap_common.h"
#include "rule_store.h"
#include "event_bus.h"
#include "zcl_attribute.h"
#include "expr_eval.h"
#include <cstdint>
#include <stdbool.h>

// ── In-memory IR ──────────────────────────────────────────────────────────

enum class CondOp : uint8_t { ANY, EQ, NEQ, GT, LT, GTE, LTE };

struct RuleTrigger {
    TriggerType type;
    uint64_t    ieee;            // 0 = unresolved / any
    // DEVICE_ATTR: semantic attribute name (e.g. "action", "state"). For
    // non-attr triggers (EVENT/CRON/TIMER/MQTT) this doubles as the
    // event name, cron expression, timer index string, or MQTT topic.
    char        attr_key[ATTR_KEY_MAX];
    // Non-attr trigger key: cron expression, event name, timer index or MQTT
    // topic. 64 = MqttMsgEvent::topic, so any topic the bus can deliver can be
    // matched (it was 20, which capped Mqtt# topics at 19 characters and broke
    // every <root>/... topic). ParsedRule lives in PSRAM; see the size assert.
    char        key[64];
    CondOp      op;
    // DEVICE_ATTR comparison value (parsed at DSL time):
    //   match_val_type == VAL_INT/BOOL: int_val holds the parsed number
    //                                    (raw, or ×100 when lit_x100).
    //   match_val_type == VAL_STR:       str_val holds the literal string;
    //                                    only EQ/NEQ operators are meaningful.
    uint8_t     match_val_type;  // ValType
    // The number had a decimal point (`>25.5`): it is in real units and int_val
    // holds it ×100, the scale of a VAL_FLOAT reading; the matcher lifts an
    // INT/BOOL reading ×100 to meet it. Without one (`>2500`) it is compared
    // raw, as it always was. Fills padding: sizeof(RuleTrigger) is unchanged.
    bool        lit_x100;
    int32_t     int_val;         // parsed int value
    // Parsed string value (STR type): a literal up to ATTR_STR_MAX - 1, the
    // longest the shadow stores. (A `value[20]` copy of the literal text sat
    // here, never read; dropped in round 2026-12-07 C4.)
    char        str_val[ATTR_STR_MAX];
    // Friendly name before resolution; empty if ieee literal. As wide as the
    // name it is compared with -- it was 20, so any device named with 20-29
    // characters could never be matched and its rules stayed inert.
    char        device_name[sizeof(ZapDevice::friendly_name)];
};

enum class ActionType : uint8_t {
    ZIGBEE_SET    = 1,
    PUBLISH       = 2,
    EVENT         = 3,
    TIMER         = 4,
    LOG           = 5,
    SCRIPT        = 6,   // DO script.run "<script_name>"
    ZIGBEE_TOGGLE = 7,   // DO zigbee.toggle "<device>" <key>
    GPIO_SET      = 8,   // DO gpio.set <pin> on|off|...      (hub pins, through the IO hooks)
    GPIO_TOGGLE   = 9,   // DO gpio.toggle <pin>
    PWM_SET       = 10,  // DO pwm.set <pin> <0-100>
    STRIP_SET     = 11,  // DO strip.set <pin> <#RRGGBB> [<0-100>]   (through the IO hooks, op STRIP)
    STRIP_OFF     = 12,  // DO strip.off <pin>
    SOUND_PLAY    = 13,  // DO sound.play <name> [<0-100>] [loop]    (through the sound hooks)
    SOUND_STOP    = 14,  // DO sound.stop [<name>]
};

// Hub pins (gpio.set / gpio.toggle / pwm.set). The firmware owns them; these
// hooks keep simple_rules free of any GPIO code. `pin` is the token as written
// (a configured name or a GPIO number). `check` runs when a rule is saved or
// checked: false refuses the rule with `err` as the reason. A reload skips it, so a
// pin renamed or removed later fails at fire time instead of unloading the rule.
// `run` runs at fire time with the resolved value ("on", "1", "42.5"; "" for
// TOGGLE): false is an action error. Either may be null.
// STRIP (strip.set / strip.off): `run` gets "#RRGGBB" or "#RRGGBB <0-100>", the
// each token as typed, joined by one space (strip.set), or "#000000" (strip.off).
enum class SimpleRulesIoOp : uint8_t { SET, TOGGLE, PWM, STRIP };
typedef bool (*simple_rules_io_check_t)(SimpleRulesIoOp op, const char* pin, char* err, size_t cap);
typedef bool (*simple_rules_io_run_t)(SimpleRulesIoOp op, const char* pin, const char* value);
void simple_rules_set_io_hooks(simple_rules_io_check_t check, simple_rules_io_run_t run);

// Hub sounds (sound.play / sound.stop), same split as the pins. `check` runs when a rule is
// saved or checked: false refuses it with `err` (up to cap bytes, kept whole in
// dsl_last_error()) as the reason; `name` is "" for a bare sound.stop. A reload skips it, so
// a sound removed later fails at fire time. `run` runs at fire time: `play` false = stop,
// `volume` -1 = the default; false is an action error. Either may be null.
typedef bool (*simple_rules_sound_check_t)(const char* name, bool loop, char* err, size_t cap);
typedef bool (*simple_rules_sound_run_t)(bool play, const char* name, int volume, bool loop);
void simple_rules_set_sound_hooks(simple_rules_sound_check_t check, simple_rules_sound_run_t run);

// Payload handed to the script hook when an ActionType::SCRIPT action
// fires. Stringified `value` is always present; the raw fields below it
// are populated from the originating Event and let a script handler
// reconstruct the full trigger context. Fields default to 0 / empty
// string for non-DEVICE_ATTR triggers (BOOT, TIMER, MQTT, EVENT).
struct SimpleRulesScriptEvent {
    const char* key;       // attr name, or "" for non-attr triggers
    const char* value;     // stringified trigger value (same as legacy event_val)
    uint64_t    ieee;      // source device IEEE, 0 when not device-triggered
    uint16_t    cluster;   // ZCL cluster id, 0 for non-attr triggers
    uint16_t    attr_id;   // ZCL attribute id, 0 for non-attr triggers
    uint8_t     val_type;  // ValType enum
    int32_t     int_val;   // raw int (VAL_INT/BOOL)
    const char* str_val;   // raw string (VAL_STR), or empty
};

// Callback invoked by the rule engine when an ActionType::SCRIPT action
// fires. Registered at lua_engine init so simple_rules stays free of a
// scripting-engine dependency. `name` is NUL-terminated.
typedef void (*simple_rules_script_hook_t)(const char* name,
                                            const SimpleRulesScriptEvent& ev);
void simple_rules_set_script_hook(simple_rules_script_hook_t hook);

struct RuleAction {
    ActionType type;
    char       arg0[32];  // device ref / topic / event name / message
    char       arg1[ATTR_KEY_MAX];  // attr key (any z2m key) / payload / timer index
    // attr value: any z2m enum / string the shadow can store (ATTR_STR_MAX - 1;
    // it was 19, under many option and preset names). Longer: "value too long".
    char       arg2[ATTR_STR_MAX];
    // Tier-2 value expression (extra/docs/2026-07-08-simple-rules-expr-tier2-plan.md):
    // when the VALUE argument of zigbee.set / publish uses %value% beyond the
    // bare passthrough, it is compiled ONCE here at parse time and evaluated
    // per fire. ParsedRule is transient (rebuilt from RuleSlot.src on load and
    // heap-allocated in PSRAM), so this costs no NVS and no internal DRAM.
    bool       has_expr;
    ExprProg   expr;
};

// Trigger memory of a device-attribute trigger. Such a trigger fires on a
// change: a comparison when it goes from not holding to holding, a bare
// `#attr` when the value differs from the last one. RAM only: seeded from the
// device shadow whenever the rule is (re)loaded, so a reboot, an edit or a
// rename never re-fires it. Unused for momentary attributes (action, click,
// event, scene, notificationComplete), the bare `ON <device>` wildcard and non-device triggers,
// which fire on every event.
struct RuleEdge {
    bool    known;                 // a value was seen (reported or seeded)
    bool    matched;               // the comparison held for it
    uint8_t val_type;              // that value (ValType) ...
    int32_t int_val;
    char    str_val[ATTR_STR_MAX];
};

// Why a rule last did not run, or ran with a failing action. RATE_LIMITED: held
// for the rest of the minute after its run cap (simple_rules.cpp, review LU-03).
enum class RuleSkip : uint8_t { NONE, UNCHANGED, CONDITION_FALSE, ACTION_ERROR, RATE_LIMITED };

// Run counters, RAM only: reset on reboot, kept across edits and reloads.
struct RuleStat {
    uint32_t runs;         // since boot, "Run now" included; 0 = never ran
    uint32_t fired_mono;   // monotonic seconds of the last run
    RuleSkip skip;
    uint8_t  skip_action;  // ACTION_ERROR: index of the failing action
    uint16_t minute_runs;  // automatic runs since minute_mono (the run cap)
    uint32_t minute_mono;  // monotonic seconds the current minute began
};

struct ParsedRule {
    uint16_t    rule_id;
    bool        enabled;
    RuleTrigger trigger;
    RuleAction  actions[4];
    uint8_t     action_count;
    char        name[sizeof(RuleSlot::name)];   // for the "fired" log line
    RuleEdge    edge;
    RuleStat    stat;
};

// Parse result
enum class ParseResult : uint8_t {
    OK = 0,
    ERR_NO_ON,
    ERR_NO_DO,
    ERR_NO_ENDON,
    ERR_BAD_TRIGGER,
    ERR_BAD_ACTION,
    ERR_TOO_MANY_ACTIONS,
    // P2-T18 def 4 (FINDINGS §7): action section overrun the parse buffer.
    // Previously the buffer was silently clamped to 499 bytes, so a long
    // rule parsed a different (truncated) action set than the one stored —
    // now an explicit error instead of a clamp.
    ERR_ACTION_TOO_LONG,
};

// ── Matcher (also used in tests) ─────────────────────────────────────────
// Returns true if rule's trigger matches the event.
// event_val is filled with the string representation of the event value.
bool simple_rules_match(const ParsedRule& rule, const Event& ev,
                        char* event_val, size_t val_size);

// ── DSL Parser API (internal, also used in tests) ─────────────────────────
// Parse one DSL rule string into a ParsedRule. Does NOT resolve friendly names.
// Returns ParseResult::OK on success; rule is filled in.
ParseResult dsl_parse(const char* dsl, uint16_t rule_id, ParsedRule* out);

// The rest of what a save refuses: a schedule the cron task cannot read, a timer outside 1-8 or a time that
// is not digits, text after ENDON, words behind an action's last argument. dsl_parse takes all of them, so
// that a rule an older build stored still loads at boot. Call it right after dsl_parse returned OK for the
// same text. False: the reason is in dsl_last_error().
bool dsl_check_new(const char* dsl, const ParsedRule& r);

// Last human-readable parse error (set by dsl_parse on failure). Empty
// string when the last call succeeded or no call has been made yet. At most 191
// characters: a hook's refusal (up to 191) is kept whole.
// Used by HAP RULE_* handlers to propagate specific errors to the UI.
const char* dsl_last_error();

// Overwrite the last-error string from outside the parser, so non-parse
// add/update failures (rule cache full, oversize DSL) reach the UI via the
// same RULE_EXEC_RESULT err field the HAP handlers already read. Pass
// nullptr to clear. Caller must serialise (simple_rules holds its mutex).
void dsl_set_last_error(const char* msg);

// The parser's half of simple_rules_set_io_hooks (the pin check at parse time).
void dsl_set_io_check(simple_rules_io_check_t check);
// ... and of simple_rules_set_sound_hooks (the sound check at parse time).
void dsl_set_sound_check(simple_rules_sound_check_t check);

// Resolve friendly names → IEEE for all DEVICE_ATTR triggers.
// Call after device pool is populated. Sets trigger.ieee; leaves 0 if not found.
void simple_rules_resolve_names(ParsedRule* rules, uint16_t count);

// ── Public API ────────────────────────────────────────────────────────────
// false: an event subscription or the cron task did not start (logged), so some rules will not run; the firmware
// shows it on its status page and fails the post-update health check with it (review 2026-12-16 R13).
bool     simple_rules_init();
void     simple_rules_reload();

// Add, update, delete and enable wait for the flash write, 2 s at most (call
// them with no lock the event pump needs). False: the reason is in
// dsl_last_error(). If the reason is that flash did not take it, a new rule is
// gone again, while any other change stays in effect until a restart and the
// hub goes on trying to save it.

// `name` is an optional friendly label ≤ 23 chars; pass nullptr or "" to
// leave blank. Stored verbatim in the slot; never used by parsing.
// `enabled` false stores and caches the rule Off in the same step: a create
// followed by a disable left it live in between (review 2026-10-28 R-08).
bool     simple_rules_add(const char* name, const char* dsl,
                           uint16_t* out_rule_id, bool enabled = true);
bool     simple_rules_update(uint16_t rule_id,
                              const char* name, const char* dsl);

// rule.check (spec 2026-10-05 §3.3): parses `dsl` as a save would -- the 499-byte limit first, then the
// parser -- and stores nothing (no RULE_CHANGED). False with the reason in `err`: the parser's own words,
// or a name for the structural errors it leaves unnamed. Takes the rules mutex: the parser's last-error
// text is shared state.
bool     simple_rules_check(const char* dsl, char* err, size_t cap);

bool     simple_rules_delete(uint16_t rule_id);
bool     simple_rules_enable(uint16_t rule_id, bool enabled);

uint16_t simple_rules_list(RuleSlot* out, uint16_t max_count);

// ── Rule status (RAM only, reset on reboot) ───────────────────────────────
// Deliberately NOT part of the rule objects (RuleSlot, rule.list, the rule.*
// pushes): the cloud mirrors those and diffs them, so a volatile counter
// there would churn every sync. Callers expose it through a separate command.
struct SimpleRuleStatus {
    uint16_t rule_id;
    uint32_t runs;          // since boot, 0 = never ran
    uint32_t last_fired;    // epoch s when the clock is set, else s since boot
    uint32_t ago_s;         // s since the last run (valid when runs > 0)
    char     last_skip[32]; // "", "unchanged", "condition_false", "action_error:<verb>", "rate_limited"
};
// Fills one entry per active (cached) rule. Returns the number written.
uint16_t simple_rules_status(SimpleRuleStatus* out, uint16_t max_count);

// "Run now": runs the rule's actions immediately, ignoring its trigger and
// whether it is enabled, and leaves its trigger memory alone. %value% is the
// trigger attribute's current shadow value when there is one, else empty.
// Counts as a run. False when the rule is not active.
bool simple_rules_run_now(uint16_t rule_id);

// ── Rule error callback ───────────────────────────────────────────────────
// Called when a stored rule DSL fails to parse during reload (e.g. after
// firmware update changes the DSL grammar). Safe to call from any context.
typedef void (*rules_error_cb_t)(uint16_t rule_id, const char* err_msg);
void simple_rules_set_error_cb(rules_error_cb_t cb);
