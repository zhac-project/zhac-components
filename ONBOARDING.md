# ONBOARDING — zhac-components

For somebody (or an AI agent) new to this repo.

## What this is

The shared ESP-IDF components of the ZHAC hub firmware, [zhac-wired-core](https://github.com/zhac-project/zhac-wired-core).
The hub is one board: an ESP32-S31, or an ESP32-P4 with an ESP32-C6 radio. `README.md` lists the components with their
licenses.

```
Device ── Zigbee ──► esp_zigbee_backend ──► zhc_adapter ──► zigbee_mgr ──► device_shadow ──► event_bus
                     (zhac-wired-core)      (embedded-zhc)                                      │
                                                               rules, Lua, MQTT, WebSocket ◄────┘
```

A command goes the other way through one function, `device_cmd_set_attr()`, whichever transport it came from.

The device definitions are in the sibling repo `embedded-zhc`. `zhc_adapter` is the only component that includes it.

## Types whose size is pinned

`static_assert` holds them at the definition site: `ZclAttribute` and `ShadowAttr` (152 bytes), `ZapDevice` (522),
`RuleSlot` (536). `ShadowAttr`, `ZapDevice` and `RuleSlot` are stored in flash: a change of layout needs a new version
number and a migration in the same change (`NVS_SHADOW_VERSION` in `device_shadow.cpp`, `ZAP_STORE_SCHEMA_VERSION` in
`zap_store`).

## Conventions

- C++ without exceptions or RTTI on the target. `static_assert` on struct sizes.
- Queues that the log path or an interrupt can fill are bounded and drop when full.
- Never call `mqtt_gw_publish` from log output, and never log inside the publish path.
- No log lines per attribute on the decode path: log transitions.
- When two components would need each other, one registers a callback with the other (`zhac_adapter_register_shadow_hook`).

## Build and test

The firmware build and the host tests are in `CONTRIBUTING.md`. Host suites live in `components/<name>/test/host` (`metrics`
and `remote_client`: `test/`):

```sh
cd components/simple_rules/test/host
cmake -B build -S . && cmake --build build && ctest --test-dir build
```

## Where to read next

- A value's way from the radio to the page: `components/device_shadow/README.md`
- Rules: `components/simple_rules/README.md`; scripts: `components/lua_engine/README.md`
- The hub's API: `REST_API.md` and `WS_API.md` in [zhac-docs](https://github.com/zhac-project/zhac-docs)
