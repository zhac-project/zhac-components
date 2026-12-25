# zhac-components

Shared ESP-IDF components of the ZHAC hub firmware, [zhac-wired-core]
(ESP32-S31, or ESP32-P4 with an ESP32-C6 radio). `ws_server`, `remote_client`,
`lua_engine` and `lua_cjson` came here, with their history, from the archived
two-chip repos (zhac-net-core, zhac-main-core) in November 2026.

[zhac-wired-core]: https://github.com/zhac-project/zhac-wired-core

Per-component `LICENSE` files and SPDX headers are authoritative.

## Component inventory

| Component | Purpose | License |
|-----------|---------|---------|
| `zap_common`    | Shared types — `ZclAttribute`, `ValType`, cluster IDs. Every other component depends on this. | Apache-2.0 |
| `metrics`       | X-macro metric registry — counters, timers, gauges. Portable. | Apache-2.0 |
| `event_bus`     | Lightweight publish/subscribe bus on FreeRTOS queues. | AGPL-3.0-or-later |
| `device_shadow` | NVS-backed attribute cache (string-keyed, debounce/throttle). | AGPL-3.0-or-later |
| `device_backend`| The radio behind the hub as a small table of functions; `esp_zigbee_backend` in the firmware is the one today. | AGPL-3.0-or-later |
| `zap_store`     | NVS key/value store used by shadow + rule store. | AGPL-3.0-or-later |
| `zigbee_mgr`    | Device pool, unhandled-frame log, identity parsing, configure queue, decoded value to shadow. No radio: the firmware's backend has it. | AGPL-3.0-or-later |
| `zhc_adapter`   | One-way bridge from the `embedded-zhc` library into firmware components. | AGPL-3.0-or-later |
| `ntp_cfg`       | The hub's time server: the configured host (NVS `sys_cfg/ntp_server`) or the public default, and starting or restarting SNTP with it. | AGPL-3.0-or-later |
| `device_cmd`    | The one device-command path (set attribute, rename, permit join, remove): pool snapshot under the lock, bool / integer / decimal / string to the converter, optimistic shadow mirror, one set of result words. Every transport calls it. | AGPL-3.0-or-later |
| `mqtt_gw`       | The MQTT client: publish queue, reconnect, broker and topic checks. | AGPL-3.0-or-later |
| `tg_gw`         | Telegram messages from rules and scripts, sent by the hub itself. | AGPL-3.0-or-later |
| `zap_tls`       | TLS checks shared by the outbound clients (CA bundle, dates, certificate pin). | AGPL-3.0-or-later |
| `simple_rules`, `rule_store`, `cron_parser` | Rules: parser and engine, storage, schedules. | AGPL-3.0-or-later |
| `ha_bridge`     | Home Assistant MQTT discovery: discovery configs from device exposes, per-attribute state topics, `…/set` commands. Pure builder host-tested. | AGPL-3.0-or-later |
| `ws_server`     | The web server's WebSocket endpoint: auth, per-client send queue, broadcast to authed clients. Host-tested. | AGPL-3.0-or-later |
| `remote_client` | The hub's outbound link to zhac-cloud: auth frame, reconnect backoff, the allow-list of commands the cloud may send. Host-tested. | AGPL-3.0-or-later |
| `lua_engine`    | Lua 5.5 scripting: sandbox, allocator caps, scheduler, `zhac.*` module, script store. Needs `georgik/lua` (declared in its `idf_component.yml`). Host-tested. | AGPL-3.0-or-later |
| `lua_cjson`     | Vendored openresty/lua-cjson 2.1.0.14 for Lua's `require "cjson"`. | MIT (vendored) |
| `arduinojson`   | Vendored MIT header-only JSON library — upstream bblanchon/ArduinoJson. | MIT (vendored) |

## Consuming these components

### Via ESP Component Manager (recommended)

In your firmware's `main/idf_component.yml`:

```yaml
dependencies:
  zap_common:
    git: "https://github.com/zhac-project/zhac-components.git"
    path: "components/zap_common"
    version: "^v2026051101"
  # ... repeat for each component you need
```

### Via local path

zhac-wired-core finds a sibling checkout by itself (`../zhac-components/components`);
`IDF_COMPONENT_OVERRIDE_PATH` points it anywhere else:

```sh
export IDF_COMPONENT_OVERRIDE_PATH=$PWD/../zhac-components/components
idf.py build
```

## Building / testing this repo standalone

Most components are ESP-IDF-flavoured and cannot be built on host. They
build as part of zhac-wired-core (`idf.py build` there), whose CI builds them
at the commit its `release-manifest.json` pins.

Most components have host tests, and this repo's CI runs all of them on every push.
All at once (what it needs is in the script's header), or one component's:

```sh
sh tools/host_tests.sh

cd components/zap_common/test/host
cmake -B build -S . && cmake --build build && ctest --test-dir build
```

## Licensing — mixed, per-file authoritative

- **zap_common / metrics** are Apache-2.0. They are portable utilities
  reused by `embedded-zhc` (also Apache) and should stay reusable
  outside ZHAC.
- **`arduinojson`** and **`lua_cjson`** keep their upstream **MIT**
  licenses — vendored copies of bblanchon/ArduinoJson and
  openresty/lua-cjson. See `components/arduinojson/LICENSE` and
  `components/lua_cjson/src/LICENSE`.
- **All other components** are AGPL-3.0-or-later. They are
  firmware-specific, tied to ZHAC's architecture.

Combining Apache-2.0 + MIT + AGPL-3.0 code in a single firmware build is
legal: the combined work is distributed under AGPL-3.0-or-later; the
Apache-2.0 / MIT parts remain under their own licenses when used in
isolation. `LICENSE` is the AGPL-3.0 text and `LICENSE-APACHE` the
Apache-2.0 text; `NOTICE` lists each component's license and the
third-party attribution.

## Versioning

Releases tagged `vYYYYMMDDVV` (date + two-digit revision). zhac-wired-core's
`release-manifest.json` pins the commit each firmware release builds against.

## Contributing

See `CONTRIBUTING.md`. All contributions require signing `CLA.md`.
