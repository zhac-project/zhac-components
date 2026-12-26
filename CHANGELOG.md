# Changelog

All notable changes to `zhac-components` are documented in this file. The
format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/);
versions follow the platform-wide `vYYYYMMDDVV` scheme; zhac-wired-core's
`release-manifest.json` pins the commit each firmware release uses.

## [Unreleased]

### Changed

- **rule_store: the rules can live on the firmware's large NVS partition.** `rule_store_init(data_part, settled)` moves
  them there from `nvs` (64 KB, shared with every setting) once and whole, and only when no older firmware can come back
  by itself; `rule_store_move(added)` asks a running hub to do it. A power cut at any point leaves one complete store.
  Rules that an older firmware, installed by hand, made on `nvs` after the move join the others once the update back is
  settled; `added` is then called, for the caller to load them.

### Added

- **simple_rules: a list of 36 rule texts at the edges of the language** (`test/host/hub-rule-lines.txt`), each with the
  verdict a save must give it. Other programs that check rules can test against the same file.
- **CI: every component's host tests run on each push** (`.github/workflows/ci.yml`), and locally with `tools/host_tests.sh`.
  Until now only zhac-wired-core's CI ran them, at the commit it pins.
- **The hub says when it drops a stored value.** `device_shadow_remove_attr()` publishes the new event
  `ATTR_REMOVED` (`event_bus`, type 15, a `ZclAttrEvent` with only `ieee` and `key` set), once for each key it really
  removed. Until now a value that went (a deleted alarm profile, a renamed pin, a raw `dp_<n>` the definition has
  learnt) stayed on every open page until a reload. zhac-wired-core pushes it as `attr.removed {ieee, key}`, which the
  remote link may pass on (`remote_allow`).
- **zhc_adapter: `zhac_adapter_key_known()`**, whether a value the hub holds can still come from the device: named by
  its definition's list, its supplement's or its datapoint map (with a channel's label too), a raw `dp_<n>`, a lamp's
  `color_*`, or one of a few that lists leave out: what sensors send beside them (`tamper`, `battery_low`, `voltage`,
  `contact`, `alarm_1`, …), what Aqara sensors measure (`temperature`, `humidity`, `pressure`, `illuminance`), what a
  write reads back (`alarm_settings_raw` of a Moes ZM7LT3) and the hub's own `no_occupancy_since`. True when in doubt: no
  definition, or one with neither a list nor a map. Re-interview uses it to forget only what a definition gave up
  (`state` on a Moes BHT-002, now `system_mode`).
- **zhc_adapter: `zhac_adapter_support()`, how well the hub understands a device.** From a copy of the device's
  record it gives a support level (unknown, definition, generic complete, generic partial, none) and the static
  gaps behind it: input clusters the generic fallback does not map, manufacturer-specific clusters, output
  clusters (the commands a remote sends), and data the fallback's pool cannot take (a second gang, a fifth
  endpoint). A device with a registry definition has no static gap. It is worked out when asked and never
  stored, so nothing in the device record changes. The Green Power endpoint and the housekeeping clusters are
  not gaps. Also `zhac_support_name`, `zhac_gap_reason_name` and `zhac_adapter_raw_dp_id` ("dp_<n>" shadow keys).
- **zhc_adapter: the generic fallback's mapped clusters are one table**, which the synth builds from and the
  support check reads (`zhc_fallback::maps_cluster`), so the two cannot disagree.
- **zap_common: `zcl_cluster_is_housekeeping_in` / `_out`**, the ZCL plumbing every device carries (Basic, Identify,
  Groups, Scenes, Time, OTA, Poll Control, Green Power, Diagnostics, Touchlink), in one place.
- **zigbee_mgr: a log of unhandled frames per device, and `zb_diag_frame_id()`.** Every frame no converter took still
  goes to the hub-wide list; it now also goes to a log of its own device (`zb_diag_device_snapshot`): the first 8
  kinds of frame (cluster, attribute or command id, manufacturer code) with a count each, in RAM only (about 22 KB of
  PSRAM), kept by IEEE so a reused slot never shows another device's frames, and dropped when the device is removed
  (`zb_diag_forget`, called by `device_cmd_remove`). The log keeps only what the device itself sends: global Report
  Attributes and cluster-specific commands. Every other global command is left out (a Read Attributes, Default,
  Configure Reporting or Write response answers something the hub asked), and so is anything on a housekeeping
  cluster and the Tuya MCU housekeeping commands 0x11, 0x24 and 0x25 on cluster 0xEF00 (the hub answers or handles
  them itself), so the interview's own reads and replies do not fill the 8 entries.
  `zb_diag_frame_id()` is the one parse of a raw frame's header and first id; it never reads past the frame.

Not tested on hardware yet.

### Changed

- **metrics: the hub serves the internal counters at `GET /metrics`** (zhac-wired-core). `CONFIG_METRICS_ENABLED=n`
  (menuconfig → Component config → Metrics engine) leaves the engine and the address out of a build. The counters of
  the two-chip hub (`hap_*`, `znp_*`) are gone. The Info page and "Stream metrics to MQTT" use other numbers and do not
  change.
- **ws_server: room for 72 routes** (`WS_SERVER_MAX_URI_HANDLERS`, was 64 and full).
- **mqtt_gw: `mqtt_gw_connections()`; a full queue drops before copying** (review 2026-12-16 R18): a count of
  connections since boot (a caller sees each reconnect), and `mqtt_gw_publish` checks the queue's room before it
  allocates and copies the message.

- **mqtt_gw / ntp_cfg: settings checked before they apply** (review 2026-12-16 R19): `mqtt_gw_cfg_check` (broker
  URL, root topic without `+`/`#`, client id: printable ASCII and short enough; a pin of 64 hex digits or ""),
  `mqtt_gw_cfg_apply` returns false when NVS did not keep a value (was silent), `ntp_cfg_server_ok`.

- **ws_server: broadcasts through a queue and one sender task** (review 2026-12-16 R16): `ws_server_broadcast`
  wrote every socket on the caller's task, up to 3 s per send to a stalled browser; on the wired hub that is the
  event pump (rules, alarm, timers), the status tick and any task that logs. It now copies the frame into a bounded
  queue (32 frames, 128 KB) and returns; the `ws_tx` task writes it as before (same lock, UTF-8 guard, eviction).
  Full: the oldest waiting frame goes, counted (`ws_server_tx_dropped()`). Replies stay synchronous. Needs
  `zap_common` (zhac_task_create). Host test `ws_server_async`.

- **event_bus: `event_bus_pump_rounds()`** (review 2026-12-16 R15): rounds the pump has begun, at least one a
  second; the hub's supervisor treats a count that stops for 3 minutes as a stalled handler.

- **device_cmd: `DEVCMD_NOT_SAVED`** (review 2026-12-16 R02): an "On for" device timer the hub could not save to
  flash; nothing was sent. Text: "the hub could not save the timer: nothing sent, try again".

- **Registry components at exact versions** (review 2026-12-16 R20): `espressif/esp_websocket_client` 1.8.0 and
  `georgik/lua` 5.5.0~7 (were `^1.5` and `^5.5.0~7`), what the firmware builds resolved and were tested with.

### Removed

- **The parts of the two-chip hub**: `hap_protocol`, `hap_session`, `hap_json`, `znp_driver`, the ZNP half of `zigbee_mgr`,
  the P4 relay variants of `mqtt_gw` and `tg_gw`, and the uplink mode in `zap_store`. No firmware used them.
  `zigbee_mgr` now holds only what every build uses, and `mqtt_gw` needs no build property any more.
- **Functions nobody called**: `lua_engine_dispatch`, `lua_engine_scheduler_stop`, `simple_rules_set_error_cb`,
  `device_backend_find_by_ieee` and nine members of `DeviceBackend`, the stack table and the unused sizes in
  `task_stacks.h`, the adapter's own timer pool.
- **remote_client: the weak defaults of the hooks in `remote_allow.h`.** The firmware defines them all; a missing one is a
  link error now, not a silent refusal. Names of commands and events no hub has are gone from the allow lists.

### Fixed

- **Rules that could never run are refused when they are saved**, with the reason: a schedule the hub cannot read (Sunday
  as `7`, `MON`, `@daily`), a timer outside 1 to 8 or a time like `5m`, text after `ENDON`, a name or value left out, words
  behind an action's last argument (`publish home/alert Door open` used to send only "Door"). Until now all of them were
  saved as OK. A rule that is already stored still loads; restoring a page backup skips such a rule and lists it.
- **Spaces and line breaks around a name are not part of it.** `ON motion#occupancy   DO …`, `ON door#contact = 1 DO …`
  and `ON Event#presence   DO …` were saved and never ran. **Such a rule that is already stored starts to run after the
  update.**
- **Motion that was on at a restart ends again.** A motion or vibration state stayed on until the sensor's next report,
  and a running "no motion since" count was lost, so a light waiting for the end of motion stayed on.
  `zhc_shadow_resume_timers()` starts these countdowns again at boot.
- **Report throttle no longer loses values** (`device_shadow`, option `throttle_ms`). Every report inside the window was
  dropped, so a sensor that sends one value per message, 40 ms apart (air monitor `_TZE200_mja3fuja`), kept almost only
  the first: with 500 ms, 2 % of its CO2 readings got through. The first report still passes at once; the later ones wait,
  the last value of each key, and go out together when the window ends. A command sent meanwhile is not undone by an older
  report.
- **A new debounce time counts at once** (`device_shadow`): after a change from one time to another the old one stayed in
  use until a restart.
- **A remote rule change that touches the alarm always raises the alert** (`remote_client`), also when the hub's storage
  is full and the change works only until a restart: the hub answers "Not saved", but the rule is in effect.
- **"No motion" after more than 71 minutes comes on time** (`device_shadow`): `occupancy_timeout` and
  `no_occupancy_since` take up to 65535 s, but a longer time than 4294 s wrapped, so two hours fired after 48 minutes.
- **Six hub pages can be open at once** (`ws_server`, was three): the fourth browser was closed and reconnected every
  second for as long as the other three stayed open.
- **A burst of remote commands is not lost** (`remote_client`): 32 commands wait for their turn on the hub (was 4, and
  the rest vanished without an answer or a log line); if the queue still fills up, the log says so once. An alarm
  alert goes out between two of them.
- **A setting for a sleeping device survives the device's old value** (`zhc_adapter`): a write to a battery device is
  kept and sent again at its next wake-up, but any report of that key ended it, so a radiator valve that woke with its
  hourly "17" lost the 21 it had not heard. A report now ends the write only when it says something new: the written
  value, or one set on the device meanwhile, also after several quick presses. Switching something on is not repeated
  once the device has reported the key: a water valve that opened and closed by its own timer stays closed. The queue
  holds 64 frames for all devices together (was 16: a rule that set 24 valves lost the first 8), and the log says when
  one is pushed out.
- **Every polled plug is read and every quiet device is pinged, however many there are** (`zhc_adapter`): with more than
  24 plugs that are read once a minute, or well over 100 quiet mains devices, the last ones in the table never had their
  turn, so their power stood still and a dead one stayed "online". Now the longest waiting goes first, and with many of
  them each is only asked a little less often.
- **A deleted battery device does not get its old settings back** (`zhc_adapter`, `device_cmd`): a setting still waiting for the
  device's next wake-up was sent when it was paired again within the hour.
- **A rule timer over 71 minutes fired far too early** (`simple_rules`): `timer 1 7200000` (2 hours) ran for 48 minutes.
  Every length up to 4294967295 ms is now counted right.
- **A scheduled rule is not lost when another rule's action takes seconds** (`simple_rules`): the hub now goes back over
  the time it missed, up to ten minutes, and runs what was due in it, once and in the order of the clock.
- **A script's schedule is not lost while a script waits for the radio** (`lua_engine`): `zhac.on_cron` went back over
  5 seconds at most. Now it is ten minutes, as for rules, and each handler runs once for the time missed.
- **All rules on one event or one time run** (`simple_rules`): only the first 16 did, the rest were skipped without a word.
- **Deleting a rule no longer makes another one miss its turn** (`simple_rules`): the last rule in the list, when it was
  due at that very moment.
- **A script that sends commands while the radio is busy no longer restarts the hub** (`lua_engine`): `zhac.set_attr`
  may wait seconds for a free radio buffer (a sleeping thermostat being paired), and three such commands in one handler
  ran into the watchdog. The wait no longer counts as the script's 50 ms either, up to 30 s, so the rest of a scene is
  still sent.
- **"Rule saved" is said only once the rule is in flash** (`simple_rules`, `rule_store`): add, edit, On/Off and delete
  answered at once and wrote 5 seconds later, so with full storage a new rule was gone after the next restart and a
  deleted one was back, and only the log knew. They now wait for the write (2 s at most) and return false with a
  sentence in `dsl_last_error()`. A new rule that could not be saved is taken back; any other change works until a
  restart. A refused write is tried again once a minute, not every second. `rule_store_mark_dirty` / `_mark_delete`
  return bool; new `rule_store_wait_saved()`. An unknown rule id sets "rule not found".
- **The list of unhandled frames filed an attribute report under the wrong id** (`zigbee_mgr`): the hub used the
  third byte of the frame, which is the command id (0x0A for every report, so all reports of a cluster shared one
  entry), or a byte of the manufacturer code on a manufacturer-specific frame (Xiaomi reports); the older ZNP path
  read the first two payload bytes of any global command (a Default Response was filed under the answered command id
  with its status in the high byte). It now files a report under the first attribute id it carries, any other frame
  under its command id, and a short frame under no id. `zb_diag_record_unhandled` takes the raw frame instead of an
  id, and the list's `cluster_specific` field is `is_cmd` (0 = attribute, 1 = command); zhac-wired-core changes its
  two callers with this. Host tests `zigbee_mgr_host`, `device_cmd_host`. Not tested on hardware yet.
- **Lua `os.clock()` stood still on the P4 boards** (review 2026-12-16 R21): newlib's `clock()` needs `times()`,
  which the P4 builds lack, so it answered -1 for ever (the S31 had one). The sandbox's `os.clock` is now seconds
  since boot on the monotonic clock, on both boards. The hub's Lua is `LUA_32BITS`, so it is a float whose steps grow
  with uptime; LUA_API.md points to `zhac.millis()` for intervals.
- **Cloud link: an alarm notice is not lost to a failed send or a burst** (review 2026-12-16 R17): the send loop
  freed every item after `esp_websocket_client_send_text` whatever it answered, and a full queue pushed out its
  oldest item, alerts included. Alerts now have a queue of their own (as deep as the shared one), sent first; a failed send (anything but
  the whole length) stops the loop and reconnects, the alert going back to the front of its queue for the next
  connection, a state push dropped and counted in `tx_drops` (the reconnect sends the state again). The queue rules
  live in `remote_txq.h`, tested on the host (`remote_txq`).
- **`simple_rules_init()` says whether it started** (review 2026-12-16 R13): it returns false when an event
  subscription (its type's table full, no memory) or the cron task did not start, with a log line, instead of
  leaving some rules quietly deaf. Every subscription is still tried.
- **Tuya parity (Task 34): a device that reported no power source gets the one its definition names; the frame a Tuya panel sends itself reaches its converter** (`zhc_adapter`, `zigbee_mgr`). After a successful configure the configure queue gives a device whose `power_source` is still 0 the definition's `power_source_when_unknown` (new `zhac_adapter_power_source_when_unknown`, z2m's `configureSetPowerSourceWhenUnknown`; `zigbee_apply_power_source_when_unknown`): mains (0x01) or battery (0x03). A power source the device reported, and one pinned by the definition's always-wins `power_source_override`, are never replaced. It changes the class of such a device: a mains device is pinged and offline after an hour, a battery one is not pinged, goes offline after 48 h, and a command to it goes out at once and is sent again when it next transmits (`stays_awake`, `zhc_is_sleepy`, `ha_battery_powered`). Owner-visible: zhac-wired-core's device timers skip battery devices (`device_timer_gangs`), so a battery on/off device that never reported a power source loses its timer gang after its next configure (HZ-WT02 and LYAI-14 valves, the TS0901 battery light). A device paired earlier gets it at its next configure. The decoder is told the matched definition's `tuya_accepts_data_request` (`decode_for_def`), so the M9Pro panel's own commandDataRequest (0xEF00 cmd 0x00) reaches its converter. Builds only against embedded-zhc feat/tuya-parity >= 78094d60 (`power_source_when_unknown`, `tuya_accepts_data_request`): merge embedded-zhc first and pin both in zhac-wired-core's release-manifest. Host tests `adapter_glue`, `zigbee_mgr_host`.

- **Tuya parity (Task 40 review): the device labels follow the definition that decodes the device** (`zhc_adapter`). `zhac_adapter_resolve_labels` takes an optional trailing `ieee` and looks the definition up with the device's kept Basic applicationVersion, as the dispatch, configure and exposes do. A definition whose fingerprint names a version (the TLSR82xx 2 button remote, ZXB3-125, HOBEIAN ZG-101Z/D) now gives its own vendor and model to a caller that passes the device; without `ieee` (the callers of zhac-wired-core until they pass it) the lookup has no version, as before.

- **Tuya parity (Task 67): a rule's `on`/`off`/`true`/`false` stays a word for an enum or a text key** (`simple_rules`, `zhc_adapter`). `zigbee.set` turned the four words into `1`/`0` for every key, so `zigbee.set t system_mode off` reached the converter as enum index 0 (`auto` or `manual` on several thermostats, the heating stays on; one TRV is inverted) and `power_on_behavior on` as 1 (`off` on HY08WE). New `zhac_adapter_key_expose_type` (the type of the device's expose for a key: definition, Tuya datapoint map, supplement; `ZHAC_EXPOSE_*`); the words go out as the lower-case text for an Enum or String expose, and stay `1`/`0` for a Binary one, a Numeric one and a key without an expose. Host tests `simple_rules_action_shadow`, `adapter_glue`.
- **Home Assistant finds the devices also when the MQTT root topic is the start of the discovery prefix** (root `home`,
  prefix `homeassistant`): they were announced under `home/homeassistant/…`, where nothing looks.
- **Home Assistant gets every value also when the MQTT queue is full.** Right after a reconnect, or while the broker was
  slow, values past the queue's 16 messages were dropped, and an entity showed an old value or "unknown" until the
  device's next report. They now wait for room or go again within seconds. A connection that breaks and returns within a
  second is noticed too.
- **Commands from Home Assistant no longer wait until every device is announced.** After a reconnect to the broker or a
  start, a light switched in Home Assistant waited for the whole pass, and a large scene lost commands. The bridge now
  takes the waiting commands after each device, and a broker that takes nothing holds a command up for about 2 s at
  most. A device whose announcement did not fit goes again instead of staying incomplete. `mqtt_gw_topic_ok()` is public.
- **Home Assistant forgets a removed device also when the broker was away at that moment**, or the hub restarted in
  between or was too busy to notice; the same when discovery is switched off. The hub remembers what it still has to clear and does it at the next
  connection. The device's own values (`<root>/devices/<IEEE>/<key>`) are cleared as well, not only its entities.
- **Home Assistant shows the devices as unavailable once MQTT is switched off on the hub.** The hub now publishes
  "offline" before it leaves the broker; until now the last values looked live and the switches did nothing. The same
  before a new root topic or broker address. **A new root topic reconnects the client at once**, so availability,
  commands and the entities in Home Assistant move to it without a restart.
- **A new address or token for the remote link is used at once.** With the link up, Connect kept the old connection
  until it dropped or the hub restarted. It also ends the wait (up to a minute) before the next try, and connecting
  right after disconnecting no longer starts with a failed try. The page's RTT is the time the last sign-in took, not
  always 0.

## [v2026121002] - 2026-12-10

### Added
- **lua_engine: scripts come along to the 7 MB-slot flash layout** (`src/lua_script_migrate.cpp`; zhac-wired-core
  `partitions.csv` 2026-12). The new table keeps scripts at 0xF50000; the old one kept them at 0xC20000, which is
  now inside ota_1 and still holds them after a browser-flasher reinstall. On the first boot of the new table (the
  partition found erased and formatted), the old SPIFFS is mounted read-only through the SPIFFS core and every
  `*.lua` is copied over (not the `.bak` copies). An NVS flag (`lua_mig/done`) marks the copy done once it went
  through every file or found no file system there; a run cut off by a reset, or with a file that failed, runs
  again next boot and copies only what is missing. A new partition that holds leftovers (no file system) is
  formatted while the copy is pending. The first mount runs off the task watchdog (format + copy can take longer
  than 10 s). Skipped on the old table and when the app runs from ota_1.

## [v2026121001] - 2026-12-10

The hub side of the Zigbee2MQTT parity release (embedded-zhc follows zigbee-herdsman-converters v26.139.0).
Everything applies to both boards (ESP32-S31 and ESP32-P4 + C6) unless a line says otherwise. The summary
comes first; the detail follows under Added / Changed / Fixed / Security.

### Summary

- **One set message of several keys** (`device_cmd_set_many` / `device_cmd_set_json`, up to 16 keys): REST and
  WebSocket `values: {…}`, MQTT `<root>/devices/<IEEE>/set` with a JSON object (or a plain word such as `ON`,
  `TOGGLE`), Lua `zhac.set_attr(ieee, {key = value, …})`. The keys reach the converters together, in
  Zigbee2MQTT's order: `{"state": "ON", "brightness": 200}` is one frame, a Hue gradient and its style are one
  frame, and the hub reports the brightness Zigbee2MQTT would publish.
- **Settings sent in the background.** Shelly Gen4 settings (an RPC of several frames on their own profile)
  go through one RPC task, so the web server, MQTT, rules and Lua never wait for the device. Such a set is
  answered "queued" (`DEVCMD_QUEUED`: REST `202 {"ok":true,"status":"queued"}`, WebSocket
  `{"status":"queued"}`, Lua `"queued"`) and the value shows once the device confirms it. With four waiting,
  the next is refused as busy (REST 503). A message whose later key fails names the keys that will still apply.
- **Settings held for the device's next report, frames from another hub endpoint, pauses between frames**, as
  Zigbee2MQTT sends them: Schneider EER53000 (kept until the valve reports, sent from endpoint 11), Immax
  07703L, Saswell SEA801, Tuya AE-720K, DEVIreg 140F1170; legacy Tuya curtain motors' `running` goes back to
  false 3 s after the last movement report.
- **Sleeping devices**: every frame of a write is held for the next wake (before, the main frame only), and a
  Write Attributes Undivided is held too (Aqara WT-A03E).
- **Longer keys and values, bigger devices**: keys up to 48 characters, texts up to 95 in the shadow and long
  texts up to 1,023 bytes end to end, up to 320 keys a device (Danfoss Icon2 has 276), object and array values
  in a set, settings Zigbee2MQTT keeps without sending a frame, and definition polls. Rule values may be 95
  characters (was 19).
- **Device replies as Zigbee2MQTT sends them** (manufacturer code, direction, sequence number), model ids that
  start with NUL bytes, and the device's applicationVersion in definition matching (HOBEIAN ZG-101Z vs
  ZG-101ZD).
- **Meters** keep their multiplier / divisor per device across a restart, and polls go to the meter's endpoint.
- **Home Assistant**: per-channel covers, lights and sensor classes; every entity of the longest exposes lists;
  entities a device no longer has are removed; a republish never replays a button press; Inovelli
  `notificationComplete` is cleared after each completion.
- **Safety and rules** match per-channel sensor keys (`water_leak_alarm_1`, `contact_l1`, `occupancy_left`).
- **Security**: door-lock PINs and codes (Easyiot, Daewoo, Immax and Tuya locks) are secrets: never logged,
  kept or echoed.
- **Memory.** Queues live in PSRAM wherever the firmware has PSRAM, so on the P4 the event bus and Home
  Assistant queues (about 33 KB) left internal RAM; the device library's static buffers moved to PSRAM. On the
  P4 hub with 28 devices about 181 KB of internal heap stays free after boot (about 139 KB on v2026120401).
  `TaskEventBus` and `rule_cron` stacks grew 8 → 10 KB (+4 KB internal RAM on the P4; PSRAM on the S31).
- **The cluster fallback pool** no longer evicts the real supplements: a slot that built nothing goes first
  (the "pool full -- evicting" lines after an update are gone).
- **Firmware size**: `zhc_adapter` builds with `-Os` and `-mstrict-align` (no misaligned read of the packed
  device tables on either board).

### Added
- **Settings held for the device's next report, frames from another hub endpoint, pauses between frames** (Immax 07703L, legacy Tuya curtain motors).
  - `zhc_adapter`: a converter that queues its setting (`TzDispatchResult::queue_key`) sends nothing; the hub keeps
    key and value per device and queue key (`zhac_wake::HeldQueue`: a newer value in the older one's place, 16
    settings, RAM only as z2m's) and, when the device's report says so (`DispatchResult::flush_queue`), the wake task
    sends them in order through the library again (`ctx.tz_flush`), once. The outcome is kept (z2m publishes it).
  - The radio hook takes the hub's source endpoint (`zhac_af_send_fn_t`: new `src_ep` argument, 0 = endpoint 1;
    `TzDispatchResult::src_endpoint`); the ZNP path refuses any other than 1.
  - A frame after a pause (`TzDispatchResult::gap_ms`, tz_send's `after_ms`) waits in `zhac_wake::LaterQueue` and the
    wake task sends it: the web server, MQTT, rules and Lua never wait. Every frame of a write is now held for a
    sleeping device (before, the main frame only), resent in order with its pause; a newer write of the key replaces
    all of an older one's frames.
  - `device_shadow`: the vibration reset is a reset of one key per device (`device_shadow_set_reset_default`:
    vibration or running); `zhc_shadow_bridge` gives a legacy Tuya curtain motor's `running` its definition's 3 s
    (`zhac_adapter_running_reset_default`), so `running` goes back to false 3 s after the last movement report and a
    running = false stops the count, as z2m's legacy.fz.tuya_cover.
- **One set message, several keys and several frames, as z2m sends them**. `device_cmd_set_many` / `device_cmd_set_json` take a message of up to 16 keys of one device (`{"gradient": [...], "gradient_style": "linear"}`, `{"state": "ON", "brightness": 200}`) and hand it to the adapter as ONE message (`zhac_adapter_send_message`, `src/tz_send.hpp`): keys in z2m's order (state first, last when "OFF"), grouped by the endpoint they go to; a converter sees its group's keys and may carry a sibling in its own frame (Hue gradient + gradient_style, gradient_scale + gradient_offset, effect + effect_speed; Tuya led_control brightness + color_temp): the carried key sends nothing itself and is mirrored as sent. The extra frames a converter asks for go out before / after its main frame (Hue stop_effect / finish_effect: effect stop + identify stop; led_control: the RGB-mode switch, then moveToLevel; Lumi power_outage_memory's two genBasic writes), best effort (the main frame is the one held for a sleeper and read back). A single key is a message of one, so every door (REST, WebSocket, MQTT `<key>/set` and Home Assistant, rules, Lua, groups, device timers) goes the same way; the old one-key `zhac_adapter_send_*` functions are gone. MQTT also takes z2m's device topic `<root>/devices/<IEEE>/set` with a JSON object (`transition` in it is the fade); Lua `zhac.set_attr(ieee, {key = value, ...})`.
  - **Also:** z2m's lead keys are `state`, `brightness`, `brightness_percent` (first, last when state is "OFF"): `{color_temp, brightness}` to a Tuya led_control light is one converter call and three frames, as z2m, not six. Until embedded-zhc's state converter carries the level itself, a brightness for the endpoint of a state OFF is void (`ZHAC_SET_IGNORED`): the message only turns the light off, never on first. After-frames go out only when the main frame did. A message of one key allocates no work memory; out of memory answers `DEVCMD_NO_MEMORY` ("the hub is out of memory"), not "no converter". set_many's working set (results, pending flags, model / manufacturer copies) moved to its heap block (stack 768 → 544 B). The MQTT device topic takes z2m's plain words (ON, OFF, TOGGLE, OPEN, CLOSE, STOP, LOCK, UNLOCK → `{"state": word}`). The decode-stack log is sampled every 32nd frame, per task. `TaskEventBus` stack 8 → 10 KB (`kEventBus`; a rule's `on_for` set measured ~6.7 KB deep): +2 KB internal RAM on the P4.
  - **Phase C** (the brightness writer takes state): `{state: "ON", brightness}` to a generic light is one moveToLevelWithOnOff, as z2m. The level that went in that frame is mirrored as z2m publishes it, under `brightness` (`zhac_set_outcome_t::level`): 0 → 1, 255 → 254, a `brightness_percent` mapped to 0–254 (50 → 128), never the percent itself. A key whose own lookup failed but whose sibling's frame carried it is carried, not failed (`brightness_percent` before `state`: it has no writer of its own). The interim OFF rule stays: `{state: "OFF", brightness}` is Off and the brightness is not mirrored. Known residuals: a Tuya datapoint dimmer gets only the state datapoint for `{OFF, brightness}` (z2m sends both); a TOGGLE that turns the light off still mirrors its level (the hub cannot know the toggle's result).
- **Read-backs with a manufacturer code** (`zhc_adapter`): a converter's read after its command carries its code into the read frame (Hue reads effect 0xFC03 / 0x0002 with 0x100B 1 s after an effect starts); it is another frame than a profile-wide read of that cluster.
- **Devices with up to 320 keys** (`device_shadow`; 255 before): Danfoss Icon2 exposes 276 in z2m. A device of more than 255 keys writes a v3 record (16-bit count); every other device still writes v2, so an older firmware reads it. Cost: nothing static; a device over 255 keys holds 152 B a key in PSRAM (320 keys: 48.6 KB), `DeviceShadowEntry` unchanged (872 B on the P4: the three counts, now 16-bit, take padding).
- **Trust ZYCT-202 (old firmware) is identified** (`zigbee_mgr`): its modelIdentifier is 17 NUL bytes, which z2m matches whole. It is kept as one `?` per NUL (the form NUL-led ids use) instead of an empty id; the definition needs that id listed (embedded-zhc).
- **Long text values, object values in a set, definition polls and state-only writes** (hub side). A text value may be up to 1,023 bytes (`ZHAC_TEXT_MAX`) end to end: past a shadow slot (95 bytes) it lives in the shadow's long-text table (`device_shadow_text_put`, PSRAM, 64 entries, the oldest giving way) and the slot holds a marker that changes with the text; readers take it whole through `device_shadow_text` / `device_shadow_text_copy` (the decoder's kept state, Lua `zhac.get_attr`, Home Assistant states and attributes); a long text is RAM only, not saved; a decoded text of 1,024 bytes or more is not kept (never cut). `device_cmd_value_from_json(v, &out, &text)` turns a JSON object or array into its JSON text for the converter (up to 1,023 bytes). An MQTT `/set` value up to 1,023 bytes reaches the device (`ha_bridge`; longer values ride outside the queue slot). A config step flagged `kStepFlagPoll` (0x40) is a definition poll: the meter tick reads it (or runs its callback with the configure hooks) every `wait_ms` seconds (0 = 60) for a device that stays awake, up to 4 per device (`zhac_meter::Scheduler::set_rows` / `take_rows_due` / `row_polled`). A converter that takes a value and writes no frame is a state-only write: nothing goes on air, and the set succeeds, so the value is kept and published.
  - **Also:** every set path refuses a text of 1,024 bytes or more before a converter sees it (`DEVCMD_TOO_LONG`, "text value too long (max 1023 bytes)"; an MQTT `/set` payload that long is dropped). A state-only write is a confirmed state change (`zhac_adapter_last_send_kept`, then `device_shadow_process_ieee`), so rules and Lua see it. Definition polls go most overdue first, so a tick budget smaller than the demand stretches every poll alike instead of starving the devices at the end of the table (one log line when over budget); an interval under 10 s runs at 10 s; a poll callback gets no `configure_sleep`; a flagged step that is not a Read or Callback, or past the 4th, is logged. A decoded text that starts with `kZclJsonMark` (0x1D) is kept as JSON (`ShadowText::json`). A set-path text shaped like a long-text marker reads back as itself. An object value's text comes from PSRAM.
  - **Also:** a state-only write goes through `device_shadow_keep`: published as ZCL_ATTR past the device's filter / throttle / debounce options, and not at all when the shadow already holds that value, so a rule that writes what triggered it stops at once. The event carries a rule hop (`ZclAttribute::hop`, `ZclAttrEvent::hop`, set by `device_cmd_set_hop`), and the rule engine cuts a chain of state-only writes at `MAX_EVENT_HOPS` (8), as its own event chains. Lua `zhac.set_attr` returns false and the reason, and logs it; an MQTT `/set` payload over the bound is logged when dropped. Host tests `device_shadow_host` G30, `zigbee_mgr` C10, `device_cmd_host`, `meter_poll`, `adapter_glue`, `ha_publish_attrs`, `ha_command_rx`.
  - **Phase B (hub carry-overs):** a state-only value persists across a restart like a reported one (`device_shadow_keep` marks the entry dirty), and a device with no shadow entry yet gets one, as its first report would (it was dropped while the set returned OK); `zhc_adapter` checks at build time that its poll rows are the library's (`zhc::kStepFlagPoll`, 4 rows, 10 s floor; `zhc/runtime/poll.hpp`).
  - **Also:** a state-only value the shadow cannot keep (its device table full) answers the set with an error, `DEVCMD_NOT_KEPT` ("the hub could not keep the value (device table full)"), not OK; `device_shadow_keep` is true whenever the shadow holds the value (kept now or already), false only for a full table.
- **Device replies as z2m sends them**. The configure command transport now carries the manufacturer code, the server-to-client direction, profile-wide frames and the answered frame's TSN, so definitions answer devices from a decoder (Salus SQ610 iT600 time sync, DAEWOO WKE502Z arm acknowledgement, SONOFF SWV-ZF2 genTime answer, Aqara FP400 zone append); `zhac_adapter_announced` gives a definition the Device Announce (WKE502Z hub mode and settings, Salus sync); `ctx.wall_clock` gives z2m's genTime attributes from the hub's clock and time zone (daylight saving included); `zhac_adapter_answers_read` lets the backend leave a device's read to its definition. The ZNP transport refuses such replies rather than sending them wrong.
- **Device replies, follow-up (hub):** a definition answers a device's time read only once SNTP has set the hub clock (before that the generic UNSUPPORTED answer goes out and the device asks again); a cluster-specific frame the backend drops as a retry is replayed through its definition for the replies only (`zhac_adapter_replay`: a Salus syncRequest or keypad arm frame whose answer was lost is answered again, as z2m does, without publishing twice); `zhac_adapter_gen_time_read_rsp` answers a device's genTime read as herdsman does, every genTime attribute with LocalTime in the hub's time zone and DST (it was UTC).
- **Model ids that start with NUL bytes are kept**. EcoSmart D1531 / D1532 / D1533 / D1523 bulbs report 32-byte ids that start with NUL; the hub kept them as empty text and never recognised the bulb. They are now kept whole (control characters as `?`, invalid UTF-8 as `~`, as herdsman decodes it) and match. A bulb paired before needs a re-interview.
- **A definition can bind and report on the endpoints the device finds** (`zhc_adapter`, `zigbee_mgr`, round 4). A bind or report row with endpoint 0 now goes to every endpoint whose simple descriptor lists the cluster as an input cluster, in turn, as z2m's `m.temperature()` / `m.illuminance()` configure every endpoint `getEndpointsWithCluster` finds (Develco sensors carry theirs on vendor endpoints such as 35 / 38 / 39, which a fixed row cannot name). The endpoints come from the simple descriptors the device's interview stored in the pool (`zhac_adapter_register_node_endpoints`, installed by `zhc_shadow_bridge_register` on both backends), as the fallback supplement has always needed them. When no endpoint lists the cluster the row fails as any other (`kReportFlagOptional` / `bindings_optional_count` still apply) and logs one line: "no endpoint lists the cluster" when the descriptors are all known, or "the node's simple descriptors are not known; re-interview the device" when the node is unknown or an endpoint has none (both interviews go on past a failed Simple_Desc, which sleepy devices often miss; a re-interview reads them). Every matching endpoint is tried even after one fails, so an optional row reaches the others. An endpoint-0 row for genBasic (0x0000) is refused with a log: the pool cannot tell it from an empty cluster slot. No shipped definition uses endpoint 0 yet. Host tests `adapter_glue` (`on_row_endpoints`), `zigbee_mgr` G17.
- **Vibration resets on its own** (`device_shadow`, `zigbee_mgr`, `zhc_adapter`). A sensor that reports vibration but never its end (Aqara DJT11LM) now goes back to `vibration` = false the definition's `vibration_timeout` (z2m option, 90 s) after the last vibration, as z2m publishes it; before, `vibration` stayed true, so HA showed it vibrating forever and a rule on `vibration=1` fired once. `zhac_adapter_vibration_timeout_default()` reads the definition, the shadow bridge passes it with each vibration report (`device_shadow_set_vibration_default`), and the shadow's own timer synthesizes the reset, like the occupancy TTL. No per-device option yet. Needs embedded-zhc with `PreparedDefinition::vibration_timeout`.
- **`rgb( … )` colour value in `zigbee.set`** (`simple_rules`). `zigbee.set strip color rgb( 255 , 180 , 0 )` keeps the parentheses as one value token: the text up to the first `)` is stored with its blanks dropped (`rgb(255,180,0)`) and the device library parses it. `rgb` is matched in any case; a missing `)` is refused; `%value%` inside `rgb( )` is refused ("rgb(): %value% is not supported"), not compiled; the 95-character value limit counts the stored text. Every other value takes the path it always did. Host test `simple_rules_dsl_structure` (section F).

### Changed
- **Queues in PSRAM wherever the firmware has PSRAM**: `zhac_queue_create` tied queue storage to XIP,
  as task stacks are. A queue is out of reach only inside a flash operation, where only an IRAM ISR could touch it,
  and every queue made here is task-only. On the P4 (no XIP) the event bus's ~370 slots, 176 B each since the
  longer keys and strings (was 104 B), and Home Assistant's command queue (24 x 272 B) took ~63 KB of internal
  RAM, plus ~6.5 KB for Home Assistant's; ~30 KB of that is growth since v2026120401 and most of the 58 KB drop. Internal RAM stays the fallback.
- **Cluster fallback pool: a slot that built nothing is recycled first**. Since the refill,
  every registry-matched device takes a slot when it resolves its supplement, and most build none (a Tuya TS0601).
  With more devices than the 16 slots they evicted the few real supplements, which then resolved again and evicted
  the next ("pool full -- evicting" on each device's first applicationVersion report after the update). Such a slot
  is now the victim, unlogged; a real supplement is evicted only when every slot holds one.
- **`zhc_adapter` builds with `-mstrict-align` on RISC-V**: embedded-zhc packs its flash table structs,
  and without it GCC read their unaligned members with single misaligned loads (fine on the P4, which splits them;
  undocumented on the S31, a fault on cores with Espressif's CPU-863 erratum). Now every load in the component is
  aligned (objdump: 0 of ~56,500 word / half loads and stores at a misaligned offset, P4 and S31). P4 image +5,280 B.
  Also: `-Werror=address-of-packed-member` too (a pointer to a packed member would be read as aligned), and
  embedded-zhc's `zhc/config.hpp` refuses a RISC-V TU built without `-mstrict-align`.
- **`zhc_adapter`: binds to another hub endpoint, held settings of removed devices**.
  - `zhac_adapter_register_configure_bind_to`: the transport for a definition's `bind_dst_endpoint` (Schneider
    EER53000 binds to the hub's endpoint 11).
  - A device removed (`zhac_adapter_fallback_clear`) takes its settings waiting for a report with it; a full queue
    (16) logs whose setting it dropped.
  - TaskZhcWake has 8 KB of stack (was 6 KB, ~1 KB estimated left on the deepest send path); each held setting's
    sent line logs the stack never used.
- **`zhc_adapter` builds with `-Os`**: the device library (~6000 definitions and their converters) is the
  largest part of the hub image and the P4 app no longer fit its 0x600000 OTA slot. Only this component changes;
  the rest of the firmware keeps `CONFIG_COMPILER_OPTIMIZATION_PERF`. P4 image 6,995,104 -> 6,836,416 B.
- **A write tells the converters which endpoint it goes to** (`zhc_adapter`). `zhac_gangs::route_write` now also sets embedded-zhc's `RuntimeContext::tz_endpoint` to the endpoint the send path picked (an endpoint_map label's, the default_endpoint or the caller's), so a definition can route a key by endpoint as z2m does — Bosch BMCT-SLZ `state`: the shutter on endpoint 1, the relays on 2 / 3. Needs embedded-zhc with `tz_endpoint`; the release manifest must pin both. Host test: `onoff_gangs` (every routed write tells the converters its endpoint; BMCT-SLZ's shape).
- **Meters keep their multiplier / divisor across a restart; meter polls go to the meter's endpoint** (`zhc_adapter`, `zigbee_mgr`, `zap_common`). embedded-zhc's meter decoders scale every reading by the device's multiplier / divisor pair and keep each pair a device answers through `zhc::g_cluster_attr_store`; the adapter holds them per device in a PSRAM table (`src/attr_store.hpp`, 1024 records) and hands each device's to the platform as one blob, which `zhc_shadow_bridge` keeps in NVS namespace `zhc_attr` on the device store's partition (key `m` + IEEE in base 36, ~9 bytes a value). A blob is read the first time a device's value is needed after boot (again after a read error, and nothing is written for the device until it was read) and written once per changed device by the wake task's tick (`attr_flush`, every 5 s) — the decode on the Zigbee stack task only updates RAM — so a restart keeps the scaling without a re-interview; it is dropped with the device (hard removal), at the next tick. A write flash refuses is tried again at the next tick (the save hook returns `false`). A meter whose pairs never reached flash (a restart before the tick, a refused write) has its pair Read steps sent again once per boot, a minute after its first value lookup found none kept (`Kept::note_missing` / `take_reread`, registry definitions only) -- its configure is done and does not run again. New `zhac_adapter_register_attr_blob(load, save)` (load returns the length, 0 none, -1 unreadable; save returns whether it landed). A reportable change is clamped to the attribute's width (`clamp_report_change`: a meter row's 5 W x acPowerDivisor 10000 = 50000 would wrap an int16 negative; z2m refuses it). The configure walker asks for the endpoints that list a meter cluster (`zhc::g_cluster_attr_store.endpoints`) to send each meter report row per endpoint with z2m's change from that endpoint's pair. A configure Read step with endpoint 0 (`kStepFlagEveryEndpoint`: a meter's pair reads) goes to every endpoint that lists the cluster, as bind / report rows with endpoint 0. Meter polling (`meter_poll`) reads each cluster on the first endpoint the node lists it on, 1 when unknown (ubisys S2's seMetering on endpoint 5, z2m `pollCurrentSummDelivered(5)`; Tuya plugs stay on 1). Host tests: `attr_store` (new; `Kept`: one write per device, retry, re-read), `adapter_glue` kept meter pairs (nothing written on the decode path, one write at the tick, read once per boot, unreadable flash, refused write retried, pairs read again, change clamped), `meter_poll` `test_poll_endpoint_is_the_clusters`, `zigbee_mgr_host` "D2 kept meter pairs".
- **Longer keys and texts, more keys per device** (`zap_common`, `event_bus`, `device_shadow`, `zigbee_mgr`, `zhc_adapter`, `simple_rules`, `lua_engine`, `ha_bridge`). `ATTR_KEY_MAX` 28 → 48 (z2m's longest property is 47 characters; 701 z2m keys were over 27) and `ATTR_STR_MAX` 48 → 96 (Aqara SRTS-A01 `schedule_settings` reaches 83 bytes); `ZclAttribute` and `ShadowAttr` are 152 bytes, `ZclAttrEvent` 168 and `Event::data` 168 (was 96). A device keeps up to `DEVICE_SHADOW_ATTR_MAX` (255) keys, was 32: its slots grow 16 at a time in PSRAM (`DeviceShadowEntry::attrs` is a pointer), and the debounce buffer is allocated when debounce first holds a key, so the 200-entry table shrinks from 1.18 MB to 174 KB and a small device pays for 16 slots. New `device_shadow_copy_attrs(ieee, &count)` hands back every key in a PSRAM buffer (free with `free()`); `device_shadow_get_attrs()` is unchanged. Flash: the attr blob is v2, variable records (key length, key, type, text length + text or int32), ~4x smaller than the v1 84-byte records, and the config blob is v2 (filter keys 48); v1 blobs still load and are rewritten at the device's next change, and the shadow NVS marker moves 9 → 10 without a wipe. A rollback to an older firmware does not discard the v2 blobs, but that firmware then runs the shadow with no persistence at all: no attr cache and no per-device config are restored (the wired device options re-apply debounce, throttle, occupancy and transition; filter lists are not) and nothing is saved until this firmware is back. The old firmware cut keys to 27 characters: a v1 key of exactly 27 is marked as maybe cut (kept in v2 as bit 7 of the key length) and retired when the device reports the whole key it was cut from (`local_temperature_calibrati` goes when `local_temperature_calibration` arrives, from RAM at once and from flash at the next write); one the device reports under its own name stays (Icon2's `occupied_heating_setpoint_1`). Rules and scripts that name a cut key need the whole key now. A device whose saved record PSRAM could not take at boot is held: its record is never written until task_shadow loads it again (every 60 s) and merges the saved keys the device has not reported since (not a cut key whose whole key arrived meanwhile). `zhc_state_text()` hands a `VAL_FLOAT` back as its number (`"21.5"`, `"16"`, `"-0.05"`), so WT-A03E can write its preset table. The wake queue holds 47-character keys; a rule's `zigbee.set` key and `publish` payload take 47 characters (were 31), a trigger key 47 and a text literal 95; Home Assistant `/set` takes any z2m key and a 95-byte text, its unique ids are never cut (an entity whose key has 42-47 characters gets a new `unique_id`, so HA shows it as a new entity), its command queue moved to PSRAM where the firmware runs from it (S31), and the attributes it publishes when a device is (re)announced are parsed in PSRAM (about 40 KB for a 255-key device, from internal RAM on the S31 before); when PSRAM runs out none is published and a warning is logged. Host tests: `device_shadow_host` G0, G26-G29b (47-character key, 90-byte text, 100 and 255 keys, the old v1 blobs and a v9 namespace, a cut key retired, real 27-character keys kept, a record that did not load for want of memory left untouched, no cut key back from a late load), `ha_publish_attrs` (255 keys in PSRAM, nothing published when PSRAM runs out), `zigbee_mgr_host` `state_text_float` and `long_key_and_text_through_the_bridge`, `wake_queue` `test_long_keys_are_whole`, `ha_command_rx`, DSL limits in `simple_rules`.

### Fixed
- **A frame up to 82 bytes is sent and held whole** (`zhc_adapter`). The hub encoded one frame into 64 bytes, so a Slacky thermostat's schedule with 10 heat + cool transitions (66 bytes, as z2m sends it) was refused. The encode buffer (`zhac_tz::kFrameMax`) and the wake queue's held frame (`zhac_wake::kFrameMax`) now take 82 bytes, the largest ZCL frame one unfragmented APS frame carries. RAM: +36 B on the setting task's stack, +256 B of the wake queue in PSRAM.
- **The brightness the hub reports after a set is the level the light was sent** (`zhc_adapter` tz_send). It is read from the genLevelCtrl moveToLevel / moveToLevelWithOnOff frame that went, as z2m publishes it: a light that turns off at 1 (`turnsOffAtBrightness1`) shows 2 for a brightness of 0 or 1, a state `true` with brightness 255 and a brightness 255 alone show 254 (they showed 1, 255 and 255). A Tuya datapoint dimmer still reports the level derived from the value.
- **Every device keeps its own meter multipliers / divisors** (`zhc_adapter` attr_store). The kept pairs were one table of 1,024 records for all devices; since meters read their pairs on every endpoint (~40 records for a 4-endpoint plug such as S4PL-00416EU), about 25 such meters filled it and later meters reported unscaled values. Each device slot now has its own 64 records (its flash blob's size), so one device never takes another's room and a lookup walks one device's records, not the whole table. RAM: 150 KB in PSRAM (was 12 KB; +138 KB), no internal RAM. The warning is now "a meter keeps 64 multiplier / divisor values at most".
- **Home Assistant: Inovelli `notificationComplete` is cleared after each completion** (`ha_bridge`). z2m publishes `""` right after the value (lib/inovelli.ts `led_effect_complete`); the hub left the last value (for example `ALL_LEDS`) retained, so two identical completions were one Home Assistant state and an automation on the second never ran. The bridge now publishes `""` after it on the same state topic (`ha::state_cleared_after`).
  - **Also:** a republish of the device (MQTT reconnect, rejoin, rename, discovery switched on) leaves `notificationComplete` out (`publish_attrs`): the broker already holds the `""`, and the kept value again was a completion Home Assistant automations took for a new one. A set that a converter cannot encode into one frame (82 bytes) now says so in its warning ("no converter, or the value does not encode into one frame (82 bytes at most)").
- **The hub side of embedded-zhc's library header changes** (`zhc_adapter`, `ha_bridge`, `zigbee_mgr`):
  - **more than 255 exposes:** every loop over a definition's exposes takes the library's 16-bit `exposes_count` (the exposes list, the supplement name check, `zhac_adapter_key_is_state`, the fallback's coverage test). An 8-bit index never ended past 255 rows and hung the hub. This clears the way for Danfoss Icon2's 276 rows.
  - **fractional bounds:** the exposes list writes `value_min` / `value_max` / `value_step` with the definition's `value_decimals`, as z2m writes them: -2.5..2.5 step 0.1, not -25..25 step 1. Home Assistant discovery reads fractional bounds, so a number gets min / max / step 0.1 and a climate gets `temp_step` 0.5. Examples: SR-ZG9095B floor calibration, SONOFF MINI-ZB delayed power-on 0.5..3599.5, EFEKTA lux factor, Slacky R06.
  - **a converter's APS profile:** `zhac_af_send_fn_t` gains `profile_id`, from `TzDispatchResult::profile_id`, 0 = Home Automation. Every frame of the key goes out with it, and a frame held for a sleeping device keeps it (`zhac_wake::Frame::profile`, in padding). This carries Shelly Gen4 RPC (`switch_type_swN`, `power_on_behavior_N`: endpoint 239, profile 0xC001). The ZNP bridge cannot send another profile and refuses such a frame with a warning.
  - **applicationVersion in definition matching:** `zhac_adapter_set_app_version(ieee, v)` keeps the device's Basic applicationVersion with its meter values. It is the same flash blob (genBasic 0x0001 on endpoint 0, one 9-byte record), so it outlives a restart. The device's definition is then matched with it, as z2m's fingerprint `applicationVersion`: HOBEIAN ZG-101Z (TS004F / `_TZ3000_abrsvsou`, version 145) is told from ZG-101ZD. The definition memo keys on it too. `zigbee_parse_app_version` reads it from the interview's Basic read. A device paired before gets its version at its next Basic answer or its next interview (zhac-wired-core reads it then; `zhac_adapter_app_version` tells it whether one is kept).
  - RAM: none in internal RAM. The wake frame and memo fields use existing padding; one 12-byte record per device fits the existing 64-record bucket.
  - **Also:** an RPC goes out as z2m sends it, one frame after the other. An RPC is a converter with its own APS profile: Shelly Gen4 txCtl, then up to three JSON chunks. Only one RPC is in flight hub-wide (`src/rpc_gate.hpp`). Each frame waits up to 2 s for the device's Write Attributes Response to its TSN. A frame refused, unanswered or not sent fails the whole key, so nothing is mirrored as the device's state; the chunks behind it are not sent. Such frames are never held for a sleeping device: a chunk resent alone would corrupt the JSON, and Shelly Gen4 is mains-powered. Other converters' extra frames stay best effort. RAM: one hub-wide gate (two mutexes, a condition variable, four answers), about 64 B of `.bss` plus the pthread objects on the heap when an RPC first runs.
  - **Also:** after a restart every device's blob is loaded once for its applicationVersion. Devices whose definition reads no meter pair no longer use a wake tick each before the real meters' re-reads; up to 32 are passed over per tick.
  - **Also:** an RPC no longer blocks the task that asked for it. Waiting for a Shelly's answers took 2 s per silent frame on the caller's task: the web server, MQTT, the event bus pump (every rule, WS push and MQTT state), `rule_cron`, and Lua, whose 10 s watchdog could reboot the hub. Now `tz_send` encodes the key's frames and queues them as one job; the caller gets `ZHAC_SET_QUEUED` at once (reported as `DEVCMD_QUEUED`, next point). One RPC task (`TaskZhcRpc`) sends the jobs in order, one at a time, each frame answered before the next (`src/rpc_gate.hpp`, `zhac_rpc::Worker` / `run`; the hub-wide lock is gone). Only when the device took every frame does the RPC-done hook (`zhac_adapter_register_rpc_done`) let device_cmd mirror the value; a refusal or silence is logged ("the device did not take the setting") and nothing changes. Four jobs may wait: a fifth key is refused as `ZHAC_SET_BUSY` / `DEVCMD_BUSY` ("the hub is busy sending other device settings: try again in a few seconds"), nothing sent. A Write Attributes Response now reaches the RPC gate and the wake queue before the frame's decode (`write_rsp_heard`, called from `zhac_adapter_try_decode`), whatever the definition. RAM: the queue (4 × 456 B) and the task's job, ~2.3 KB in PSRAM; the task's 6 KB stack in PSRAM on the S31, internal RAM on the P4; caller stacks unchanged (+16 B).
  - **Also:** `zigbee_parse_app_version` reads only a global, not manufacturer-specific frame: a vendor's own attribute 0x0001, or a cluster command 0x01 / 0x0A, is no applicationVersion.
  - **Also:** a queued RPC is no longer reported as done. `DEVCMD_QUEUED` ("sent; shown once the device confirms") goes end to end; `device_cmd_accepted()` is true for it and for `DEVCMD_OK`. A message's answer is its first result that is neither, else `DEVCMD_QUEUED` when a key was queued, else `DEVCMD_OK`. Lua `zhac.set_attr` returns the string `"queued"` (truthy) for it, `true` when done. Rules (`zigbee.set` / `zigbee.toggle`) count it as accepted.
  - **Also:** an RPC frame waits up to 5 s for its answer (was 2 s): that covers the stack's own APS retries of a lost frame. After a failed RPC the task pauses 2 s before the next (`kSettleMs`), so a late chunk lands before the next RPC's txCtl, not inside it.
  - **Also:** `device_cmd_set_json` can name the keys of a message that were queued all the same when a later key failed (the RPC queue full): they will still apply.
- **A republish never replays a button press** (`ha_bridge`, `zap_common`, `simple_rules`). A Home Assistant republish of a device (MQTT reconnect, rejoin, rename, discovery switched on) sent the shadow's last `action` again, so device triggers and automations on button actions fired without a press. Every momentary key -- `action` and `action_<x>`, `click`, `event`, `scene`, `notificationComplete` -- is now left out of a republish. One shared list, `zcl_attr_key_is_momentary` (zcl_attribute.h), now serves both the bridge and the rule engine. As in z2m (state.ts never caches `action` / `action_.*`), a gang's `action_<x>` (`action_1`, `action_angle`, ...) is a press too: published once and not retained (`ha::state_retained`, also on the hub's `<root>/devices/<IEEE>/state`), and a rule on it fires on every report, so the same button pressed twice fires twice.
- **Wake queue: reserved ZCL frame types are never held** (`zhc_adapter`): only a global frame (type 0) counts as a Write Attributes; types 2 and 3 were held as if global (no device sends them). Tests for the Aqara WT-A03E's real Write Attributes Undivided frame and a 0x03 in a manufacturer code; comment: z2m sends Write Attributes Undivided with disable-default-response.
- **A rule on Inovelli `notificationComplete` fires on every completion** (`simple_rules`): z2m publishes `""` on the next tick after `notificationComplete` (for example `ALL_LEDS`), so every completion is a change there. The hub keeps the value, and a rule fired only on a change, so the second identical completion never fired it. The key is now momentary like `action`, `click`, `event` and `scene`: every report fires.
- **A Write Attributes Undivided to a sleeping device is held for its next wake** (`zhc_adapter` wake queue): embedded-zhc now sends the Aqara WT-A03E `temperature_setpoint_hold_duration` as ZCL Write Attributes Undivided (global 0x03), as z2m does. The wake queue held only Write Attributes (0x02), so that write to a valve asleep was sent once and lost. It is now held and resent like 0x02, and its Write Attributes Response (0x04, the reply to both) clears it.
- **`rule_cron` stack 8 → 10 KB** (`kRuleCron`): a cron rule's set runs the same chain as a rule on `TaskEventBus` (~6.6 KB deep by `-fstack-usage`, ~1.4 KB left of 8 KB). +2 KB internal RAM on the P4; PSRAM on the S31.
- **An enum of more than 255 values no longer hangs the exposes list** (`zhc_adapter`): embedded-zhc widened `Expose::enum_count` to 16 bits; the list's 8-bit index would have wrapped forever (FreePad-12K / 20K actions).
- **A light whose colour memory lives on the hub keeps white after a restart**: the colour temperature a write sent is mirrored from the frame that went out (a moveToColorTemp, whoever made it), so Tuya led_control lights (Lidl light bar, TS0505A_led) get `color_temp` (clamped mireds, also for a text pick such as "warm") and `color_mode` in the shadow, which their converter reads after a hub restart.
- **The library's own warnings reach the log** (`zhc_adapter`): a frame whose keys did not all fit (32 per frame) or that left keys unsuffixed is logged, no longer silent.
- **The decode path logs its stack** (`zhc_adapter`): each time the decoding task's high-water mark drops 64 B, "[stack] <task>: N B of stack never used (decode path, lowest so far)".
- **A device slot's converter memory starts empty** (`zhc_adapter`): the runtime store is reset when a slot is given to a device (slots never change hands after that, so a re-paired device keeps its own).
- **Meter pairs: one device flash refuses no longer holds the others back**, with one warning per tick for all of them, at most every ten minutes; the one-shot re-read says whether its read went out.
- **Paul Neuhaus and Ribag Air O colour-temperature writes are mirrored again** (`zhc_adapter`): the adapter asks embedded-zhc's `writes_generic_color_temp()` instead of matching one converter, so the short colour-temperature writer (z2m `omitOptionalLevelAndColorParams`) counts too: a "warm" / "2700K" pick shows at once and a number is clamped to the light's range in the shadow.
- **Time-dependent writes have the hub's clock** (`zhc_adapter`). The write path built its converter context without `wall_clock`, so every write that needs the time (SONOFF SWV-ZF2 rain delay and irrigation plans) was refused on the hub. Every context the adapter builds (decode and replay, write, configure, announce, definition polls, colour state) now comes from one helper, `hub_ctx`, which carries the wall clock and the kept state; ctest `ctx_paths` fails the build of a new path that skips it.
- **Configure reporting accepts time of day, date and UTCTime attributes (0xE0 / 0xE1 / 0xE2)** (`zigbee_mgr/zcl_commands.cpp`). The ZNP encoder refused these types, so a definition reporting genTime `time` (Slacky-DIY Router-ZG-807Z-SlD, uptime) failed its mandatory report row and the configure aborted and retried forever. They are analog in zigbee-herdsman (`isAnalogDataType`), so the record now carries a 4-byte reportable change, as z2m sends it. Host test `zigbee_mgr_host`.
- **The hub shows what a `color` write and a text `color_temp` set** (`device_cmd`, `zhc_adapter`). `color` ("rgb(52,199,89)" / "#rrggbb") is a colour key like `color_hex`: after the send the shadow gets `color_hex` (the colour at full brightness, as the light will report it) and `color_mode`, and no text under `color`. A text `color_temp` (Kelvin "2700K" or a preset such as "warm") now mirrors the integer mireds the light was sent, clamped to its range ("warm" on a 160-370 light shows 370), plus `color_mode` = `color_temp`; before, the text could be created as a text attribute and the mode stayed stale. The number comes from the new `zhac_adapter_color_temp_text_sent(ieee, model, manufacturer, text)`, which asks embedded-zhc's own `color_temp_to_send` (the preset table and the range live there only), and is -1 when the definition does not write `color_temp` through the shared converter; then nothing is mirrored and the light's own report follows. Text is never stored in a numeric attribute. Host tests: `device_cmd` (10 new checks).
- **Home Assistant's discovery parses the exposes in PSRAM; the fallback refill and the datapoint synthesis are not read as gone entities** (`ha_bridge`, `zigbee_mgr`, `zhc_adapter`).
  - `ha::build_device` takes an `ArduinoJson::Allocator*` for the parsed exposes and each config's document, and `ha_bridge` passes its PSRAM one. ArduinoJson's 1 KB pools and per-string blocks are all under the S31's 4 KB malloc threshold, so an 8 KB list held 10-15 KB of internal RAM for the whole pass. `ha_discovery.h` now includes `ArduinoJson.h` (`ha_bridge` requires `arduinojson` publicly).
  - The fallback refill skips an endpoint whose descriptor was never read (no cluster), as the interview does. With 5 or more endpoints such an endpoint took one of the fallback's 4 slots, and after every reboot the supplement lacked a real one's entities, which the discovery clean-up then cleared. A removed device gets no refill.
  - A Tuya datapoint definition whose expose synthesis finds no memory now gives no exposes (`zhac_adapter_exposes_json` null: the device is skipped this pass). It used to give the supplement's alone, which Home Assistant took as the whole device, so it cleared every datapoint entity. `zhac_adapter_onoff_gangs` returns `ZHAC_ADAPTER_NO_MEMORY` (new) for the same case.
  - Host tests:
    - `ha_discovery`: a counting allocator sees the parse.
    - `ha_leftovers`: `publish_device` parses through the PSRAM allocator.
    - `zigbee_mgr` G18: a 5-endpoint device with an empty one; a removed device.
    - `adapter_glue`: synthesis out of memory gives no exposes, and the gang list reports it.
- **Home Assistant gets every entity of the longest exposes lists** (`ha_bridge`). Discovery read the first 64 exposes of a device and dropped the rest without a word: Ensystec-Leak-Protect-Zigbee (102 exposes) and Cigol Connect (80) lost entities in HA (counted over the registry from embedded-zhc's definitions, macro-expanded: next come Ubisys H10, `_TZE284_iwyqtclw` and Lumi PS-S04D with 60; a supplement adds 16 at most). The cap is now `ha::kMaxExposes` = 128. Its block (128 x 48 B on the hub) is past malloc's 4 KB internal threshold, so it comes from PSRAM where the 64-entry one (3 KB) came from internal RAM on every publish. A device past the cap is logged with the count (`build_device`'s new `skipped_out`), and Home Assistant's clean-up leaves it alone. The per-publish topic buffer that retracts a removed device's configs grows from 8 to 16 KB (PSRAM) for those ~100 entities. Host tests `ha_discovery` (118 exposes whole, the count past the cap), `ha_leftovers` (nothing cleared past the cap).
- **A definition's supplement survives a reboot; Home Assistant keeps the entities it gave** (`zhc_adapter`, `zigbee_mgr`, `ha_bridge`). The cluster fallback, which builds a registry definition's supplement (the standard clusters the definition leaves alone: its exposes, the frames it decodes, its binds), got a device's clusters only from the device's interview, which does not run again after a reboot, and kept 16 devices (LRU). After a restart a device's supplement entities were gone from the device page, MQTT and Home Assistant and their frames were not decoded until a re-interview, and the discovery clean-up then deleted those HA entities. A device the fallback holds nothing for is now refilled from the simple descriptors the interview stored (`zhac_adapter_register_node_refill`, registered by `zhc_shadow_bridge`; `zhc_fallback::set_refill`), so none of that depends on the boot; more than 16 devices that keep needing a slot rebuild on each other's eviction (logged "pool full"). The HA clean-up also skips a snapshot the platform could not complete (`HaDeviceSnapshot::partial`: the timer gangs' memory), keeps a config past the 1536-byte payload cap as the device's (not sent, logged, not cleared, retracted at removal; `ha::EmitFn` gets a null payload for it), and decides nothing from a kept list it cannot read (only "not found" means none). Logs for a list not written, no memory to compare and a list past 8 KB; the 2 KB cut logs once per change; the namespace is `zap_nvs::HA_PUB`. Host tests `fallback_supplement` (refilled after a reboot), `zigbee_mgr` G18 (the refill hands back every stored endpoint), `ha_leftovers` (partial snapshot, config past the cap, the avatto `state` + `state_l1` shape kept at the first boot, unreadable list), `ha_discovery` (null payload past the cap).
- **A device's exposes come out whole, whatever their size** (`zhc_adapter`). `zhac_adapter_exposes_json(ieee, model, manufacturer, &len)` returns the list in a PSRAM buffer sized to it (the caller frees it with `heap_caps_free`), or null when memory runs out or the list passes `ZHAC_EXPOSES_JSON_MAX` (64 KB, logged). Every caller had a 2048-byte buffer, and a list that did not fit was dropped whole: the device page, MQTT and Home Assistant showed no exposes at all. 71 of the 5,725 merged definitions were past it (the largest, Ensystec-Leak-Protect-Zigbee, 8,205 B; QS-Zigbee-SEC02-Mod 3,025 B, SR-ZG9032A-MW 2,861 B). Host test `exposes_size` runs every definition of the hub's merged registry through the writer and the helper and prints the largest and the longest enum value (37 characters). It builds all of embedded-zhc's definitions (`EMBEDDED_ZHC_PATH`, else the sibling checkout), so it is off by default: `-DZHAC_ADAPTER_REGISTRY_TEST=ON` in the `zhc_adapter` host suite, at a parity round's end.
- **Rule values as long as z2m's** (`simple_rules`). A `zigbee.set` value may be 95 characters (`ATTR_STR_MAX` - 1, what the shadow stores; it was 19, under many option, mode and preset names); a longer one is still refused at save with "value too long (max 95)", never cut. The trigger value reaches the actions whole too: `%value%` in `zigbee.set` and `publish`, `script.run`'s `ev.value` and the "fired" log line carried 31 characters, which cut lock and remote events such as `unlock_failure_invalid_pin_or_id`; it is now made once per event at full width (the 16 per-rule copies on the event task's stack are gone). The unread `RuleTrigger::value` copy of the trigger literal is gone (the literal itself was already matched up to 95 characters). `ParsedRule` grows from 1,264 to 1,544 B, under its 2,048 B stack cap. Saved rules load unchanged (they are stored as text). Host tests `simple_rules_action_shadow`, `simple_rules_dsl_structure`.
- **Home Assistant drops the entities a device no longer has** (`ha_bridge`). Discovery configs are retained, and the bridge cleared a device's only when the device was removed: a renamed key (`state` → `state_l1`, `water_leak` → `water_leak_alarm_1`, `demand_percentage` → `_1`…`_8`) or a recomposed entity (a gang's switch + number → `light_<l>`, a side's select + number → `cover_<l>`, the Wiser's `cover` → `cover_l1`) left the old entity in HA beside the new one. Each pass now clears, once, every config the device's last pass published and this one does not produce, and nothing it still produces (a config the broker did not take this time included). The last pass's configs are kept per device in NVS (`ha_pub`, beside the device store on `zhac_data`; `<component>/<key>` lines, at most 2 KB a device, written only when they change, never into the partition's last free quarter, dropped with the device), so a reboot -- the upgrade's -- does not lose them. A device with none kept yet (the first pass after this upgrade) gets the configs this round retired cleared instead: the switch / number / select a `light_<l>` / `cover_<l>` replaced, and `<c>/<key>` for each `<c>/<key>_<channel>` (`zcl_attr_key_channel`'s shapes). A pass that did not see the device's exposes (`[]`), or whose clears the broker did not take, keeps the old list.
- **Home Assistant gives a per-channel binary key its key's class** (`ha_bridge`, `zap_common`). z2m names a channel `<key>_alarm_<n>` (the IAS zone's two alarm bits: LPC-V1's `water_leak_alarm_1` / `_2`, 13 models) or `<key>_<label>` (an endpoint: `occupancy_2`, `contact_l1`, `occupancy_left`), and discovery matched the exact key only: such a sensor reached HA with no device class. Each channel is now its own entity with the class of its key (`moisture`, `door` inverted, `occupancy`, ...). The rule is `zcl_attr_key_channel(key, base)` (`zcl_attribute.h`): the suffix `alarm_<n>`, `<n>`, `l<n>` (1-3 digits), `left` or `right`; a different property that starts with the key (`water_leak_alarm_control`, `occupancy_timeout`, `presence_sensitivity_3`) is not one, and the host test holds every such z2m name of the ten binary keys. The firmware's alarm panel and the web UI use the same rule.
- **Home Assistant gets a cover and a light per channel** (`ha_bridge`). The Schneider Wiser curtains (E8331SCN200ZB, E8332SCN300ZB) now publish `state_l1` / `position_l1` (and `_l2`), and discovery built its cover from the exact `state` / `position` only: the curtains lost their HA cover. Each channel now gets its own `cover_<l>` entity ("Cover l1") on that channel's `state_<l>` / `position_<l>` / `tilt_<l>` topics, and each `state_<l>` + `brightness_<l>` pair (+ `color_temp_<l>`) its own `light_<l>`, where it was a switch and a number before. The channel is found by structure, with any label (`c1`, `rgb`, ...): a light pairs a settable `state_<l>` with a settable `brightness_<l>`, a cover anchors on a `state_<l>` spoken in OPEN / CLOSE, or on a settable `position_<l>` alone when `<l>` has `zcl_attr_key_channel`'s shape. A brightness or state with a category (config, diagnostic) makes no light, also the device's own: the Slacky OS_Thermostat's external relay `state_1` next to its display `brightness_1` showed as "Light 1". A channel with no brightness stays a switch, as it already was per key. Colour stays with the device's own light.
- **A sensor's channels get its Home Assistant class, and the hub's "no motion" handles occupancy per channel** (`ha_bridge`, `device_shadow`, `zigbee_mgr`). `temperature_l1`, `power_2`, `energy_left` (unit permitting) take the class of their key, as the binary keys already did. A per-channel `occupancy_<l>` (TERNCY-PP01's `occupancy_left` / `_right`, Shelly S4SN-0U61X's `occupancy_1..10`) now takes the definition's no-motion interval (`zhc_shadow_bridge`), restarts the shadow's occupancy timer, and when it runs out every occupancy key of the device goes to 0, the channels too (one timer per device: a channel that saw motion once stays occupied for as long as another keeps seeing it). "No motion since" counts once no occupancy key is true. A setting that starts with `occupancy` (`occupancy_timeout`) does neither.
- **`device_shadow_visit_attrs`: a device's attrs read in place** (`device_shadow`). Each attr goes to a callback under the shadow's leaf lock, with no copy and no allocation, so a reader cannot fail for want of memory. zhac-wired-core's alarm seeds use it: a restart short of PSRAM seeded no per-channel last values.
- **The hub's fallback fills in only the clusters a definition does not handle** (`zhc_adapter`). Next to a registry definition the hub decodes the standard clusters a device advertises (on/off, level, colour, battery, temperature, humidity, pressure, illuminance) with the generic converters, and it took "the definition does not bind the cluster" for "does not handle it". As the parity round drops the binds z2m does not make, definitions got the fill-in on top of their own keys: Livolo TI0001-switch-2gang a bare `state` next to `state_left` / `state_right`, a genOnOff bind, report and read on endpoint 6, and its `state` writes; HA-ZM12mw2-4K a bare `color_temp` / `color_x` / `color_y` / `color_mode` and a colour bind next to `color_temp_l1`…`_l4`; and every definition that decodes a cluster z2m does not bind got that bind and reporting back at configure. A cluster is now the definition's when it binds it, decodes it (a from-zigbee converter on it, any endpoint) or already exposes the key the fill-in would add, plain or as `<key>_<endpoint-map label>`; one test serves the exposes, configure, decode and write paths. Livolo definitions get no fill-in at all, like Aqara/Xiaomi (`no_supplement`): their devices carry state on genPowerCfg and a keep-alive on genOnOff, and TI0001-switch-2gang's `state_left` / `state_right` have no endpoint map. A definition that neither binds, decodes nor exposes a cluster still gets it as before. Host tests `fallback_supplement`, `adapter_glue`.
- **A Tuya datapoint definition keeps its rows next to the fallback** (`zhc_adapter`). A definition with a datapoint map and no expose table lost every row its map yields (web UI, Home Assistant, device timers' gang list) as soon as the fallback filled in any cluster next to it; 25 definitions (TS0601 climate and air sensors, smoke / water / garage sensors, several TRVs and covers). The map's rows are now listed whenever the definition has no table of its own, with the fallback's rows after them and a name both have listed once. The keys a map yields also count as exposed for the fallback's rule, so it no longer adds a generic `temperature` / `humidity` / `battery` next to the map's own.
- **The Tuya dataQuery at configure reaches the devices z2m queries** (`zhc_adapter`). The hub sent it only when a definition bound manuSpecificTuya (0xEF00), which z2m never does; 78 of the 103 definitions z2m queries at configure (`tuyaBase({queryOnConfigure: true})`, e.g. TS0601 `_TZE200_yjjdcqsq`, `_TZE204_upagmta9`) got nothing and their sensors stayed silent until they reported on their own. It now goes to the endpoint a definition binds 0xEF00 on, as before, else to endpoint 1 when the definition sets `tuya_query_on_configure` (z2m's `configureQuery` uses endpoint 1). Needs embedded-zhc with `PreparedDefinition::tuya_query_on_configure`. Host test `adapter_glue` (`tuya_query_endpoint`).
- **Endpoint labels with an '_' can be written** (`zhc_adapter`). The send path took the text after the key's last '_' as the endpoint label, so a write for `state_top_left` (DIYRuZ R4_5; also DNCKATSW004, HGZB-44, SBM300Z*/SQM300Z*, GLSK6ZB and every other `endpoint_map` with such labels) never reached its endpoint, and the device timers, Home Assistant and the web UI did not list such a channel as an on/off gang. A key now goes to the longest `endpoint_map` label it ends with as `_<label>` after a non-empty base, as z2m routes by the full endpoint name (`state_x_l1` is `x_l1`'s, not `l1`'s `state_x`); other keys go to `default_endpoint` or the caller's endpoint as before, and labels without an '_' route as before. One matcher (`match_endpoint_label`, `route_write` in `onoff_gangs.hpp`) serves the send path and the gang list. Host test `onoff_gangs`.

### Security
- **A secret kept without a frame never reaches the shadow's long-text table** (`device_cmd`). A state-only write put a long text in the PSRAM long-text table before the shadow refused the secret, so a long secret could sit there and push out another device's long text. A secret is now done before any of that (unreachable today: every secret writer sends a frame).
- **An endpoint's secret is cleared from Home Assistant too** (`ha_bridge`). The clean-up of secrets older firmware published retained cleared only the base names (`pin_code`, `action_code`, ...); a device whose exposes name an endpoint's secret (`pin_code_l1`) now has that topic cleared as well (`ha::secret_properties`). No definition emits such a key today.
- **Door-lock PINs and codes are never logged** (`zap_common` secret keys). embedded-zhc now writes Easyiot ZB-ZL01's `unlock_door`, `unlock_door_with_timeout` and `ephemeral_pin_code`, and the hub's send log (`[zhc-send] … unlock_door="482915"`, on the serial console and `/api/logs`) and Home Assistant's reject log printed the PIN. Those three keys and the Tuya locks' `admin_code` and `last_added_user_code` (Daewoo WKE502Z, Immax) join `action_code` and `pin_code` as secrets: logged as `<hidden>`, never kept in the shadow or saved, published without retain, and every report fires a rule. The two Tuya keys no longer show on the hub page as kept state.
  - **Also:** a written secret is never echoed as state. The optimistic and kept-value shadow updates skip it, so a `pin_code` (numeric on ~49 lock definitions) or a Daewoo `admin_code` that was sent no longer reaches MQTT `<root>/devices/<IEEE>/pin_code`, the Home Assistant state topic or the hub pages; z2m publishes no state for a written PIN either. A whole-object set refused through MQTT / Home Assistant (`<root>/devices/<IEEE>/set`, no key) logs `<message>`, never its object. A secret on one endpoint (`<secret>_<label>`: `action_code_l1`, `pin_code_2`) is a secret too. Tests cover the decode log line, and secrets older firmware saved are dropped on load and the saved record rewritten without them.

## [v2026120401] - 2026-12-04

Everything up to and including v2026120401. This list was not split per release before, so it also
holds earlier releases since the last version heading below.

### Security

- **The hub sets how far the cloud reaches** (`remote_client`, review 2026-11-26 HL-03, HL-02). Every cloud command needs the hub's cloud-control level, `remote_level_now()`: `view` (reads), `devices` (+ device and group control) or `full` (+ rules, the join window, the hub log, script reads and deletes); below it the answer is `level_view` or `level_devices`, and the script switch still gates script changes at `full`. While "Allow the cloud to disarm the alarm" (`remote_alarm_allowed()`) is off, a write to the Alarm device (`remote_alarm_ieee()`, named by its IEEE, listed as a group member, or reached by `group.cmd` through a group that holds it, `remote_group_has()`) is refused `alarm_off` unless it arms it and stops no other profile (`remote_alarm_arm_replaces()`, which fails closed: arming one intrusion profile stops the others), and so is a rule save whose action writes to it (by IEEE, by its name, `remote_alarm_name()`, or a `publish` to its MQTT command topic) and a `rule.run` or an enabling `rule.enable` of a stored rule that does (`remote_rule_text()`); a trigger or condition on it passes. A cloud write to the Alarm device the hub takes, and a rule save, `rule.run` or enabling `rule.enable` that writes to it, calls `remote_alarm_changed()` with the account id (`remote_account_id_ok()`). `remote_level` and `remote_alarm` are settings only the hub's page may change (`local_only`). The `script.added`, `script.updated` and `script.error` events, which carry what only script reads show, reach the cloud only at `full` (`remote_event_allowed_at()`). The weak defaults are `view`, the switch off and no Alarm device; `remote_cmd_refusal` and `remote_rule_refusal` take a `remote_policy_t`, and `remote_target_refusal` and `remote_ieee_arg` are new.
- **The cloud link takes whole frames only** (`remote_client`, review 2026-11-26 HL-01). esp_websocket_client hands a frame longer than its 8 KB buffer over in pieces, and each piece was parsed as a command of its own, so text inside one long command could run as another the cloud never checked. A piece is now queued only when it is the whole frame (text, final, read in one piece, at most 8,192 bytes); no piece of a longer, fragmented or split frame is parsed, and its first piece leaves one `too_large` warning under the `cloud` log tag, which reaches the cloud's hub log in `log.batch` when "Log to cloud" takes warnings (`remote_frame_verdict()`). A frame with anything but whitespace after its JSON value is refused (`remote_json_only_trailing_space()`). Host test `remote_frame`.
- **The cloud link parses whole frames only** (`remote_client`, review 2026-11-26 HL-01). esp_websocket_client hands a frame that does not come in one read over in pieces (a frame over its 8 KB buffer, or an ordinary one cut by the proxy's TLS records or partial reads), and each piece was parsed as a command of its own, so text inside one long command could run as another the cloud never checked. The pieces of one text frame are now put back together, in order and without a gap, and only the whole frame (final, at most 8,192 bytes) is parsed (`remote_frame_feed()`); pieces that do not fit together drop the frame with one warning. A frame over 8,192 bytes, or the first frame of a message sent in several, is dropped and leaves one `too_large` warning under the `cloud` log tag, which reaches the cloud's hub log in `log.batch` when "Log to cloud" takes warnings. A frame with anything but whitespace after its JSON value is refused (`remote_json_only_trailing_space()`). Host test `remote_frame`.
- **The cloud link parses whole frames only** (`remote_client`, review 2026-11-26 HL-01). esp_websocket_client hands a frame that does not come in one read over in pieces (a frame over its 8 KB buffer, or an ordinary one cut by the proxy's TLS records or partial reads), and each piece was parsed as a command of its own, so text inside one long command could run as another the cloud never checked. The pieces of one text frame are now put back together, in order and without a gap, and only the whole frame (final, at most 8,192 bytes) is parsed (`remote_frame_feed()`); pieces that do not fit together drop the frame with one warning. A link that loses its place in a frame reconnects: after a read stalls inside a frame (10 s with no bytes), IDF v6.0's transport reads the rest of that frame as new frames, so the hub takes nothing more from the connection, logs one warning under the `cloud` tag and reconnects through its usual backoff (both boards). A frame over 8,192 bytes, or the first frame of a message sent in several, is dropped and leaves one `too_large` warning under the `cloud` log tag, which reaches the cloud's hub log in `log.batch` when "Log to cloud" takes warnings. A frame with anything but whitespace after its JSON value is refused (`remote_json_only_trailing_space()`). Host test `remote_frame`.

### Added

- **A pre-hook for keys the hub owns, and two timer results** (`device_cmd`, device-timers Task 2). `device_cmd_set_pre_hook(fn)` registers a `device_cmd_pre_fn(ieee, ep, key, v, &out)` that `device_cmd_set_attr_ex()` calls after its argument checks and before the pool lookup, with the caller's `ep` as given. Returning true consumes the write (the call answers `*out`, nothing is sent or mirrored); returning false lets it go on as before. No device_cmd lock is held, so the hook may call `device_cmd_set_attr()` again (the timers send ON that way); `nullptr` clears it. `DevCmdResult` gains `DEVCMD_TIMER_ORDER` ("Turn-off time is before turn-on time") and `DEVCMD_TIMER_FULL` ("Too many timers"). Host tests `pre_hook_consumes`, `pre_hook_passes_through`, `pre_hook_sees_ep`, `result_str_timer`.
- **On/off gang accessor, and the timers' read keys are not saved** (`zhc_adapter`, `device_shadow`, device-timers Task 3). `zhac_adapter_onoff_gangs(ieee, model, manufacturer, out, max)` lists a device's switchable channels as state keys, in expose order: a binary expose with set access named `state`; with an endpoint map, `state_<label>` where `<label>` is one of the map's labels (`state_l1`; a label with an `_` such as `left_up` is no gang, because the send path routes on the text after the last `_`); without one (a Tuya datapoint map), `state_l<digits>` (`state_l1`..`state_l24`). Not `state_all`, `state_led_1`, `state_lamp`, `state_buzzer`, a read-only `state`, or a cover's or lock's enum `state`. It reads the same definition, supplement and Tuya datapoint expose synthesis as `zhac_adapter_build_exposes_json()` (the synthesis is now one helper for both); Hub I/O and the other local devices have no gangs. The selection is `zhac_gangs::append_onoff_gangs()` in `onoff_gangs.hpp`; `zhc_adapter.h` now includes `zcl_attribute.h` for `ATTR_KEY_MAX`. `device_shadow` no longer saves `on_at`, `off_at`, `on_at_<gang>` and `off_at_<gang>` (the deadline lives in the timer store). Host tests `onoff_gangs`, and G21b in `device_shadow_host`.
- **Home Assistant entities for the hub's device timers** (`ha_bridge`, device-timers Task 4). `ha::build_device()` takes a device's on/off gang keys (`timer_gangs`, `n_timer_gangs`; null / 0 = none, as `zhac_adapter_onoff_gangs()` lists them) and emits five entities per gang beside the exposes' own: the numbers `on_for`, `on_in` and `off_in` (minutes 0-1440, step 1, box mode, unit `min`; they take commands on `<root>/devices/<IEEE>/<key>/set` and show no state) and the sensors `on_at` and `off_at` (`device_class: timestamp`, read from `<root>/devices/<IEEE>/<key>`; a value of `""` or `unknown` reads as unknown). A gang `state_<label>` names them `on_for_<label>`, ... `off_at_<label>`. They come after the exposes, so the 64-expose cap never takes one, and they count in the returned entity count. `ha_bridge` passes none yet (the wired firmware hands the gang list over in a later change). The two new arguments have no defaults, so `passive_out` has none either; `zap_common` is now a public requirement of `ha_bridge` (its header includes `zcl_attribute.h` for `ATTR_KEY_MAX`). Host tests `timer_entities_single_gang`, `timer_entities_suffix`, `timer_entities_beyond_cap`, `no_gangs_no_entities` in `ha_discovery_host_test`.
- **The timer entities reach Home Assistant, and timer news is not device news** (`ha_bridge`, device-timers Task 5). `HaDeviceSnapshot` carries the device's timer gangs (`timer_gangs`, `n_timer_gangs`, default none) and `publish_device()` hands them to `ha::build_device()`. `ha_bridge_publish_state()` no longer counts `on_at` / `off_at` (and `on_at_<gang>` / `off_at_<gang>`) as heard from the device, so a timer's set, cancel or fire never keeps a battery device's 48 h silence clock from running out (host test `ha_availability`). `zcl_attribute.h` gains `zcl_attr_key_is_timer_read(key)`, the one test for these keys, which `device_shadow` (not saved) and `ha_bridge` (not heard from) share (host test `zcl_attribute_host`).
- **Hourly Tuya time push for z2m `forceTimeUpdates` devices** (`zhc_adapter`, fp-gating-light-parity Task 15). A Tuya device whose z2m definition sets `forceTimeUpdates` (a bad clock; 65 definitions, `tuya::force_time_updates()` in embedded-zhc) is sent an unsolicited `mcuSyncTime` (0x24) with any other frame it sends on 0xEF00, at most once an hour per device (`tuya_mcu::TimePushGate`, 16 slots, reset by a reboot; an answer to the device's own time request counts as the push). Like z2m it needs a `timeStart` (epoch 1970 or 2000) and, unlike z2m, waits for the hub's clock: without NTP nothing goes out, and the first frame after the clock syncs pushes. The 0x24 payload is one builder (`tuya_mcu::sync_frame`) shared with the answer.
- **A light command can carry a `transition`, and a converter can ask for a read-back** (`zhc_adapter`, fp-gating-light-parity Task 8). `dispatch_and_send` hands the command's `transition_ds` (tenths of a second, `ZHAC_TRANSITION_UNSET` = none) and the shadow's `state_text` to the converter, sends on the cluster the converter chose (`tz_cluster_override`, already in `TzDispatchResult::cluster_id`) and, after a command that left, queues the attribute reads the converter asked for (`TzDispatchResult::read_back`). The queue (`src/readback_queue.hpp`, 8 entries, host test `readback_queue`) holds one entry per (device, endpoint, cluster): a second request for the key adds its attributes and takes the later due time, so two attributes of one cluster leave in one read frame; when it is full the oldest request is dropped with one debug line. The wake task sends them when due through the read hook the meter poll uses (never from a timer callback) and sleeps no longer than the next due time.
- **A light's default `transition`, and one per command** (`device_cmd`, `device_shadow`, fp-gating-light-parity Task 9). `device_shadow_set_transition_ds()` / `device_shadow_get_transition_ds()` keep a per-device default fade in tenths of a second (RAM only, 0xFFFF = none, 0 = an instant change; a rejoin keeps it, a hard remove forgets it). `device_cmd_set_attr_ex(ieee, ep, key, v, transition_ds)` hands the converter the fade in this order: the command's own value (0..65534, which beats the option even at 0), else the device's option, else none (`ZHAC_TRANSITION_UNSET`); any other value except -1 answers `DEVCMD_BAD_VALUE` and sends nothing. `device_cmd_set_attr()` is `_ex(..., -1)`, so rules, Lua, Home Assistant and MQTT fade by the option. The optimistic mirror no longer makes a shadow attribute for a command that is no state (`brightness_move`, `color_temp_step`, `hue_move`, ...), and `brightness_step` / `brightness_step_onoff` mirror the brightness they lead to (and, for `_onoff`, the state) with z2m's formula. Host tests `explicit_transition_wins`, `option_used_when_absent`, `unset_passes_sentinel`, `bad_transition_refused`, `move_step_keys_not_mirrored`, `brightness_step_mirrors_brightness` (device_cmd) and G24 `transition_option_roundtrip` (device_shadow).
- **`device_shadow_persist_soon(ieee)`** (`device_shadow`, Safety profiles review F1): the device's unsaved attributes go to flash at the next sweep (within 100 ms) instead of after the sweep's wait (5 minutes after a new key, 30 when only values changed), through the `nvs_force` flag `set_config` uses. The wired hub's alarm panel calls it when a door contact or a hazard of one of its sensors changes: it seeds its sensors from those values at boot, so a power cut brought back an "open" or a "wet" that was over. Host test G23 runs one sweep of the real `task_shadow`.
- **`ws_server`, `remote_client`, `lua_engine`, `lua_cjson`** moved here from zhac-net-core (master a9a115c) and zhac-main-core (fw/p3-ha-mqtt 8777c00) with their history; those two repos are archived. `lua_engine` and `lua_cjson` now build on every target (they were P4-only) and declare `georgik/lua` in their own `idf_component.yml`. Their host tests find Lua in the sibling zhac-wired-core's `managed_components/` (or `-DLUA_DIR`).
- **`zhac_adapter_unreachable(ieee)`** (`zhc_adapter`, research 2026-11-18 B1): the radio backend reports a mains device that neither a command nor an address lookup reached; it is offline at the next ping tick (`DEVICE_OFFLINE`, once per silence), and its next frame brings it back. Sleepy and unknown devices are ignored.
- **Mains devices go offline when their availability ping goes unanswered** (`zhc_adapter`, `zhc_shadow_bridge`, `event_bus`, research 2026-11-18 B7). No frame within 30 s of a ping: `EventType::DEVICE_OFFLINE` (ieee at `data[0]`), once per silence; the next frame brings the device back (`DEVICE_SEEN`). Every frame counts as an answer, also one no definition decodes; a ping the radio did not send does not count. `zhac_adapter_register_offline()`, `zhac_adapter_device_offline()`. `EventType::_COUNT` is now 15.
- **`Offline#<device>` rule trigger** (`simple_rules`, `zap_common` `TriggerType::DEVICE_OFFLINE = 7`, research B7): an IEEE or a friendly name, resolved like a device-attribute trigger.
- **Home Assistant shows mains devices unavailable** (`ha_bridge`, research B7). Every entity lists the hub's and the device's own availability topic; `ha_bridge_device_online()` and `HaDeviceSnapshot.offline` drive a mains device's topic from the ping, and the bridge checks it against `HaBridgePlatform.device_offline` every second, so a lost event or a publish the broker did not take is repaired. Battery devices keep their day-of-silence rule.
- **Home Assistant device triggers for button presses** (`ha_bridge`, research A11): one `device_automation` config per value of a read-only `action` enum, beside the event entity.
- **Long MQTT payloads kept whole** (`event_bus` `mqtt_payload.h`, research A12c): a payload past 31 bytes is kept (up to 1 KB) in a 16-slot PSRAM ring; `mqtt_msg_full_payload()` returns it while the slot holds it. Rules still see 31 characters.
- **`ZclAttrEvent.more`** (`event_bus`, `device_shadow`, `zhc_shadow_bridge`, research A12b): set on every ZCL_ATTR event of a report but the last, so a consumer can act once per report. The adapter ends each decoded report with `ZHAC_SHADOW_KIND_REPORT_END`, and the bridge hands its keys to the shadow in one call.
- **Per-subscriber event queue depth** (`event_bus`, research 2026-11-18 A8): `event_bus_subscribe(type, handler, filter, depth)`, default 16 as before, 0 refused. `simple_rules` uses 1 for the boot event and pool changes, 8 for rule timers.
- **Hub pins for rules and the device model** (GPIO control, wired hub). `simple_rules` has the actions `gpio.set <pin> <value>`, `gpio.toggle <pin>` and `pwm.set <pin> <duty>`; the firmware checks the pin when a rule is saved and drives it when it fires through `simple_rules_set_io_hooks()`, so the component stays host-testable (host test `simple_rules_gpio_actions_test`). The three count as feed-back actions for the run cap. `zap_common` gains `PROTO_LOCAL` for a device on the hub itself; `device_cmd_set_attr` hands such a device to a handler set with `device_cmd_set_local_handler()`, `device_cmd_remove` refuses it with `DEVCMD_LOCAL`, and the availability/meter poll skips it. `zhac_adapter_set_local_exposes_fn()` supplies its exposes.
- **`strip.set` / `strip.off` / `sound.play` / `sound.stop` rule actions** (`simple_rules`, hub sounds). `strip.set <pin> <#RRGGBB> [<0-100>]` and `strip.off <pin>` go through the IO hooks as the new `SimpleRulesIoOp::STRIP` (the run hook gets `#RRGGBB` or `#RRGGBB <0-100>`, `#000000` for off) and count as feed-back actions for the run cap. `sound.play <name> [<0-100>] [loop]` and `sound.stop [<name>]` go through `simple_rules_set_sound_hooks()` (a check at save time, skipped on reload like the pin check, and a run hook; volume -1 = default); a sound never counts toward the run cap. `dsl_last_error()` now holds 192 bytes (was 96) so a firmware check's refusal of up to 191 characters is kept whole. Host test `simple_rules_sound_strip_actions_test`.

### Changed

- **Re-interview forgets the device's cached rows** (`zigbee_mgr`). `zigbee_interview_trigger()` (WS `device.reinterview`, `POST /api/device/reinterview`, MQTT) now calls `device_shadow_clear_attrs()`: an interviewed device takes the rejoin fast path, which never reached the interview's own clear, so a key its definition no longer reports (BHT-002 `state`, now `system_mode`) stayed cached, and read by rules, until the device was re-paired. The rows come back as the device reports.

- **`zhac_adapter_send_{bool,uint,float,number,string}` take a trailing `uint16_t transition_ds`** (`zhc_adapter`, `device_cmd`, fp-gating-light-parity Task 8). Pass `ZHAC_TRANSITION_UNSET` (0xFFFF) for none; frames of a command without one are unchanged. `device_cmd` passes that for now. Every other caller has to add the argument (zhac-wired-core `esp_zigbee_backend`); the host stubs of `device_cmd`, `zigbee_mgr` and `simple_rules` follow.
- **`zhc_state_text` hands back numbers** (`zigbee_mgr`, fp-gating-light-parity Task 8). A `VAL_INT` shadow value comes back as decimal text (`200` is "200") and a `VAL_BOOL` as "1" / "0", so a converter can read a light's brightness and on/off state through `RuntimeContext::state_text`; it was `VAL_STR` only. A `VAL_FLOAT` is still no text value, and a text that does not fit the buffer is still not handed back cut.
- **`LICENSE` is the plain AGPL-3.0 text and `LICENSE-APACHE` the Apache-2.0 text**, so GitHub shows both. `NOTICE` now gives the license of all 26 components (the old table in `LICENSE` named 10), with `lua_cjson` as MIT (the vendored lua-cjson, which `NOTICE` and the README left out), and the contribution terms. `zap_common`'s `sys_tasks.h` and `task_stacks.h` are Apache-2.0 like the rest of the component (they were tagged AGPL-3.0-or-later). The host-test stubs and three `CMakeLists.txt` that had no SPDX header have one.
- **`ws_server` takes inbound frames up to 32 KB** (`WS_RX_MAX`, was 8 KB). The hub page saves the whole Safety config in one frame (`alarm.config.set`): about 22 KB for the largest config its limits allow, and the largest config carried over from security mode stage 1 (48 sensors in three modes, 8 sirens: 9 KB) was already over the old cap, so its save closed the session. The buffer is sized per frame and taken from PSRAM, so the higher cap costs memory only while such a frame is read. When PSRAM is short, internal RAM stands in only for a frame of at most 8 KB (`WS_RX_INTERNAL_MAX`, the old cap), and only the RAM `malloc` takes, never the 32 KB driver reserve; a larger one fails its session (`ESP_ERR_NO_MEM`), so a few 32 KB frames cannot take the internal RAM the radio and lwIP need. A frame over 32 KB still closes its session.
- **`lua_engine` defaults to a 32 KB TaskLua stack** (`Kconfig`): `lua_limits.cmake`, on every
  build, is sized for it; zhac-wired-core already set 32768, another consumer got 8192.
- **The `lua_engine`, `ws_server` and top-level READMEs describe the one-board hub**: no "P4 only" /
  "S3 only", no dual-chip TX worker, and no CI this repo does not have.
- **Home Assistant's support link for ZHAC entities goes to zhac-docs** (`ha_bridge`, `origin.support_url` in every discovery payload): it named zhac-platform, which is archived and takes no issues.
- **One log line per decoded frame** (`zhc_adapter`, research 2026-11-18 A13): "matched, 3 keys: temperature=21.5 humidity=40 battery=90", cut at 192 bytes. It was a line per key on the blocking 115200-baud console from TaskZigbee.
- **`ws_server` has room for 64 URI handlers** (`WS_SERVER_MAX_URI_HANDLERS`, was 56): zhac-wired-core registers 58 with the 4 `/api/sound` routes (54 before), and a full table would have left the SPA catch-all, registered last, without a slot: the whole web UI 404s.

### Fixed

- **A held write ends when the device answers it; the Aqara smoke detector self-test no longer repeats** (`zhc_adapter`, fp-gating-light-parity Task 16). The wake queue kept a held global Write Attributes until the device reported the key, an hour passed or three resends were spent, so a write the device had answered but never reported (the Aqara smoke detector's self-test) went out again on every wake. A global Write Attributes Response (0x04) from the device now drops the held write that was sent with the response's ZCL sequence number on that cluster (`Queue::on_write_rsp`), whatever its status, before the wake-up the same frame causes can resend it, and the drop leaves one INFO line (`[wake] 0x... answered cl=0x..., dropped`). The library encodes every command with TSN 0 and the radio hook numbers its own copy, so the queue cannot read the number from the held bytes: `zhac_af_send_fn_t` now returns the TSN it put on the air (1..255, 0 = nothing sent; `esp_zb_adapter_send` in zhac-wired-core, `zhc_send_af` in `zigbee_mgr`), and each entry keeps the last two TSNs sent (the first copy, then each resend, `Queue::note_resend`). TSN 0 never matches. A response for another sequence number or cluster, a held Tuya setData and a held query are never dropped by it. A response with anything but a lone 0x00 logs its status records at WARN. Host test `wake_queue`.
- **A battery device no longer goes offline after half an hour; offline takes an hour for a mains device and 48 h for a battery one** (`zhc_adapter`, `zhc_shadow_bridge`, `ha_bridge`, owner 2026-11-27). A device whose power source the interview missed counted as awake unless the radio listed it as a sleepy child, which a battery sensor parented by a router never is: it was pinged, could not answer and went offline 30 s later (a HOBEIAN ZG-102ZA, seen 26 minutes after its last report). Only zigbee2mqtt's "active" devices are pinged now, a router not on battery or a device on single-phase mains (`zhac_meter::stays_awake(power_source, logical_type)`, in place of `mains_powered()`; the new `zhac_poll_device_t.logical_type` is the node descriptor's, filled by `zhc_shadow_bridge`); the meter poll follows the same rule. A pinged device is offline once it has sent nothing for an hour (`kActiveOfflineMs`) and left its last ping unanswered for 30 s, also after a command nothing reached (`zhac_adapter_unreachable()` no longer takes it offline at once); a device that is not pinged is offline after 48 h without a frame (`kPassiveOfflineMs`), so `Offline#<device>` now fires for battery devices too, and its next frame brings it back with `DEVICE_SEEN`. Silence counts from the last frame or from the hub's start. A Device Announce counts as a frame (`zhac_adapter_heard()`, new, called by the radio backend), so a light switched back on at the wall is back at once, not at its next backed-off ping hours later. The class is taken again at every pool scan (`Scheduler::refresh(ieee, nwk, awake)`), so a re-interview that learns it applies without a restart. `ha_bridge`'s own rule for battery devices is 48 h too (was 25 h), and a report while the broker is away now restarts that clock, so a long broker outage no longer publishes every battery device offline at the reconnect. Host tests `meter_poll`, `adapter_glue`, `ha_availability`, `zigbee_mgr_tests`.
- **A rule that names a device no longer finds a removed one of that name** (`simple_rules`, safety minors final review). A removed device keeps its name in the device pool, though the hub page no longer lists it, and a trigger, `zigbee.set` or `zigbee.toggle` by name took the first device with that name: replace a device, give the new one the old name, and a rule could stay on the removed entry and do nothing. They now take the live device of that name.
- **The two attribute queues take the boot burst; `ws_server` repairs a non-UTF-8 frame only from RAM it may use** (`simple_rules`, `lua_engine`, `ws_server`, safety minors M48, M45, M42, M41). `simple_rules` (`ZCL_ATTR`) and the Lua bridge (`ATTR_CHANGE`) subscribe at about 3.9 s and 4.0 s, but the pump that drains them starts at about 6.25 s: about 20 reports queued in between and the depth-16 queues overwrote the oldest (`queue full type=3`, 7 times on a hub boot). Those two subscriptions now have depth 32; `EVENT_QUEUE_DEPTH` stays 16. `ws_server`'s outbound copy of a frame that is not UTF-8 no longer falls back to plain `malloc` when PSRAM is short: up to `WS_RX_INTERNAL_MAX` (8 KB) it takes `MALLOC_CAP_DEFAULT | MALLOC_CAP_INTERNAL`, a larger frame is dropped, silently as before. The `ws_server` README says the handler answers control frames, and its host test asserts that an over-cap frame's payload is left unread.
- **A Telegram message the network could not take yet is sent again** (`tg_gw`, security mode review 2026-11-24). The single-chip sender tried once, so an alarm message sent while the router was still booting after a power cut, or during a short outage, was lost. A send that got no answer (no network, DNS, TLS, a timeout), 429 or 5xx is now tried again every 30 s for 10 minutes (`tg_send_retry()`, host test `tg_gw_body_host`); later messages wait behind it, and any other answer (a bad token or chat) is final as before.
- **An alarm alert raised while the cloud link is down reaches the app once it is back** (`remote_client`, security mode review 2026-11-24). `remote_client_publish_event()` dropped every event while the link was not READY, so an alarm that went off during an internet outage, or the "hub restarted during an alarm" notice a minute after a power cut while the router was still booting, never reached the app. An `alert` now waits in the send queue while the hub is linked (`remote_event_held_offline()`), and goes out when the link is READY; every other event is still dropped, since the reconnect's bootstrap supersedes it. Not kept across a restart.
- **`zigbee.set` sends a non-numeric value as text** (`simple_rules`, security mode 2026-11-24). `zigbee.set Lamp effect colorloop` or `zigbee.set Alarm alarm_state armed_away` used to send 0; a word now goes out as text, `5` / `-5` as a whole number and `21.5` as a decimal, as before. `on` / `off` / `true` / `false` in any case are 1 / 0, as the cloud's rule compiler writes them: `zigbee.set Lamp state off` keeps working (it went out as 0 before), and `state on` now switches on (it went out as 0, off).
- **A setting a device never reports keeps the value it was set to** (`device_cmd`, `device_shadow`, `zhc_adapter`). A text write to a key the device's definition exposes as state (z2m STATE / STATE_SET: z2m's convertSet hands the value back as state), such as a Tuya light's `color_power_on_behavior`, now creates the key in the shadow; before, text was kept only over a key the device itself had reported as text, so the hub never showed the value. A non-text value is still left alone, and a write-only command is not kept. `device_shadow_update_optimistic_text()` gains `create`; new `zhac_adapter_key_is_state()`.
- **`/set` commands work with Home Assistant discovery off** (`ha_bridge`, research 2026-11-18 A12a).
- **A one-slot event queue no longer warns when a newer event replaces the waiting one** (`event_bus`, P2 review 2026-11-19). The status LED's and the rule engine's depth-1 subscriptions only need to know that something happened, yet every boot's device restore and every multi-key frame logged "queue full -- oldest overwritten" lines; deeper queues still warn when they drop.
- **Lua's `zhac.telegram_*` work on single-chip hubs** (`tg_gw`). A build that sets `ZHAC_MQTT_GW_LOCAL_CLIENT` (zhac-wired-core: P4, S31) now gets `tg_gw_local.cpp`: the hub posts to `api.telegram.org` itself with the bot token and default chat it keeps in NVS (`zhac/tg_token`, `zhac/tg_chat`). `tg_gw_send()` builds the body in the caller's task and returns `false` when no token or chat is set, the chat is not an id or `@username`, or `parse_mode` is not Markdown / MarkdownV2 / HTML; otherwise it queues the message (4 at most) for one worker task, started on the first send, that does the HTTPS POST and logs the outcome. Tokens are checked to be `<digits>:<[A-Za-z0-9_-]>` (they land in the URL path) and never logged. The body builder is `tg_gw_body.cpp`, host test `tg_gw_body_host`.
- **A setting that changes how a measurement reads survives a restart** (`zhc_adapter`, `zhc_shadow_bridge`; security review 2026-11-03 F-04). embedded-zhc's decoders remembered a device's temperature unit (HOBEIAN ZG-IR01 / ZG-204ZX), floor-thermostat sensor (TS0601_floor_thermostat_006) and meter interface mode (Develco EMIZB-132) only in the runtime store, which a restart zeroes, so until the device reported the setting again a °F sensor's 77 °F was published as 77 °C, the floor thermostat's `local_temperature` came from the wrong probe, and the meter's current read 100 times too high (its interface mode is never reported, only read at configure). The decoder now asks for the text the shadow kept, restored from flash at boot, through the new `zhac_adapter_register_state_text()`; `zhc_shadow_bridge_register()` answers it from `device_shadow_get_attr()` (the shadow's leaf lock only, no allocation; a text that does not fit is refused, never cut). Still open: a setting changed less than 30 min before a power cut may not be on flash yet (graceful restarts and OTA write it first), and frames decoded before the shadow is restored at boot use the default until it is. Host test zigbee_mgr G15.
- **A device-store copy with saves `nvs` lacks is no longer outranked by `nvs` while `zhac_data` is out** (`zap_store`, review 2026-11-03 K-01). When both final move marks failed, devices were saved on `zhac_data` only, and `zhac_data` then would not open for a boot, that boot ran on `nvs` and the next one copied `nvs` over `zhac_data`: the devices saved since the copy were lost. Taking the copy now also records its checksum as "copied" on `nvs`, readable while `zhac_data` is not. While `nvs` still matches it (nothing wrote `nvs` since, so the copy is the newer store), a `zhac_data` that will not open keeps the store shut until it does. Once `nvs` changed (a rollback's build wrote to it), `nvs` is the newer store and the boot runs on it, as before. A fault that lasts until `zhac_data` is erased (no free pages, a newer NVS format) still formats it and copies `nvs` again: no build can read what it holds, and a store shut for good would leave only a storage reset, which erases `nvs` too. The record is best effort, so an `nvs` too full for it does not keep the store off `zhac_data`; such a copy, and one taken by an earlier build, gets the record at its next boot and is unprotected until then.
- **`tg_gw` gives a single-chip P4 build no sources** (review 2026-10-28). It compiled the dual-chip P4 half, which sent Telegram over HAP to an S3 a wired hub does not have; Lua's `telegram_*` failed with a misleading HAP error. Builds that set `ZHAC_MQTT_GW_LOCAL_CLIENT` now get no sources, and their own stub answers.
- **A device-store move keeps its source until a move mark sticks** (`zap_store`, review 2026-10-28 R-03). A plain first boot copied the store to `zhac_data` and erased the copy on `nvs` even when neither move mark could be written (both partitions full is enough: an erase needs no free space). The next boot then copied the empty `nvs` over `zhac_data`, and every device was lost. `zap_store_confirm_move()` now returns whether a mark reads back; until one does, the copy on `nvs` stays and the move is retried at the next boot.
- **Until a store move is final, a boot keeps the copy while `nvs` is unchanged** (`zap_store`, review 2026-10-29 N-05). Every boot copied `nvs` over `zhac_data` until a mark stuck, so an update that was kept, whose marks would not write, lost everything saved since the copy at the next restart. The copy now carries a checksum of what it was taken from ("src"): a boot keeps it while `nvs` still matches (nothing wrote `nvs` since, so the copy with the writes on top is the newest store) and copies afresh only once `nvs` changed (a rollback's build wrote to it, or the build came back by USB after one; a rollback whose build wrote nothing keeps the trial's changes). A plain boot whose marks fail stays on `zhac_data` instead of going back to `nvs`. While the move is not final, a boot that cannot read `nvs` whole keeps the store shut rather than run on `nvs`, and an `nvs` wiped by a tool no longer counts as newer, so the copy stays, as it would after a final move. A `zhac_data` that will not open in that state could not say which copy is newer; K-01 above covers that. A read error that IDF repairs by erasing the entry (a bad checksum, a blob missing a chunk) makes `nvs` look changed at the next boot, which then copies it: what was saved since the copy is lost one boot later than before this fix (fix re-review R3). Host test G19 (a kept update, marks failing, restart; a rename and a shadow change on `nvs` after the copy; another listing order; a newer update and its rollback; an unreadable entry; a wiped `nvs`).
- **A boot that kept the device store shut no longer marks its move final** (`zap_store`, fix re-review N1). `zap_store_confirm_move()` wrote the marks whenever the store sat on `zhac_data`, also on a boot that had refused to choose (an `nvs` it could not read whole, or a `zhac_data` it could not open). Wired calls it at every plain boot, so the copy that boot refused became the store of record and the next boot erased the newer store on `nvs`; before a first move, the mark shut the store for good. It now writes only from a boot that opened the store on `zhac_data`, and otherwise only says whether a mark exists. The new `zap_store_move_final()` says the same and never writes, for a caller that must not finish the move (the update page's older-version check). Host test G19 (both boots, and a move final or not).
- **A hard-deleted device no longer comes back at the next boot** (`zap_store`, `device_cmd`, review 2026-10-28 R-11). A flush that had copied the device before the delete wrote it back afterwards. Every deferred write now reads the pool's copy and writes it under the store lock (`zap_store_save_live`), and a hard delete takes the device out of the pool before its record, so a write either lands before the delete (which removes it) or finds the device gone; nothing stale is written, even across a power cut. The full-table fallback of `zap_store_mark_dirty` saves the pool's copy too.
- **`zap_store_mark_dirty` writes at once when no snapshot callback is installed**, as its header always said (review 2026-10-28, fix review M7). Until now every deferred write was dropped there: the single-chip build never installed one.
- **`zap_store_confirm_move()` answers true when there is nothing to confirm** (review 2026-10-28 R-03, fix review S1), so a caller can retry a failed confirmation until it is true.
- **A deleted device's attribute cache and settings no longer come back** (`device_shadow`, fix review M5). The sweep and the config setters wrote a copy after releasing the table lock, after a remove had erased the keys; a flash-order lock now spans each copy-and-write and each erase.
- **A rule can be created Off in one step** (`simple_rules_add(…, enabled)`, review 2026-10-28 R-08). The cloud's "create as Off" was a create and then a disable, with the rule live in between.
- **A cron step wider than its field no longer overflows** (`cron_parser`, review 2026-10-28 R-10). `2-59/2147483647` was undefined behaviour and matched minutes 0-2; a step past the field's span now matches its first value only. The host test builds with UBSan.
- **A certificate that ended before the firmware was built is refused whatever the clock says; Settings writes that echo the shown broker address keep its credentials; the hub takes openssl's whole fingerprint line** (`zap_tls`, `zap_tls_policy.h`, `mqtt_gw_cfg`, new `mqtt_gw_url.h`; review 2026-10-24, LOW round review M2, M5, M6). The clock comes from SNTP unauthenticated, so whoever answers NTP could set it back into an expired certificate's validity, or before 2020 where dates are not judged; the build day (`esp_app_desc_t::date`) is now a floor for every certificate's end. `mqtt_gw_cfg_apply` stored any `broker_url` as sent, so a REST or script client that wrote back the address `/api/status` shows, stripped of its user name and password, lost them: such an echo now keeps the stored URL, as zhac-net-core's settings handler already did, and reconnects with it. `mqtt_tls_pin` takes `sha256 Fingerprint=AB:CD:..` as openssl prints it.
- **TLS certificate dates count once the clock is set, and an mqtts:// broker can be trusted by its certificate's fingerprint** (new component `zap_tls`, `zap_common/zap_tls_policy.h`, `mqtt_gw`, `tg_gw`; review 2026-10-24 HS-11, HS-13). mbedTLS was built without date checks, so an expired or not-yet-valid certificate passed. `zap_tls_attach` wraps IDF's CA bundle: with `MBEDTLS_HAVE_TIME_DATE` in the build (zhac-wired-core, zhac-mono-core) the dates count from the moment SNTP or the web UI sets the clock; before that they cannot be judged and are left out, so a hub without a clock still reaches the cloud and the update server. A broker with its own CA or a self-signed certificate worked only over cleartext `mqtt://`, user name and password included: `mqtt_tls_pin` (Settings) takes the SHA-256 fingerprint of its certificate, and the hub then trusts exactly that certificate. The status reports `mqtt_tls_pin` and `mqtt_cleartext_credentials` (the stored URL sends credentials without TLS).
- **Enabling or disabling a rule can no longer undo an edit saved at the same moment** (`simple_rules_enable`, review 2026-10-24 LU-06). It read the rule, flipped `enabled` and wrote the whole rule back outside the engine lock that `simple_rules_update` holds, so an edit saved between the read and the write was overwritten with the old text. The read and the write now run under that lock.
- **`ha_bridge` and `mqtt_pub` keep their stacks in internal RAM on the wired P4** (review 2026-10-24 PB-09). `ha_bridge` created its task with a PSRAM stack on every target, `mqtt_pub` on every target but the S3. The P4 build does not run from PSRAM (no `CONFIG_SPIRAM_XIP_FROM_PSRAM`), so a flash access from such a task disables the cache under its own stack and panics, and on the wired P4 a Home Assistant command calls the Zigbee library, a binary, from `ha_bridge`. Both now use `zhac_task_create()` (`zhac_task.h`), which puts the stack in PSRAM only where the firmware runs from it (the S31). The S3 builds keep what they had: `mqtt_pub` internal, `ha_bridge` in PSRAM, where internal RAM is scarcest and an HA command only goes to HAP or a UART radio. Costs the P4 about 18 KB of internal RAM (12 KB + 6 KB).
- **An alarm keypad's PIN is no longer logged, kept or saved** (review 2026-10-24 ZR-06). `fz_ias_ace_arm` decodes the code typed on a Zigbee keypad as `action_code`, and the hub treated it like any state: it printed it at INFO on every press (so it reached the MQTT log topic and the cloud's log capture), kept it in the shadow (`device.get`), saved it to NVS and published it retained to the broker. New `zcl_attr_key_is_secret()` (`zap_common/zcl_attribute.h`) names such keys. The code still goes out once with its press, to rules, Lua, the hub page and MQTT, but now without retain (`ha::state_retained`). It is printed as `<hidden>` in the decode log. An unmatched IAS ACE frame (0x0501) is logged without its bytes. The shadow never keeps it (`upsert_cache`), so `device.get` and the saved blob lack it. A blob saved by older firmware is restored without it and written again. The rule engine's "fired" line shows `<hidden>` (it named the value, so a rule on the keypad, or the bare `ON <device>` wildcard, logged every PIN), a `%value%` expression's warning no longer prints the value, and a rule on the code is momentary like `action`: the same PIN typed again fires it again. `ha_bridge` clears, with an empty retained message, the code older firmware left retained on the broker: when it publishes a device whose exposes name a secret, and when it removes a device. A door lock's operation and programming event notifications (0x0101, 0x20/0x21, which carry the PIN used) are logged without their bytes when nothing decodes them, and a lock PIN set through the hub (`pin_code`, now also a secret key) shows as `<hidden>` in the `[zhc-send]` line and in a rejected Home Assistant command. The code still reaches the cloud: the relay forwards `attr.changed` / `attr.bulk`, and the cloud keeps the last value in its device document. Host tests: `device_shadow` G22, `ha_bridge` `test_retain`, `simple_rules` `edge_status` §12, `zigbee_mgr` (the ZR-03 check now uses a neutral key).

- **Less stack under the decode path** (`zhc_shadow_bridge`, `device_shadow`, `task_stacks.h`; review 2026-10-24 ZR-04). On zhac-wired-core every frame is decoded inside the radio stack's callback, and decode → shadow → event bus → log came within a few hundred bytes of TaskZigbee's 8 KB. The shadow bridge copied the whole 522-byte `ZapDevice` per decoded key (twice, with the inlined battery mirror); it now copies only the identity and hands the shadow the IEEE through the new `device_shadow_process_ieee()`, and the battery mirror is a separate call (its frame 1200 → 224 B with the RISC-V toolchain, `-fstack-usage`). New `zhac::stack::kEspZigbee` (16 KB) for the wired TaskZigbee.
- **The shadow cache writes the flash only when a value changed** (`device_shadow`, review 2026-10-24 PB-02). Every decoded frame changed the saved bytes (the uptime stamp `ts`, `_last_seen`, `linkquality`), so each reporting device's whole attribute blob was rewritten every 5 min, which at 20 devices wears the NVS sectors to their rated cycles in a few years. A blob now holds only what a restore needs (`ts` saved as 0; `_last_seen`, which the device store keeps, and `linkquality` left out), a blob identical to the one on flash is not written (a per-device CRC, seeded at boot), and a change of values alone waits up to 30 min (5 min when the set of keys changed). Graceful restarts and OTA still write everything first (`device_shadow_flush_now`). Host test device_shadow G21 (the sweep's timing runs on its task and is not host-tested).
- **A rule fed by its own action can no longer loop forever** (`simple_rules`, review 2026-10-24 LU-03). `ON lamp#state DO zigbee.toggle lamp state` re-fired on every report its own toggle caused, actuating the device at radio speed with no end; only the `event` action had a loop cut. An edge-triggered rule (a device attribute) whose actions drive a device or run a script now runs at most 20 times a minute; past that it is held until the minute is up (one warning in the log, `last_skip` `rate_limited` in the rule status), and the held report ends the loop. Button rules (momentary keys), the bare `ON <device>` wildcard (it fires once per attribute of every report), other triggers and Run now are not held. Host test `test_edge_status.cpp` §11.
- **Text a device sends is stored JSON-safe** (`zigbee_mgr`: Basic model / manufacturer from the interview and the late-identity path, decoded string values in `zhc_shadow_bridge`, and records restored from the store; review 2026-10-24 ZR-03). A control byte in a model or manufacturer string went raw into every JSON the hub writes (ArduinoJson escapes only a few), so one such device made the hub page's device list, its device page, the network map, Home Assistant discovery and its MQTT states unparseable. New `zigbee_copy_text()`: each control byte (below 0x20, 0x7F) and each byte of an invalid UTF-8 sequence becomes `?`, and a cut never splits a character. One Aqara engineering build (SJCGQ12LM-ES, modelID with a TAB and a 0x01) is now identified as the production SJCGQ12LM through the matcher's substring pass; its leak alarm decodes through the same IAS converter. Host test zigbee_mgr G14.
- **Decimal values are stored to the nearest hundredth** (`zhc_shadow_bridge`). A Float is kept as value × 100, and the conversion truncated: 20.05 °C is 20.0499… as a float and was stored, shown and compared by rules as 20.04 (about one value in twenty in -40..60 °C read 0.01 low). It now rounds. Found with review 2026-10-24 F-01, where embedded-zhc's generic thermostats start reporting °C as Float. Host test zigbee_mgr G12.

- **The stores never erase NVS on their own** (`zap_store`, `device_shadow`, `rule_store`; review 2026-10-24 PB-01). `zap_store_init()` no longer runs `nvs_flash_init()` and, on `ESP_ERR_NVS_NO_FREE_PAGES` / `ESP_ERR_NVS_NEW_VERSION_FOUND`, `nvs_flash_erase()`: that wiped the device database, names, rules, sign-in and the coordinator pin right after the firmware had chosen to boot "locked and empty" instead, and any other init error aborted. A store that cannot be opened now stays shut (`zap_store_is_ready()` false; saves and loads refused). A device store, shadow cache or rule set written by a newer firmware (this one is a downgrade) is kept and left unloaded rather than wiped; an older schema is still migrated by wiping, as before. Host tests: zap_store G17, rule_store.
- **A device delete survives a power cut** (`zap_store_delete_device`, review 2026-09 CC-01). `nvs_commit()` is a no-op on IDF, so the erase-every-record-then-rewrite delete could lose the whole pool in its window. It now copies the last record into the freed slot, shrinks the count and erases the old tail key (three writes instead of rewriting the pool); `zap_store_init()` finishes a delete a restart cut short, and a load keeps one record per device. Host test G18.

- **No generic fill-ins for Aqara/Xiaomi devices** (`zhc_adapter`, `resolve_supplement`). The supplement adds generic OnOff / level / colour / battery / temperature / humidity / pressure / illuminance handling, with binds, reporting and reads, for any of those clusters a matched definition does not bind. Aqara/Xiaomi definitions now bind only where z2m does (embedded-zhc), so it would have bound and set up reporting z2m leaves alone, which a sleeping sensor never answers, and decoded OnOff or illuminance a second time on the generic scale, until the next reboot (nothing re-registers a device's clusters after one). Devices matched to the lumi registry get no supplement.
- `task_stacks.h`: `kTaskLua` mirrors `CONFIG_LUA_ENGINE_TASK_STACK_BYTES` (32 KB with the Lua C-stack limits) instead of a fixed 8 KB, so the P4 "Stack HWM" log reports TaskLua's real total and use.
- **Rule names are cut between characters, never inside one** (`simple_rules_add` / `simple_rules_update`), and a name stored cut by older firmware reads back whole (`rule_store_load` / `rule_store_load_all` trim the copy after the CRC check; `rule_store_trim_name()` in `rule_store.h`). The hub page sends names of any length and the slot keeps 23 bytes, so a 12-letter Cyrillic name ended in half a character: invalid UTF-8 in every `rule.added` / `rule.updated` / `rule.list` that carried it, which closes the cloud link and the hub-page tabs. No NVS migration: the next save writes the clean name. Host tests in `simple_rules/test/host` and `rule_store/test/host`.

### Added

- **`device_cmd_set_removed_hook(fn)`** (`device_cmd`, review 2026-10-24 PB-08): called once by a hard `device_cmd_remove`, after its sweep, so a core can drop the records it keeps per device itself (options, group-membership mirror). A soft remove does not call it: a rejoin keeps them.
- **`ZAP_DEV_FIX_BINDS` / `ZAP_DEV_FIX_CIE`** (`zap_common`, `ZapDevice.flags` bits 1 and 2): set once by zhac-wired-core's repair for review 2026-10-24 ZR-01 (binds and IAS CIE addresses made to the radio's factory address on a hub whose network address is pinned); each clears when that part of the repair is done. Nothing else reads them.
- **The device store and the shadow cache move to a `zhac_data` NVS partition** when the firmware has one (`zap_store`, `device_shadow`; review 2026-09 WC-04). On zhac-wired-core everything shared one 64 KB `nvs`, which the pool and the shadow filled at a few dozen devices, after which saves of devices, rules, settings and the password failed. The move copies the `zap_v0` and `zap_shadow` namespaces (clearing the "done" mark first, so a copy cut short is never taken for a whole one) and runs the store on `zhac_data`. On an update's trial boot the originals stay, so a rollback finds them; until the move is final a boot copies afresh from them once they changed since the copy (a trial's copy may predate a rollback, and the build can come back by USB without a trial). The move becomes final when the image is confirmed, through the new `zap_store_confirm_move()` (the firmware calls it when it marks the image valid) or at a boot that is not a trial: a "live" mark on `zhac_data`, beside the data, then "moved" on `nvs`. From then on nothing is copied over `zhac_data`, even if `nvs` cannot be read on a later trial boot or a second update comes before any plain reboot, and namespaces an older build leaves on `nvs` are erased (at a boot that is not a trial, so a rollback still finds them). A cut at any write leaves one complete copy. After the move an unusable `zhac_data` is never formatted: the store stays shut, and the shadow runs from RAM rather than refilling `nvs`. A downgrade to a build before this one shows no devices until the hub is updated again. `zap_store_data_part()` names the partition in use. Firmwares without the partition (main-core, mono) are unchanged. Host test G19 (update, rollback, re-update; a second update before a reboot; unreadable `nvs`; a re-copy cut short; leftovers); `zap_store` now requires `esp_partition` and `app_update`.
- **`zap_store_flag_get(key)` / `zap_store_flag_set(key)`** (`zap_store`): one-time marks kept in the device store's namespace, so they are copied, rolled back and reset with the device records (zhac-wired-core keeps its ZR-01 repair mark there).
- **Quiet mains devices are pinged, as zigbee2mqtt's availability does** (`zhc_adapter`, `zigbee_mgr` poll source). A device that keeps its receiver on (mains-powered, or the radio says it does not sleep) and has sent nothing for `CONFIG_ZHAC_PING_S` seconds (default 600, z2m `availability.active.timeout` 10 min; 0 = off) gets a read of Basic `zclVersion`, which is herdsman's `Device.ping()`. Its answer refreshes `last_seen`, so a light that never reports and is driven only by its own remote (a Tuya TS0505B on a MiBoxer remote's group) no longer shows "unreachable" after a day. An unanswered ping backs off as z2m's does: 1.5x, then twice as long each time (10, 15, 30, 60, 120 min …), up to a day; a warning is logged once per silence, and anything heard from the device starts over. One ping per 5 s tick at most, with a per-device jitter up to 30 s (z2m `max_jitter`). Pings go to the device's first endpoint that is not Green Power (`zhac_poll_device_t::ping_ep`). An undecoded Basic read response now logs at debug as a protocol frame instead of "(no match)". Policy in `meter_poll.hpp`, host-tested; not done from z2m: the 3 s second attempt, publishing offline, and re-reading the state on reconnect.
- **`EventType::DEVICE_SEEN`** (`event_bus`, payload: the ieee at `data[0]`) and **`zhac_adapter_register_seen()`** (`zhc_adapter`): a frame that ends a silence of at least `CONFIG_ZHAC_PING_S` (in practice an answered ping, which changes no state) calls the hook once; `zhc_shadow_bridge` publishes `DEVICE_SEEN`, so a platform can push the new last_seen as zigbee2mqtt does (zhac-wired-core sends `attr.bulk` with no attrs). `EventType::_COUNT` is now 14.
- **"No motion since" for any motion sensor** (`device_shadow`, z2m option `no_occupancy_since` with one interval): `device_shadow_set_no_occupancy_since(ieee, s)` makes the shadow publish the synthetic attribute `no_occupancy_since = s` once a sensor has said "no motion" (its own report or the hub's `occupancy_timeout`) and `s` seconds pass without motion, and `0` on the next motion, so an edge-triggered rule `ON hall#no_occupancy_since=300 DO …` fires once per quiet period. A repeated "no motion" report does not restart a running count. RAM only; the firmware persists the option. Policy in `no_occupancy_since.h`, host-tested.
- **A text value the hub writes shows at once** (`device_cmd`, `device_shadow_update_optimistic_text`): after a successful write of an enum the device reports as text (Tuya PIR `keep_time` "60"), the shadow takes the new text instead of keeping the old value until the device reports again, which a battery PIR never does by itself. Only for keys the device already reported as text.
- **`simple_rules_check(dsl, err, cap)`** (`simple_rules`): parses a rule as a save would (the 499-byte limit, then the parser) and stores nothing, with no `RULE_CHANGED`; for the hubs' `rule.check` (remote rules editing, spec 2026-10-05). Host test `test/host/test_check.cpp`.
- **Rule saves name every parse failure**: a missing ON, DO or ENDON, a bad trigger or action and too many actions now come back as "rule must start with ON", "missing DO", "missing ENDON", "bad trigger", "bad action", "too many actions (max 4)" instead of an empty or stale message, and an update of an unknown rule says "rule not found".
- **`color_hex` on every colour light.** The exposes list (hub page, cloud, Home Assistant MQTT) gains a `color_hex` row of type `color` for each definition that decodes colour (writable when it takes colour writes), and unknown colour lights accept colour writes. `zhac_adapter_color_state()` gives a light's colour and colour mode as the hub will publish them; `zhac_adapter_color_temp_sent()` gives the mireds a white write sends.

- **A colour or white pick shows at once, as the light will report it.** After a successful colour write (`color_hex`, Home Assistant's `color_xy` / `color_hs`, or a rule's `hue` / `saturation` / `color_x` / `color_y`) the shadow holds `color_hex` and `color_mode` as the converter's colour memory gives them: the colour at full brightness, so a picked `#34c759` shows as `#45ff74`, which is what the light's next report carries. A `color_temp` write holds the mireds actually sent (rounded, clamped to the light's range) and `color_mode` `color_temp`. The hub page, the cloud and the app update before — or without — a device report, and the report then agrees. A malformed colour, or black, is refused as "colour must be #rrggbb, not black" before anything is sent or stored.

- **A raw `dp_<id>` row goes away once the device's definition decodes that datapoint** (`zhc_adapter`, `zigbee_mgr` shadow bridge, `device_shadow`). While a Tuya datapoint is unmapped the hub shows it as `dp_<id>` and saves it with the device's state, so after a definition update the old raw value stayed on the States tab forever next to the new key (a Smart Air Housekeeper kept `dp_20 = 5` beside its new `formaldehyd`). After each decoded Tuya frame the adapter now asks the shadow to forget `dp_<id>` for every datapoint that embedded-zhc's `tuya::definition_decodes_dp()` says the definition maps, unless the frame still surfaced it raw. It goes through the existing shadow callback with the new kind `ZHAC_SHADOW_KIND_REMOVE` (0xFF, `zhc_adapter.h`); new `device_shadow_remove_attr()` drops the key from RAM and from NVS at the device's next sweep. Host tests: device_shadow G17, zigbee_mgr G12.

- **`zhc_adapter`: a write goes to the endpoint its converter names.** embedded-zhc's `TzConverter::endpoint` (surfaced as `TzDispatchResult::endpoint`) marks writes z2m makes on a fixed endpoint; `dispatch_and_send()` now sends them there instead of to the endpoint the caller passed. This is what lets an Aqara wall switch's per-button decoupled mode reach the right button (`operation_mode_right` → the right rocker's endpoint) and a legacy switch's genBasic write reach endpoint 1, whatever endpoint the UI or a rule asked for. Converters that name none (all others) are unchanged. The converter's endpoint also wins over an `endpoint_map` suffix or `default_endpoint` (no definition has both today). The Aqara "may I reset?" / "leave" answers need nothing new here: they go out through the configure write hook the RX path already hands converters. **Needs embedded-zhc `feat/aqara-fixes`** (`TzDispatchResult::endpoint`; this does not build against an older embedded-zhc): merge the two together and bump zhac-wired-core's `release-manifest.json` pins to both in the same step.

- **"No motion" interval by default for sensors that never report "no motion"** (`device_shadow`, `zhc_adapter`, `zigbee_mgr`). zigbee2mqtt gives such sensors the option `occupancy_timeout` (default 90 s; Aqara detection_interval + 2); embedded-zhc now carries it per definition (`PreparedDefinition::occupancy_timeout`). `zhac_adapter_occupancy_timeout_default()` returns it, `zhc_shadow_bridge` passes it to `device_shadow_set_occupancy_default()` with every occupancy report, and the shadow's existing TTL then synthesizes `occupancy = false` that long after the last motion, restarting on every new one. The user's own interval (`device_shadow_set_occupancy_timeout`, 0 = never) wins once chosen: `DeviceConfig::occupancy_timeout_set` (a former padding byte; a nonzero interval saved before it still counts as chosen). `device_shadow_get_occupancy_timeout()` / `device_shadow_occupancy_effective()` report the interval in force. Other sensors keep today's behaviour. Host tests: device_shadow G13, zigbee_mgr (bridge).

### Changed

- **`simple_rules`: a decimal trigger literal is in real units.** `ON dev#temperature>25.5` now means 25.5 °C. The parser used to round the literal to a raw int32 (26) and compare it with the ×100 reading (23.40 °C = 2340), so the rule fired at once and never re-armed. A number with a decimal point (`25.5`, `25.0`, `-3.5`) is now held ×100 with a new `RuleTrigger::lit_x100` flag. The matcher compares it with a `VAL_FLOAT` reading as is, and with a `VAL_INT`/`VAL_BOOL` reading ×100 (`brightness>99.5` holds at 100). An integer literal keeps its raw meaning exactly (`temperature>2500` = 25.00), so existing rules behave the same. A decimal literal that does not fit an int32 after ×100 (beyond ±21474836.47) is refused: `decimal literal '…' out of range`. Behaviour change: a stored rule that already had a decimal literal is re-read with the new meaning at the next boot (rules persist as DSL text in `RuleSlot.src`, and nothing migrates). One example is `level=2.5`, which used to equal 3 and now equals neither 2 nor 3. `sizeof(RuleTrigger)` / `sizeof(ParsedRule)` are unchanged: the flag fills padding. Strings, ON/OFF, `%value%` and the edge-trigger memory are untouched. Host tests: `test_condition_matrix` §6/§12, `test_edge_status` §4b.
- **`simple_rules`: `timer <n> 0` stops timer n** (Tasmota's `RuleTimer<n> 0`); it used to mean "fire in 1 ms". The motion recipe cancels its off-timer with it when motion returns. Stopping a timer that never ran does nothing and is not an action error.
- **`simple_rules`: a rule run by `Rules#Timer=` or `Time#Cron=` logs its "fired" line at DEBUG** (a `*/5`-second cron rule filled the log); device, MQTT, event and "Run now" runs stay at INFO. Status counters count all runs as before. The host `esp_log.h` shim now records each line with its level.
- **`simple_rules`: device-attribute rules fire on a change, not on every report.** A comparison (`#contact=1`, `#temperature>2500`) fires when it goes from not holding to holding; a bare `#attr` when the value differs from the last one. `action`, `click`, `event` and `scene` (button presses, cube gestures) and the bare `ON <device>` wildcard still fire on every report, and `Time#Cron`, `Event#`, `Rules#Timer=`, `Mqtt#`, `System#Boot` are unchanged. The per-rule memory (`ParsedRule::edge`, PSRAM, no flash writes) is seeded from `device_shadow` whenever rules are (re)loaded — boot, add, update, enable, the reload after a device rename, a trigger re-bound to another device — so none of those fires a rule; an attribute with no known value is "unknown" and its first matching report fires. Fixes a Tuya TS0203 contact sensor's 4-hourly `contact=1` heartbeat switching a socket on by itself. Rules that relied on repeats (a motion timer re-armed by repeated `occupancy=1`, a threshold publishing every report) now fire once per transition — see zhac-docs `RULES_DSL.md` "What changed". Host test `test/host/test_edge_status.cpp`; the host stubs gained a seedable shadow and a slot-keeping rule store. `device_shadow_get_attr()` now returns false before `device_shadow_init()` instead of taking a NULL mutex: the P4 main-core starts `simple_rules` first, and seeding a trigger written as an IEEE literal would have asserted at boot (host check in `device_shadow/test/host`).

### Added

- **`simple_rules`: rule status and "Run now".** Each run logs `rule '<name>' fired (<dev>#<attr>=<value>)` (INFO; DEBUG for timer and cron runs) and books runs since boot, the last run (monotonic, reported as epoch once the clock is set) and the last skip reason (`unchanged`, `condition_false`, `action_error:<verb>`), in RAM next to the parsed rule and kept across edits and reloads. `simple_rules_status()` reads them; `simple_rules_run_now()` runs a rule's actions at once with `%value%` = the trigger attribute's shadow value. Deliberately not in `RuleSlot` / the rule objects, which the cloud mirrors. Additive API: the dual-chip P4 and mono cores build unchanged.

- **`ha_bridge`: Home Assistant sensors for a hub's own metrics.** `ha::build_bridge_metrics()` emits diagnostic sensors on the hub's device (the one `ha::build_bridge` makes) — Uptime, CPU core 0, CPU core 1, Internal RAM free, PSRAM free, Devices — each reading its key from the JSON a firmware publishes on `<root>/bridge/metrics` with a `value_json` template; configs go to `<prefix>/sensor/zhac_bridge_<id>_<key>/config`, and an empty retained payload on each removes them. `ha::bridge_id()` turns a root topic into the hub's id (`home/zhac-garage` → `home_zhac-garage`), so a firmware's own hub entities attach to the same device; `ha_bridge` uses it too. Pure and host-tested (`ha_bridge/test/host`). zhac-wired-core publishes and retracts them from its metrics stream task.

- **Registry lookups are remembered** (`zhc_adapter`, `src/def_memo.hpp`): the adapter's `find_definition()` keeps its last 64 `(modelId, manufacturerName) → definition` answers, misses included, in PSRAM (~4.6 KB) behind a leaf mutex. The merged registry never changes after `zhac_adapter_init()`, so an answer never goes stale. `device.list` labels, Home Assistant discovery, the device page (`build_exposes_json`, two lookups) and `resolve_supplement` stop walking the ~5,500 definitions for a device already looked up: the owner's 17-device list drops from 86,657 definition visits per call to 0 after the first. This more than pays for the slower cold walks with definitions in flash. Keys over 32 characters and null arguments bypass the memo; nothing is remembered until the registry is complete (the P4 serves HAP before `zhac_adapter_init()`). Host test: `zhc_adapter/test/host` `def_memo`.

- **Meter polling** (`zhc_adapter`, `src/meter_poll.{hpp,cpp}`): devices whose definition sets `meter_poll` and that are mains-powered (or of unknown power source but not sleepy) get haElectricalMeasurement / seMetering read every `CONFIG_ZHAC_METER_POLL_S` seconds (new `zhc_adapter` Kconfig, default 60, 0 = off). One 5 s tick on the existing `TaskZhcWake` task, per-IEEE staggered first poll, at most 2 devices per tick, run after the wake-queue flush; a read that could not be sent waits a full interval and warns once per failure streak; reads go out through the configure read hook (both radios already register one) and the Read Attributes Responses decode like reports. The device list comes from the new `zhac_adapter_register_poll_source()` hook, served by `zigbee_mgr/zhc_shadow_bridge.cpp` from the device pool on both the ZNP and the esp-zigbee builds; removed devices drop out on the next scan and at once via `zhac_adapter_fallback_clear` / `invalidate_def_cache`. Host tests: `zhc_adapter/test/host` `meter_poll`, `zigbee_mgr` G13.

- `zap_common/zhac_task.h`: `zhac_task_create[_pinned]` / `zhac_queue_create|delete` park task stacks and queue storage in PSRAM on builds that execute from PSRAM (`CONFIG_SPIRAM_XIP_FROM_PSRAM`, today the S31 wired core), plain `xTaskCreate`/`xQueueCreate` elsewhere. `event_bus`, `simple_rules` (cron), `device_shadow`, `zigbee_mgr` (zcl/identity/configure/interview), `rule_store` + `zap_store` flush tasks use it. Internal DRAM on the S31 was exhausted ~10 s after boot (mqtt_client task creation failed).
- **`event_bus_pump_run()`: the pump sleeps until a publish.** The three firmware pumps
  polled every event type every 20 ms, walking ~40 subscriber queues fifty times a second; on
  the wired hub that was 22 % of core 0 while idle (`diag.tasks` named it). Publish now wakes
  the pump task by notification and it drains until quiet, with a one-second sweep as a safety
  net and to keep the P4's task watchdog fed.

- **`sys_tasks.h`: per-task CPU share, core, priority and stack headroom** (zap_common,
  header-only). Measured between two calls, wrap-safe on the 32-bit run-time counters; behind
  the new `diag.tasks` WebSocket command on the wired and single-chip builds.

- **`mqtt_gw_cfg`: the local MQTT client's settings in one place.** NVS-backed
  (`mqtt_cfg`: enabled, broker URL, root topic, client id): `mqtt_gw_cfg_boot()` loads and arms
  at boot, `mqtt_gw_cfg_apply()` persists and applies a Settings write, `mqtt_gw_cfg_fill_status()`
  reports (credentials stripped, strings checked to be printable ASCII). Moved out of the wired
  build's glue so the single-chip build shares it.

- **`ntp_cfg_init()` is documented as a call for after the network stack exists** (after
  `eth_start` / `wifi_start`): it runs in the TCP/IP thread and asserts before `esp_netif_init`,
  which boot-looped the wired hub on its first live boot.

- **Home Assistant: colour lights and worded locks.** A light with `color_x` / `color_y`
  (or a `color_xy` expose) gets `xy_state_topic` / `xy_command_topic` on the `color_xy` pair,
  one with `hue` / `saturation` (or `color_hs`) the `hs_*` topics on `color_hs`; the single
  axes stop appearing as number entities. A lock that takes `LOCK` / `UNLOCK` on `state` and
  reports a worded `lock_state` becomes a **lock** entity (payloads `LOCK` / `UNLOCK`, states
  `locked` / `unlocked`). Host suite: 180 checks.

- **Devices with only a Tuya datapoint map get exposes.** `zhac_adapter_build_exposes_json`
  used to answer `[]` for the 666 generated Tuya / Moes definitions that ship no expose table,
  so the web UI showed no controls and Home Assistant no entities. It now derives the table
  from the datapoint map (`tuya::exposes_from_dp_map` in embedded-zhc): types and enum labels
  are exact, access and units are a guess by key name.

- **Home Assistant: climate, cover, lock, fan and event entities; battery devices go
  unavailable.** `ha_discovery` composes a **climate** entity from `local_temperature` + a
  writable heating setpoint (modes filtered to Home Assistant's hvac words, presets, a
  heating/idle action from `running_state`, fan speeds), a **cover** from `position` and/or an
  `OPEN`/`CLOSE`/`STOP` state (+ tilt), a **lock** from a writable on/off `lock_state`, a **fan**
  from `fan_state` or a `fan_mode` list with `off` (other speeds as presets), and an **event**
  from `action` (fires on every press; `ha_bridge` publishes that key without retain so a
  restart does not replay the last press). Battery devices (ZCL power source, or a `battery`
  expose) get a second availability topic `<root>/devices/<IEEE>/availability` with
  `availability_mode: all`; `ha_bridge` flips it to `offline` after 25 hours of silence and
  back on the next report. `HaDeviceSnapshot` gained `battery_powered`. Host suite: 167 checks.

- **`device.get` carries the power source** (`ps`, as `device.list` already did), so the
  dual-chip S3's Home Assistant glue can tell battery devices apart.

- **`device_cmd`: the one attribute-set path.** `device_cmd_set_attr(ieee, ep, key, value)`
  does what every transport used to do on its own and slightly differently: copy the device's
  identity under the pool lock and release it before the radio, send bool / integer / decimal /
  string to the converter as such, mirror the result into the shadow (`state` → VAL_BOOL,
  integers → VAL_INT, decimals → VAL_FLOAT ×100, strings → nothing), and answer with one of
  four results whose words the UI already knows. `device_cmd_value_from_json` parses the JSON
  `value` the way all transports must. Host contract suite pins 28 checks. The rule engine's
  `zigbee.set` / `zigbee.toggle` go through it; so do wired and mono REST, WebSocket, MQTT and
  collection fan-out, and the P4's HAP handler and Lua. Architecture review A7, first cut.

- **`device_cmd`, second cut: rename, permit join, remove.** `device_cmd_rename` validates
  once for every door (1–29 bytes, no quotes, backslashes or control characters: `device.list`
  rows are built with `snprintf`, so one quote used to blank the Devices page), persists at
  HIGH priority and calls a hook the firmware registers at boot (rules re-resolve names; the
  wired build also tells Home Assistant). Before, only the wired WebSocket validated and only
  the P4 reloaded the rules. `device_cmd_permit_join` clamps 255 (open forever) to 254 on every
  core and keeps the one deadline that `zigbee.permit_join.status` reads, so REST and WebSocket
  agree. `device_cmd_remove` is one contract: soft = ask the device to leave and tombstone it
  (hidden from lists, name kept for a rejoin, persisted); hard = leave, then wipe the pool slot,
  shadow, converter caches and the stored row, every step idempotent, and both publish `DEVICE_LEAVE` so the web UI drops the row,
  Home Assistant retracts the entities and the rules re-resolve. Before, the wired and mono
  soft delete only dropped the pool entry (the device stayed joined and came back on the next
  report or reboot) and neither told it to leave. The ops live in `device_cmd_ops.cpp` so the
  rule engine's host suite links only the attribute path. Host contract suite: 64 checks.

- **`RULE_CHANGED` event.** `simple_rules_add` / `_update` / `_enable` / `_delete` publish
  `EventType::RULE_CHANGED` (`RuleChangedEvent { rule_id, change }`) on success, whichever
  door called them. The wired and mono WebSocket bridges build their `rule.added` /
  `rule.updated` / `rule.deleted` pushes from that one event instead of pushing by hand in each
  WebSocket handler, so a rule edited over REST (or restored from a backup) now reaches open
  tabs and the cloud relay too. Architecture review A7, last cut.

- **`ntp_cfg` takes the router's time server.** With no server named, `ntp_cfg_init()` (called
  before the first DHCP lease) lets lwIP ask for one (DHCP option 42, slot 0) and keeps
  `pool.ntp.org` as the fallback in slot 1; a server the owner names switches the router's
  offer off. `ntp_cfg_dhcp_server()` reports the offer in use, and every lease re-applies the
  list (a lease rewrites it). A hub on a network without internet access now keeps its clock
  across power cuts with no configuration at all, when the router serves time.
- **`device.list` rows carry `model_id` and `known`.** `known` says whether a definition
  matched; the web UI's "Add a device" panel reads it instead of guessing from `model`, which
  falls back to the raw id.
- **`zigbee.set` / `zigbee.toggle` / `publish` / `event` / `script.run`: an argument that does
  not fit its field is refused with a message** ("attr key too long", "topic too long", …)
  instead of being cut so its tail became the next argument. `log` text alone is still cut,
  so rules saved on older builds keep loading.

- **A float in the send API.** `zhac_adapter_send_float(double)` hands a decimal to the
  device's converter as `zhc::ValueType::Float`, which scales it itself; `zhac_adapter_send_number`
  sends an integral value the integer way it always did and a fraction as a float. The HAP
  `SET_ATTRIBUTE` frame carries a decimal as `fval` next to the rounded `val` (a P4 without it
  writes the integer, as before). The rule engine's `zigbee.set` accepts a decimal literal
  (`21.5`) and mirrors it into the shadow as `VAL_FLOAT` ×100. Ends the dual-chip truncation
  of a 21.5 setpoint to 21 and the wired/mono refusal of any decimal.

- **`zap_common/zap_setup_window.h`**: the ten-minute first-claim window after power-on
  (`kZapSetupWindowS`, `zap_setup_secs_left()`), shared by the wired and dual-chip auth
  paths so they close set-up at the same moment.

- **`ntp_cfg`**: which time server SNTP asks, and starting it. A hub on a network without
  internet access can be pointed at a local server, which is the only way its clock comes back
  after a power cut without someone opening the web UI. The host is validated by `zap_clock.h`,
  persisted in NVS `sys_cfg/ntp_server` and applied without a reboot; all three firmwares use it
  instead of their own SNTP start.
- **`zap_common/zap_clock.h`**: when the clock counts as set (2020 or later) and which times a
  client may supply. The cron guard and every firmware's `time.set` use it, so they agree.
- **`ha_bridge` — Home Assistant MQTT discovery.** Off by default; on from Settings. Builds a
  retained discovery config per entity from a device's exposes (dimmable lights, switches,
  binary sensors with device classes — `contact` inverted to HA's door semantics — numbers,
  selects, sensors with unit/device/state class), keeps a retained per-attribute state topic,
  and turns `<root>/devices/<IEEE>/<key>/set` into attribute writes. Remembers what it
  published so removed devices, and turning discovery off, retract their entities. The
  builder (`ha_discovery.cpp`) is pure and host-tested.
- **`mqtt_gw`: the real client on non-S3 single-chip builds.** A project sets the build
  property `ZHAC_MQTT_GW_LOCAL_CLIENT`; the wired P4/S31 build used to link the HAP shim,
  so MQTT silently did nothing there.
- **`mqtt_gw_publish` returns whether the message was queued**, so bursts can back off.
- **`HapSetAttrReq::sval`** — an optional string value on `SET_ATTRIBUTE` (`"sval"` in the
  JSON; older peers ignore it) so enum options reach the P4's converter as text.

### Fixed

- **"Last seen" hours or days old after a reboot** (`zap_store`, `device_shadow`). The radio updates `ZapDevice.last_seen` in RAM on every frame, while the 522 B device record reaches flash only with other changes, so a reboot reloaded last_seen as of that rewrite (typically 300 s after the previous boot). The shadow's `_last_seen` copy never came back: `device_shadow_restore_from_pool()` put it on a stack copy handed to `zap_store_mark_dirty()`, which keeps only the IEEE and later saved the live record, so its one effect was rewriting every device record 300 s after each boot. Now:
  - `zap_store` keeps last_seen in a side-car blob `lseen` in `zap_v0` (12 B per device), written by the flush task every 10 min when a value changed and by `zap_store_flush_now()` (shutdown handler, OTA); `zap_store_load_devices()` raises each record to it, never lowers it. New `zap_store_save_last_seen()`. A value taken before the clock was set is never written. For 18 devices one save is ~9 NVS entries (288 B), at most ~41 KB a day. A hard reset loses at most 10 min.
  - `device_shadow_restore_from_pool()` takes `ZapDevice*` and raises `last_seen` in place to the persisted `_last_seen` when that is newer; the per-boot rewrite of every record is gone (~11 KB of NVS writes per boot).
  - `device_shadow_process()` no longer writes `_last_seen` while the clock is not set (1970-based values after a power-on overwrote real ones).
  - New `device_shadow_flush_now()` writes the attribute states the sweep (one write per device per 300 s) has not written yet. Register it as a shutdown handler: a graceful restart or OTA used to drop up to 5 min of state changes per device. zhac-wired-core does; the P4 main-core and the mono core should add `esp_register_shutdown_handler(device_shadow_flush_now)`.
  - Host tests: zap_store matrix G14–G16, device_shadow G14–G16. The zap_store host harness builds again (queue and pinned-task shims for `zhac_task.h`).
- **Home Assistant bridge could run out of stack**: the `ha_bridge` task's 8 KB stack had only 368 B left at its high-water mark on the S31, because the host's device callback (the wired core's `with_device()`, ~3.6 KB of frame) runs on it under the publish path. The stack is now 12 KB; it lives in PSRAM, so internal RAM is unchanged.
- **`zhc_adapter` answers a Tuya MCU's gateway-status query (0xEF00 cmd 0x25), so LCD sensors no longer show
  "connection lost".** z2m's `tuyaBase` answers every such query with payloadSize 1 and status 1 (`01 00 01`,
  connected). ZHAC never answered and logged the query as debug-level protocol noise. The time request
  (cmd 0x24) is now answered for every device z2m answers it for, not only the few definitions that set
  `tuya_time_start` by hand. The epoch comes from embedded-zhc's `zhc::tuya::time_start()`: the definition's
  field, else z2m's timeStart fingerprints. Both answers go to the endpoint the request came from, as in z2m,
  and are built in `src/tuya_mcu.hpp`, which has no ESP-IDF dependency. Host test `tuya_mcu` feeds it the
  device's request frames and checks the reply bytes: UTC and local seconds in the 1970 and 2000 epochs, in
  summer and in winter. Needs embedded-zhc with `zhc::tuya::time_start()`.
- **`zhc_adapter` numbers every Tuya write.** A dataRequest / sendData (0xEF00 cmd 0x00 / 0x04)
  carries its own 2-byte sequence after the ZCL header and the library writes a constant 1; z2m
  and ZHA give each command a fresh one, and a Tuya MCU may take a repeated number for a repeated
  command (a Saswell valve given five schedule days in one Save did not apply them as sent).
  Each command sent through `dispatch_and_send` is now logged as `[zhc-send] <ieee> key=value ->
  ep cl len`, so what a UI or rule asked for is on the console next to what the device reports.
- **Settings sent to a sleeping device are no longer lost.** A battery device (a Tuya radiator
  valve checks in every ~20 min) only collects frames the coordinator holds for it for ~7.7 s,
  so a Configure's Tuya DATA_QUERY or a setpoint/schedule write usually expired unseen and the
  device never answered. `zhc_adapter` now holds idempotent frames for such devices (Tuya
  setData/setDataResponse/dataQuery on 0xEF00, ZCL Write Attributes) and resends them when the
  device next transmits: a write until the device reports that key (at most 3 times, at least
  10 s apart), a query once, nothing older than an hour, 16 frames at most. Resends run on a
  small task (`TaskZhcWake`) so frame callbacks never wait on a delivery confirm. Backends say
  which devices sleep through the new `zhac_adapter_register_sleepy()`; `zigbee_mgr`'s ZNP
  bridge uses a battery power source. Policy in `src/wake_queue.{hpp,cpp}`, host test in
  `zhc_adapter/test/host`.
- `zigbee_mgr` host harness builds again: its FreeRTOS stub lacked `TaskFunction_t` (used by
  `zhac_task.h`) and the task-notification calls of the event-bus pump.
- `zhc_adapter` answers a Tuya MCU time-sync request (0xEF00 cmd 0x24) the way z2m's `tuya.onEvent({timeStart})` does -- UTC + local seconds, big-endian, in the def's `tuya_time_start` epoch, only once NTP has set the clock. Nothing on any core answered before; a Saswell TRV asked every minute and its weekly schedule ran on a wrong clock. Also: a matched frame that decodes to no keys now logs its cluster/command/length instead of a bare "matched, 0 keys".
- `zhc_adapter`: write-attributes (0x04) and configure-reporting (0x07) responses are protocol frames, logged at debug like the default response, not as "(no match)".
- `zigbee_mgr` configure-reporting builder: 5–8 byte analog attribute types (u40/u48/u56/u64/double) get a reportable-change field of the right width instead of being refused (seMetering energy on Tuya plugs).
- `rule_store_mark_dirty`: the direct-save fallback (writeback not started) now logs an error when the save fails instead of dropping the rule silently; the wired and mono cores had never initialised the store and nothing said so.
- **`zigbee.set` with an attribute key of 20 or more characters mis-parsed silently.** The key
  field held 19 characters, so `zigbee.set valve current_heating_setpoint 21.5` kept
  `current_heating_set` as the key and `point` as the value, and the rule saved without a word.
  The field now holds 31 characters (every registered key fits) and a longer key, or a device
  ref over 31, is refused at save time with a message.

- **Scheduled rules fired at the wrong time on a hub whose clock was not set.** No ZHAC
  board has a battery-backed clock, so until SNTP (or the S3's TIME_SYNC, on the P4) sets it
  the time counts from 1970 at power-on, and `Time#Cron=0 0 7 * * *` fired seven hours after
  boot. `simple_rules` now holds cron rules and Lua cron handlers until the clock reads 2020
  or later, and logs when it starts and stops waiting.
- **`Mqtt#` rule triggers were capped at 19 characters** (and cron expressions, event names
  and timer refs with them): the trigger's secondary key was 20 bytes, so every
  `<root>/devices/...` topic the cookbook's MQTT section uses was rejected with "mqtt topic
  too long". Now 64, the size of an inbound MQTT event topic. `ParsedRule` stays in PSRAM,
  well under its 2048-byte assert; the boundary test moved to 63/64.
- **`mqtt_gw` client id on chips without Wi-Fi** fell back to the fixed `zhac`, so two
  wired hubs on one broker kicked each other off; it now falls back to the base MAC.
- **Rules never fired for devices named with 20 to 29 characters.** A trigger kept only the
  first 19 characters of a friendly name, so "Living room ceiling light" never matched its
  device and the rule stayed inert with no error. The trigger now holds the full 29, and a
  longer name, which no device can have, is a parse error.
- **`event_bus_subscribe()` before `event_bus_init()` is now refused.** It used
  to "succeed" — `bus_lock()` tolerates the not-yet-created mutex — and the
  subscription was then wiped by `event_bus_init()`, leaking the queue and
  silently orphaning the handler. That is exactly how the P4's Lua event bridge
  went dead (see zhac-main-core). The call now logs an error and returns
  `EVENT_SUB_INVALID`; the host test asserts it. (Review 2026-09, MC-01.)

### Added

- **ZCL Get Group Membership readback (native-groups inc 2b).**
  `zigbee_zcl_get_group_membership` reads a device's ACTUAL ZCL group table
  (Groups cmd 0x02) via a single-shot AF_INCOMING waiter keyed on src_nwk +
  cluster 0x0004 + the ZCL tsn — mirroring the interview genBasic read; the
  interceptor is wired into `on_af_incoming_msg`. New HAP message types
  `GROUP_MEMBER_QUERY` / `GROUP_MEMBER_LIST` (0x16/0x17) + `hap_json_decode_group_query`
  carry the S3↔P4 request/response.

- **zigbee_mgr — `zigbee_zcl_identify` (Identify cluster 0x0003 cmd 0x00).** Sends
  a ZCL Identify with a duration so a device blinks/beeps; used by the Collections
  command fan-out's Identify button.

- **zigbee_mgr — ZCL Groups (0x0004) membership send: `zigbee_zcl_group_add` /
  `zigbee_zcl_group_remove`.** Add/remove a device endpoint's native ZCL group
  membership (Add Group cmd 0x00 / Remove Group cmd 0x03) via the existing
  `af_data_request` builder. A device that is a member of group N obeys any
  command sent to N — including the groupcasts a hardware zone-remote emits
  (MiBoxer FUT089Z: zones 1-8 = groups 101-108), so lights respond to the remote
  directly, gateway-independent. Delivery-confirmed only; authoritative state
  (Get Group Membership) is a later increment. Part A of the native-groups
  design (`extra/docs/NATIVE_ZCL_GROUPS_DESIGN.md`). **HW-test-pending.**

- **simple_rules — value expressions in rule actions (Tier 2).** The `<value>` of
  `zigbee.set` and the `<payload>` of `publish` now accept an integer expression
  over `%value%` — `!%value%` (invert), `%value%/100` (scale), `(%value%*10)/3+5`
  (full arithmetic: `+ - * / %`, parens, unary `-`/`!`, C precedence, spaces
  allowed) — so one rule replaces the two-rule sensor→actuator pattern
  (`ON door#contact DO zigbee.set lamp state !%value% ENDON`). New pure TU
  `expr_eval.{h,cpp}`: non-recursive shunting-yard compiled ONCE at rule-add into
  RPN bytecode (hard caps: 48 chars / 12 ops / paren depth 6 → rejected at save
  with a readable error), evaluated per fire on a fixed 8-slot stack — no heap,
  no recursion, no per-fire parsing; all arithmetic int64-then-clamp-to-int32 (no
  UB). Literal `/0` rejects at save; a runtime zero divisor or a non-numeric
  trigger value skips the action with a warning (nothing sent, shadow untouched).
  Legacy literal + bare `%value%` values are byte-identical (compat pinned).
  `ParsedRule` is transient (PSRAM, rebuilt from `src`) → zero NVS impact.
  Tests: 60-assertion evaluator matrix under ASan+UBSan incl. a 20k-input fuzz
  loop, +10 parse-level and +7 end-to-end assertions (suite 9/9). Docs:
  `zhac-docs/RULES_DSL.md` §Value substitution & expressions. **HW-test-pending**
  (rule engine runs on the P4 — reflash + live-rule check). Follow-up: mirror the
  caps in the cloud `AutomationValidator` (private repo).

### Fixed

- **hap_session — remove the stale-behind high-water dedup arm that wedged
  device.list / device.get / set-attribute under heavy sensor traffic.** The
  receive-side duplicate filter had a second arm that dropped any `NEEDS_ACK`
  frame more than `2×WIN_SIZE` (32) seqs behind a monotonic high-water. Because
  the HAP seq space is a SINGLE uint16 counter shared by all frame types, a
  chatty device's `NO_ACK` `BULK_STATE_UPDATE` reports (~6/s from a Tuya air
  sensor) raced the high-water far ahead; a genuinely-fresh `NEEDS_ACK` reply
  (e.g. a `DEVICE_LIST` page) whose first transmit was lost then arrived on
  retransmit carrying its original, now-far-"behind" seq — the arm mis-classified
  it as a stale duplicate and dropped it WITHOUT dispatch, so the S3 roundtrip
  waiter timed out (5 s) while the P4 retransmitted the reply 5× and declared the
  link dead. Reproduced on hardware by creating a group in the web UI (a
  coincident device.list refresh) — groups themselves are S3-local NVS and send
  no HAP frame, so they were not the cause. On a shared counter no finite
  threshold separates "fresh but late" from "ancient dup", so the arm was unsound:
  dedup is now the exact `(seq,type)` `SEEN_RING` (64 entries) ONLY, which already
  exceeds the peer's 16-frame retransmit window. Trade-off: a duplicate evicted
  from the ring (needs >64 distinct `NEEDS_ACK` frames inside one 5 s retransmit
  window — unreachable for the rare reply/control types) degrades to a harmless
  double-dispatch, never a link wedge. Removing the arm also subsumes the earlier
  uint16-wrap high-water fix (`v2026061401`). The flaw sat in the shared,
  type-agnostic RX path, so it affected EVERY `NEEDS_ACK` request/reply type
  (GET_DEVICES/DEVICE_LIST, DEVICE_INFO, SET_ACK, and all S3→P4 requests) — the
  single removal fixes them all. Host suite updated (a fresh far-behind frame is
  now dispatched; SYNC-reset re-proved via the ring); IDF Unity cases reworked off
  the removed high-water. **HW-test-pending** (reflash both cores; soak with a
  chatty sensor + repeated device.list).

- **zhc_adapter — stop overwriting the decoder's manufacturer-aware cluster name
  (CODEX M-01).** `decode_frame()` sets `DecodedMessage::cluster` via the
  manufacturer-aware `cluster_name(id, mfg_code, mfg_specific)`; the adapter then
  overwrote it with the id-only `cluster_id_to_name(id)`, erasing
  manufacturer-specific resolution and mislabelling colliding cluster ids so the
  wrong converter (or none) claimed the frame. The overwrite is removed — the
  decoder's classification is the single source of truth.
- **zigbee_mgr — Basic interview response race + atomic interview state
  (CODEX M-02).** The ZNP RX task copied a matching Basic-cluster response into
  the shared `s_basic_buf` and gave the semaphore without disarming
  `s_basic_expect_nwk`, so a second matching report could overwrite the buffer
  before the interview task parsed it. The handler now claims the wait
  single-shot (atomic CAS to 0xFFFF) before writing, mirroring the generic
  `wait_rsp` path. `s_basic_expect_nwk`, `s_active_interview_ieee` and
  `s_active_interview_nwk` are now `std::atomic` (a 64-bit `volatile` read on the
  32-bit target could tear).
- **ODR + null-contract smells.** `DirtySlot` in `zap_store_flush.cpp` and
  `rule_store_flush.cpp` were external-linkage types with different layouts (a
  One Definition Rule violation) — both are now in anonymous namespaces.
  `hap_json_encode_device_info_full()` checked `!dev` only *after* calling the
  inner encoder that dereferences `dev`; the guard is moved ahead of the call.
- **simple_rules — an unresolved rule device name is inert, not a wildcard
  (CODEX H-03).** The matcher applied the device filter only when
  `trigger.ieee != 0`, so a friendly name that never resolved (typo, renamed, or
  not-yet-paired device) matched attribute events from **every** device — a
  typo in one rule could actuate an unrelated light/lock/script. A DEVICE_ATTR
  trigger now fires only on its resolved device (`ieee == 0` → no match). The
  resolver re-resolves by name on every pass (dropping stale bindings when a
  device is removed or re-paired) and logs a diagnostic for an unresolved name;
  friendly-name triggers are also re-resolved on `DEVICE_JOIN`/`DEVICE_LEAVE`.
  The host test that pinned the old wildcard behaviour is inverted.
- **device_shadow — optimistic (command-driven) state changes now reach the S3
  gateway + cloud.** `device_shadow_update_optimistic()` used to write only the
  cache and emit no event, so for a no-report device (Tuya LED driver, which
  sends no attribute report after a command) the new state never propagated past
  the P4 cache — the cloud webUI stayed stale while a self-reporting device
  (e.g. a socket) updated fine. It now publishes a new `EventType::SHADOW_OPTIMISTIC`
  event carrying the same `ZclAttrEvent` payload: the HAP forwarder relays it to
  the S3 gateway → local webui + cloud, while the rule engine (which subscribes
  to `ZCL_ATTR` only) ignores it, so an unconfirmed optimistic value never
  self-triggers automations. `publish_staged()` gained a `type` parameter;
  `EventType::_COUNT` is 12. Host test G2b (device_shadow) probes the emit via a
  synchronous subscriber filter. Pairs with the main-core `hap_dispatch`
  subscription. **HW-test-pending** (P4 reflash + on-device cloud check).
- **simple_rules — boot stack overflow on the P4 main task (regression from the
  Tier-2 expression work above).** Embedding `ExprProg` by value in each of
  `RuleAction`'s four slots grew `ParsedRule` to ~0.9 KB. `reload_locked()` staged
  each rule in a *stack-local* `ParsedRule` before copying it into the PSRAM pool,
  and that reload runs on the 3584-byte ESP-IDF main task at boot — so the fatter
  struct, plus `dsl_parse`'s own frame, overflowed the stack and panicked
  (`***ERROR*** A stack overflow in task main`). `reload_locked()` now parses
  straight into the PSRAM pool slot (the pattern F47 already used for the 34 KB
  `slots` scratch), keeping the large transient off the main stack; a
  `static_assert(sizeof(ParsedRule) <= 2048)` guards future growth (the fire-path
  snapshots run on the 8 KB `kEventBus`/`kRuleCron` tasks and were never at risk).
  No behaviour change — host suite 9/9. **HW-test-pending** (P4 reflash must boot
  clean). Corrects the "zero-impact" note above: the pool is PSRAM, but the parse
  had still been staging through a stack local.

### Testing

- **znp_driver — host coverage via a UART stub.** New `test/host/` covers the
  host-tractable ZNP/MT transport layers: the MT wire codec (`znp_mt_fcs`,
  `znp_mt_encode`, the streaming byte-parser — encode↔parse round-trip incl.
  empty / 250-byte max, garbage-skip + resync, bad-FCS drop + `bad_frames` stat,
  truncation, over-length LEN, doubled-SOF), the `znp_is_expected_srsp` +
  wire-key-redaction predicates, AREQ dispatch (match / multi-subscriber /
  no-match), the confirm ring (ring-full=16 + `-1` sentinel, synchronous confirm
  delivery via an injected AF_DATA_CONFIRM, timeout, wrong-tid, short-payload),
  and the `znp_state` stat/state machine. 74 assertions. The worker-task
  SREQ/SRSP round-trip + RX/UART pump are integration-shaped (the RX task doesn't
  tick on host) and skipped — the recording UART stub is in place to add them
  later. No behaviour change. **Found (not fixed — flag for triage):
  AREQ-subscription doc/impl mismatch** — `znp_transport.h` +
  `znp_areq_dispatch.cpp` docs say multiple handlers for the same `(cmd0,cmd1)`
  "all fire," but the implementation dedups by key (last-registered wins); the
  test pins the real last-wins behaviour.
- **zigbee_mgr — host coverage via a mocked ZNP transport (largest component,
  4169 LOC).** New `test/host/` mocks the ZNP seam (`znp_sreq*` /
  `znp_register_areq` / `znp_confirm_*` at the MtFrame level — programmable SRSP +
  AREQ injection) and links the 12 real zigbee_mgr TUs + event_bus / zap_store /
  device_shadow over the reused NVS/esp/freertos stubs. 197 assertions:
  **zigbee_pool** fully (add / find_by_ieee / find_by_nwk / swap-compaction
  remove / capacity / recursive lock / mark_dirty nwk-reindex); **zcl_commands**
  fully — every builder (on/off, level, color-temp, permit-join, bind/unbind,
  leave, read, write, configure-report, cluster-command incl. flags, tuya,
  miboxer, default-response) asserted against the exact recorded MtFrame, plus
  SRSP-status / no-SRSP / MAC-confirm-timeout / null-input failure gates;
  `restore_persisted`; and the **state machine** (scripted init ladder →
  coordinator IEEE, device-join / rejoin / ZDO-leave AREQ → pool, post-init reset
  → `crashed()`). FreeRTOS-worker-driven paths (configure-queue drain, deferred
  interview read ladder, zcl-attr decode task) don't tick on host and are covered
  at their synchronous surface only. No behaviour change; `-Wno-*` / `-include
  cstddef` scoped to the production TUs via `set_source_files_properties` (test +
  stubs stay strict). Noted: `zigbee_mgr.h` uses bare `size_t` without
  `<cstddef>` (latent host-portability nit); confirmed the no-blind-retry fix on
  MAC-confirm timeout; characterized the `mark_dirty` nwk-index hazard.
- **device_shadow — host coverage (2 TUs over the shared NVS harness + real
  event_bus/zap_store).** New `test/host/` covers the per-device shadow:
  optimistic write → `get_attr`/`get_attrs` round-trip (INT/BOOL/FLOAT),
  multi-key/multi-device isolation, in-place overwrite, `set`/`get_config` +
  occupancy/debounce/throttle setters, find-only vs find-or-create semantics,
  `clear_attrs` vs `remove`, the `shadow_pipeline` (upsert incl. STR, filter-drop,
  `_last_seen`, debounce buffer→flush, occupancy-timer arm/disarm) + the pure
  pipeline helpers, and persistence (config write-back, `restore_from_pool`
  rehydration, CRC-guard rejection of corrupt blobs). 82 assertions.
  Timer-service-driven firing (occupancy-TTL, debounce flush, sweep NVS write)
  isn't host-runnable and is covered at the arm/disarm bookkeeping level only. No
  behaviour change. (Noted: `update_optimistic`/`set_occupancy_timeout` are
  find-only while `set_config`/`set_debounce`/`set_throttle` are find-or-create —
  a mild API asymmetry.)
- **hap_session — reliability-layer host test.** New `test/host/` (controllable
  virtual clock + mock transport callbacks, no ESP-IDF) covers the HAP session
  layer: send + monotonic seq allocation (never 0, wrap-skip), NEEDS_ACK
  windowing vs NO_ACK/SYNC bypass, ACK echo, dedup (duplicate seq → dispatched
  once, re-ACKed), the retransmit ladder (1 retx / `ACK_TIMEOUT` × `MAX_RETRIES` →
  `on_link_dead`), ACK-clears-window, `reset_link`, SYNC → `on_sync` + dedup
  reset, sliding-window capacity, and the wrap-aware high-water dedup (pins the
  `device.list`-wrap fix). 59 assertions. No behaviour change. (Note: `reset_link`
  preserves the outbound seq counter + dedup ring — it does not emit SYNC; that
  lives in the transport layer above.)
- **zap_store — host coverage (reuses the rule_store in-memory NVS harness).**
  New `test_zap_store_matrix` (the existing host test only mirrored two predicates
  and didn't link the component) links the real `zap_store.cpp` +
  `zap_store_flush.cpp` against the shared in-memory NVS stub. Covers save/load
  fidelity, in-place rewrite (no slot growth), multi-device slot allocation +
  swap-with-last delete compaction, the `ZAP_MAX_DEVICES` ceiling, `load_devices`
  guards, CRC32-corrupt skip, schema-version mismatch wipe, and the writeback
  cache (immediate fallback + deferred `flush_now`/`flush_device`). 47
  assertions. No behaviour change. (Noted: `delete_device` clears the in-RAM IEEE
  index unconditionally, even on a not-found delete — benign.)
- **tg_gw — Telegram gateway host test.** New `test_tg_gw_matrix` (the existing
  host test pinned only two helpers) covers the P4 accept-gates
  (`settoken`/`setchat`/`send` null/empty/length boundaries + optional
  chat/parse_mode overrides), cross-core token-cap agreement (F8-T19), the S3
  send-compose path (chat selection, URL + JSON body ±parse_mode), the parse_mode
  whitelist as S3's second gate, and `json_escape` edge cases. 62 assertions. No
  behaviour change. (Noted, not fixed: empty-token P4-vs-S3 asymmetry; parse_mode
  length-vs-content two-stage split — both by design.)
- **hap_protocol — pure host codec test.** New `test/host/` (no stubs — the codec
  is pure `<cstdint>`/`<cstring>`) covers the v3 encode↔decode round-trip + the
  full decode error ladder (`TRUNCATED` / `BAD_MAGIC` / `BAD_VERSION` /
  `BAD_HDR_CRC` / `OVERFLOW` / `CRC_ERROR`, in the decoder's own check order), the
  v4 two-stage DMA form (stage-1 header round-trip + errors, stage-2
  encode/verify), `hap_make_reply` correlation, and `hap_decode_stream` resync
  past leading garbage. 22 assertions. No behaviour change.
- **mqtt_gw — comprehensive topic/routing host test.** New `test_mqtt_gw_matrix`
  (the existing host test covered only two security helpers) exercises the
  root-topic module (default/set/trim/truncate/clear), `format_topic` join +
  overflow, the `is_secure` scheme gate, publish prefixing + overflow-drop,
  `mqtt_topic_ok` integration, and the QoS clamp. 46 assertions. No behaviour
  change. (Noted, not fixed: empty-root prefixing diverges between `publish` and
  `format_topic`; both strip only a single slash.)
- **rule_store — host coverage via a from-scratch in-memory NVS harness.**
  rule_store previously had only an on-device (`test/main`) test; a new
  `test/host/` builds the real `rule_store.cpp` + `rule_store_flush.cpp` against
  an in-memory NVS stub + minimal esp/FreeRTOS shims (no ESP-IDF needed).
  `test_rule_store` covers save/load round-trip (all `RuleSlot` fields + CRC),
  update-in-place (no duplicate), delete, `count`/`max_id`, `load_all` incl.
  skipping a CRC-corrupt blob, schema-version mismatch wiping all rules on init,
  and the write-coalescing overlay (`mark_dirty` visible to `load` before flush →
  `flush_now` persists to NVS; `mark_delete` tombstones → `flush_now` removes).
  22 assertions; the NVS stub is reusable for other NVS-backed components. No
  behaviour change.
- **cron_parser — comprehensive grammar/matching host test.** New
  `test_cron_matrix` (complementing `test_cron`'s over-length / leap-second
  regressions): field-count validation (5/6 accepted, 4/7 rejected), per-field
  range boundaries (minute 0-59, hour 0-23, mday 1-31, month 1-12, wday 0-6,
  second 0-59), syntax (`*/N`, `N-M`, `N-M/N`, comma lists; rejects `*/0`,
  reversed ranges, non-numeric, named weekdays), per-field time matching incl.
  the 5-field "second 0 only" rule, the POSIX DOM/DOW OR semantics (LUA-F4:
  `0 8 1 * 1` fires the 1st **or** Monday; a `*` on either side gates by the
  other), and `cron_next` (same-day slot, next-day wrap, impossible-date → 0).
  TZ pinned to UTC for determinism; ~40 assertions; registered as
  `cron_parser_matrix` (cron host suite now 2 tests). No behaviour change.
- **simple_rules — DSL structural-grammar host test.** New `test_dsl_structure`
  covers the `ON <trigger> DO <actions> ENDON` grammar (complementing
  `test_integrity`'s numeric/overflow cases): every top-level `ParseResult` path
  (`ERR_NO_ON` / `ERR_NO_DO` / `ERR_NO_ENDON` / `ERR_BAD_TRIGGER` / `OK`) incl.
  the `ON ` and ` DO ` spacing rules + leading-whitespace tolerance; field-length
  limits (attr_key ≤27, string value ≤47, trigger key ≤19 reject on overflow;
  action args truncate to the buffer); trigger-type parse inspected on the public
  `ParsedRule` (`DEVICE_ATTR` / `System#Boot` / `Time#Cron=` / `Event#` /
  `Rules#Timer=` / `Mqtt#`); and friendly-name→IEEE resolution (a resolved name
  filters by device, an unresolved name stays a wildcard). 26 assertions;
  registered as `simple_rules_dsl_structure` (host suite now 8 tests). No
  behaviour change.
- **simple_rules — action-side host test.** New `test_action_matrix` exercises
  `execute_rule`: `%value%` substitution (event value → the emitted set value),
  `zigbee.set` value/key/type routing, `script.run` → the registered hook incl.
  the `SimpleRulesScriptEvent` trigger context and quoted names, `event` emit
  chaining into a second rule and the `MAX_EVENT_HOPS` self-feed cut (a
  `ON Event#x DO … ; event x` loop terminates at 9 fires), multiple
  `;`-separated actions, action parse rejections (missing arg / unknown verb /
  empty `DO` / no `ENDON` / >4 actions), and the device-not-found +
  toggle-without-cached-value no-ops. 18 assertions; registered as
  `simple_rules_action_matrix` (host suite now 7 tests). No behaviour change.
- **simple_rules — comprehensive condition-matrix host test.** New
  `test_condition_matrix` exercises the full matcher surface: every comparison
  operator (`=`, `!=`, `>`, `<`, `>=`, `<=`, ANY) on `VAL_INT` with below/equal/
  above boundaries; `VAL_FLOAT` (stored ×100) and `VAL_BOOL` folded into the
  integer domain; `VAL_STR` equality plus the deliberate rejection of ordered
  ops on strings; int↔string type-mismatch guards; numeric-literal parse edges
  (round-half-away, NaN/inf/out-of-int32 reject, negatives); the IEEE device
  filter and the bare-`ON <device>` wildcard (and the parse-reject of a trailing
  `#` with empty attr); and every non-DEVICE_ATTR trigger (`System#Boot`,
  `Event#`, `Rules#Timer=`, `Mqtt#` incl. payload capture) plus cross-trigger-type
  rejection. ~38 assertions; registered as `simple_rules_condition_matrix` in the
  host CMake suite. No behaviour change.

### Fixed

- **znp_driver — corrected the `znp_subscribe_areq` doc contract.** The
  `znp_transport.h` comment claimed "multiple handlers can be registered for the
  same (cmd0,cmd1); all fire," but the implementation dedups by key — a
  re-subscribe REPLACES the previous handler and `znp_areq_dispatch` delivers each
  frame to the single matching handler (no fan-out). A caller audit confirmed all
  five current subscriptions use distinct pairs, so there is no functional bug;
  the comment now matches the implementation to avoid a future fan-out footgun.
  (Surfaced by the new `znp_driver` host test.)
- **simple_rules — `update()` preserves enabled state and rejects unknown ids
  (REPORT.md §2.1).** `simple_rules_update()` persisted the edited rule with a
  hardcoded `enabled=1` and called `rule_store_mark_dirty()` unconditionally,
  before checking the rule existed. Two NVS bugs followed: (1) editing a
  **disabled** rule silently re-enabled it on disk — the in-memory cache kept it
  disabled, but a reboot reloaded it enabled and active; (2) `update()` of an
  **unknown** `rule_id` persisted an orphan enabled rule (and returned success)
  that surfaced on the next reload. `update()` now resolves the current enabled
  state from the cache or the store, returns `false` for an unknown id (no
  orphan), and persists the **preserved** flag. Host regression
  `simple_rules_update_persist` covers both.

- **hap_session — retransmit no longer races slot payload reuse (REPORT.md B4).**
  `hap_session_tick()` collected due retransmit frames under `s_mutex` but sent
  them after releasing it, with each frame's `payload` still pointing into its
  window slot's `payload_copy`. In that off-lock window an ACK could free the
  slot (`hap_session_on_receive`) and a concurrent `hap_session_send()` reuse it,
  `memcpy`-ing a fresh payload into the same buffer — so the in-flight retransmit
  shipped the new bytes under the old frame's header with a valid CRC (a silent
  torn frame on a loaded link). `tick()` now copies each due slot's payload into
  a dedicated PSRAM scratch buffer *under the lock* and repoints the frame at the
  scratch before sending, handling one slot per lock acquisition. The scratch is
  allocated once in `hap_session_init` (one extra `HAP_MAX_PAYLOAD` buffer) and
  is safe as a single shared buffer because `hap_session_tick()` has exactly one
  caller per chip and is never re-entrant.
- **simple_rules — `zigbee.set` rule actions now update the device shadow
  (web-UI parity).** A rule action sent the ZCL command but never wrote the
  shadow, unlike the web UI's SET_ATTRIBUTE path (`hap_dispatch.cpp`), which
  calls `device_shadow_update_optimistic` after a successful send. Many devices
  (esp. Tuya LED drivers) emit no attribute report after a command-driven
  change, so the shadow — and thus the SPA and any shadow-reading logic —
  reverted to the last-known value: a rule-issued on/off looked dead even
  though the device obeyed the byte-identical frame the web UI sends.
  `ZIGBEE_SET` now mirrors the UI (VAL_BOOL for `state`, else VAL_INT), guarded
  on send success so a failed command writes no stale value; a real report
  later overrides it. Adds host regression `test_action_shadow`.
- **simple_rules — Bool attributes now match `=1` / `=0` triggers.** The matcher
  only folded `VAL_FLOAT` into the integer comparison domain, so a DSL literal
  (parsed as `VAL_INT`) never matched a `VAL_BOOL` shadow value — the
  `match_val_type != attr_vt` gate short-circuited before `compare_int` ran.
  Every binary-expose trigger (occupancy, contact, water_leak, tamper) was
  therefore silently dead: `ON dev#occupancy=1 DO ... ENDON` never fired even
  though the shadow bridge already stores the bool as `int_val` 0/1. Fold
  `VAL_BOOL`→`VAL_INT` like `VAL_FLOAT` so `#occupancy=1` / `=0` match a bool;
  `VAL_STR` matching is unchanged (an int literal still can't match a string).
  Adds host regression `test_bool_match`.
- **device_shadow — bump NVS schema v8→v9 to clear stale `VAL_INT` floats on the
  `VAL_FLOAT` upgrade.** A pre-v9 shadow cache holds float temperatures/
  humidities as `VAL_INT` (×100); the type-driven encoders no longer unscale
  those (shown ×100 — WSD500A temp 2870 / humidity 4900 after the v2026061502
  flash), and a same-value re-report won't refresh the tag. Wiping the cache on
  upgrade lets devices re-report as `VAL_FLOAT`. (Pairs with the `VAL_FLOAT`
  display fix below.)

## [v2026061502]

### Fixed

- **Float attributes display correctly (`VAL_FLOAT`).** Floats were stored as
  VAL_INT scaled ×100, indistinguishable from a genuine integer, so the JSON
  encoders guessed which to unscale via a hardcoded float-key list — an integer
  humidity got ÷100 (→0.49) on the live path while a float temperature showed
  ×100 (→2870) on the snapshot path. Added a real `VAL_FLOAT` tag (int_val still
  ×100 — no struct/NVS change): the shadow bridge tags floats VAL_FLOAT and every
  JSON value-emitter formats by type (VAL_FLOAT → ÷100, else raw); the float-key
  guess is deleted. Rules/Lua keep the ×100 integer convention (the matcher
  normalises VAL_FLOAT→VAL_INT, so numeric triggers still fire). Adds
  `zcl_attr_set_float` + host tests.

## [v2026061501]

### Changed

- **hap_json — `HapSyncInfo.fw_ver` 16→32 bytes.** The SYNC fw_ver field now
  carries a git-describe firmware version (e.g. `v2026061501`, or
  `v2026061501-3-gabc1234` when ahead of a tag) instead of the old `"0.4.0"`
  protocol string, so it can exceed 16 chars. Decode stays `sizeof`-based.

## [v2026061401]

### Fixed

- **hap_session — device.list/get/set wedge after hours of uptime (uint16
  high-water wrap)** — the receive-side dedup high-water that gates
  `is_stale_behind_window` advanced only on accepted NEEDS_ACK frames, while the
  peer's seq counter advances on *every* frame it sends. The only P4→S3
  NEEDS_ACK frames (DEVICE_LIST/DEVICE_INFO/SET_ACK) are rare; heartbeats + attr
  updates (NO_ACK) raced the counter ahead until the high-water lagged the live
  seq by >32768 (half the uint16 space). `seq_diff` then wrapped and misjudged a
  *fresh* reply as "behind the window", silently dropping it (re-ACK, no
  dispatch); because the drop preceded the high-water advance, the lag never
  recovered — a permanent wedge where heartbeats/`*_RSP` still flowed (link
  looked half-alive) but device.list/get/set timed out forever (observed at 4h
  and 10h uptime, both chips continuously up). Fix: advance the high-water on
  every inbound frame (`note_peer_seq`), pinning the lag to SPI-pipeline depth.
  Also reset the receive dedup on a received SYNC, so a genuine peer restart
  (seq rewind) can't wedge it either. Regression tests added.

## [v2026061302] - 2026-06-13

### Fixed

- **zigbee_mgr (rejoin re-read)** — a device that rejoins with a new nwk
  address now re-reads its state, so its device-shadow repopulates instead of
  staying empty (web UI "no states"). Root cause was a contradiction between
  two existing sites: the interview **rejoin fast-path**
  (`zigbee_interview.cpp`, `InterviewState::IDENTITY_READY`) updates the
  device's `nwk_addr` and calls `zigbee_configure_enqueue()` to re-run
  binds/reporting/reads on rejoin — but `task_configure`
  (`zigbee_configure_queue.cpp`) dedups out any device already in
  `ConfigureState::DONE`, making that re-enqueue a silent no-op. A device is
  marked `DONE` once its configure steps were *sent* without a transport error
  (not verified-answered): a device that joined, started configure, then LEFT
  mid-sequence had its initial `zcl_read`s fired at the since-departed nwk, was
  still marked `DONE`, and on rejoin (new nwk) was skipped — so it never
  re-read and the shadow stayed empty. Fix: the rejoin fast-path now resets a
  `DONE` device's `configure_state` to `PENDING` (and `configure_attempts` to
  0) **atomically under `zigbee_pool_lock()`**, alongside the `nwk_addr`
  fix-up, so the re-enqueue genuinely re-runs on the new live nwk. The reset is
  transient and intentionally **not** persisted — the configure worker
  re-marks `DONE`/`FAILED` and persists the real outcome (mirrors the existing
  "Mark IN_PROGRESS … not persisted" pattern). Surgical and gated to the rejoin
  fast-path only: the `DONE`-dedup in `task_configure` is untouched, so every
  other enqueue caller (e.g. `zigbee_identity.cpp` on match) is still protected
  from duplicate binds / `STATUS_TABLE_FULL` on already-configured devices.
  Needs a hardware soak (rejoin a device with a new nwk, confirm states
  populate). Follow-up (not in this fix): a defensive guard so configure does
  not mark `DONE` when the device left mid-sequence.

- **hap_json (HOTFIX)** — `hap_json_encode_device_list` now PAGES the device
  list. A full fleet's JSON cannot fit one SPI frame (`HAP_MAX_PAYLOAD` =
  4096), and a host test pins the overflow at **16 realistic devices** (15 fit
  at 4003 B, ~266 B/device). The old all-or-nothing encoder returned `false`
  there, so the P4 logged "encode failed", sent nothing, and the S3 device
  list timed out for anyone with ~15+ devices. The encoder gained an optional
  `start_index` / `next_index` paging pair: it fills the frame device-by-device
  from `start_index`, stops before overflow at ~90 % of cap, and reports the
  next cursor in a `{"next":N,"devices":[...]}` envelope (`next` == device
  count = done sentinel). The `devices[]` element shape is byte-identical to
  before. Forward progress is guaranteed (a single over-budget device is still
  emitted alone and the cursor advances — never `next == start` with zero
  encoded, so a paging caller can't spin). Passing `next_index = nullptr`
  keeps the legacy single-frame behaviour. New host test
  `test/host/test_devlist_paging.cpp` confirms the threshold and proves
  split + reassembly (30 devices → 4 chunks → full list), single-chunk and
  empty-list edges.

### Fixed — Low (P5 findings tail, T32)

Conservative LOW-tail sweep of `zhac-components`. Most LOW rows were already
resolved incidentally during the P0–P4 batches (verified against current code);
only the genuinely-open, zero-risk quick wins below were changed. Concurrency /
hot-path / design-required LOW rows were deliberately left for a dedicated pass.

- **zhc_adapter** (LOW DOC, FINDINGS §9, `zhc_adapter.h` `zhac_adapter_try_decode`
  doc): the header claimed decode output "is logged at INFO level; nothing flows
  into device_shadow / the event bus" — stale. Each emitted key/value is in fact
  forwarded to `device_shadow_process` via `zhc_shadow_bridge.cpp:91` (debounce/
  throttle/NVS pipeline + event-bus publish). Comment corrected to match the live
  forwarding path. Doc-only; no behaviour change.
- **zap_common** (LOW DUP, FINDINGS §8, `task_stacks.h:116` `task_stack_size_for`):
  replaced the hand-rolled character-by-character string compare with
  `std::strcmp` (added `<cstring>`). Identical semantics, one fewer open-coded
  loop to maintain.
- **mqtt_gw** (LOW SMELL, FINDINGS §7, `mqtt_gw_p4.cpp:49` publish payload cap):
  a publish payload larger than the fixed 512 B `HapMqttPublish::payload` was
  silently truncated (producing partial / invalid-JSON on the wire). Added a
  one-shot (rate-limited) `ESP_LOGW` so an over-large publish is diagnosable;
  the cap + NUL-terminate behaviour is unchanged.

### Fixed — Medium (P4 findings batch, T31 HAP leftovers)

- **hap_protocol** (MED, FINDINGS HAP, `hap_protocol.cpp` `hap_decode_stream`
  resync scan): off-by-one in the forward resync loop bound. The loop reads
  `buf[i+2]` but stopped at `i + 3 < len`, so a candidate preamble whose 3rd
  byte landed on the final buffer index was missed. Tightened to `i + 2 < len`
  (the true last startable position), so the scan now covers every full-preamble
  start position including the tail.
- **hap_protocol** (MED, FINDINGS HAP, `hap_protocol.cpp` `hap_decode_stream`
  no-candidate consume): when the scan finds NO candidate preamble anywhere, the
  old code left 3 trailing bytes (`len - 3`), re-presenting the same undecodable
  head every call (slow re-parse loop). With the scan bound fixed to cover the
  tail, a "no candidate" verdict is authoritative, so the whole buffer is now
  consumed (`*consumed = len`). A preamble fragment straddling a read boundary is
  acceptably lost on this non-DMA v3 path; the live P4↔S3 link uses the
  fixed-size two-stage DMA decoder, not this scanner.
- **hap_protocol** (DOC, FINDINGS HAP, `hap_protocol.cpp` + `hap_protocol.h`):
  documented the v3 single-frame API (`hap_encode` / `hap_decode` /
  `hap_decode_stream`, CRC8 header) as retained for the host test suite and
  non-DMA / single-shot transports ONLY — it has zero live callers; the wire
  path is the v4 two-stage CRC16 DMA helpers (`hap_encode_stage1` /
  `hap_decode_stage1` / `hap_encode_stage2` / `hap_verify_stage2`). Resolves a
  stale-comment finding by documenting, not deleting (the functions stay).
- **hap_session** (MED, FINDINGS HAP, `hap_session.cpp` `STALE_BEHIND_THRESHOLD`):
  widened the monotonic high-water stale-dup threshold from `WIN_SIZE` (16) to
  `2 * WIN_SIZE` (32) to close a retransmit false-drop. At `WIN_SIZE` the band
  had ZERO margin: a legitimate in-window frame (reordered or retransmitted) can
  sit up to `WIN_SIZE - 1` (15) behind the high-water, and the drop triggered at
  exactly 16 — one boundary reorder false-dropped a real retransmit. The valid
  band is strictly `(WIN_SIZE, SEEN_RING_SIZE)` = (16, 64); `2 * WIN_SIZE` sits
  squarely in the middle with margin on both sides, locked by a `static_assert`.
  The dedup unit test exercises the exact-match ring (same-seq dup), not the
  high-water gap, so no test change was needed.

### Fixed — Medium (P4 findings batch, T30 rule_store)

- **rule_store** (MED, FINDINGS §7, `rule_store.cpp` `rule_store_set_enabled`):
  removed the callerless `rule_store_set_enabled()` from the public API. It
  loaded via `rule_store_load_unlocked` (NVS-only — missed any uncommitted
  writeback-overlay edit), flipped `enabled`, and wrote via
  `rule_store_save_unlocked` (direct NVS, bypassing the overlay), so the next
  flush of a still-pending overlay WRITE for the same id would **overwrite the
  enable/disable with the stale copy** (silent lost edit); it also lacked the
  `if (!s_nvs)` init guard every other public fn has, so a pre-init call could
  `xSemaphoreTake(nullptr)` and crash. Confirmed callerless in production (only
  the IDF test referenced it). Routing it through the overlay would add a racy
  read-modify-write API nobody calls, so the function was deleted (trimming the
  public surface ahead of open-sourcing); callers flip `enabled` via the
  existing overlay-aware `rule_store_load` + `rule_store_save`. Test
  `enabled flag persists` re-expressed through that supported path.
- **rule_store** (LOW, FINDINGS §7, `rule_store.cpp` `rule_store_load_all`):
  closed an overlay-merge vanish window. `load_all` released `s_mutex` after
  the NVS walk and only THEN merged the writeback overlay (which takes the
  separate `s_mtx`); because the reader reads NVS-then-overlay in the same
  order the flusher writes NVS-then-clears-overlay, a slot flushed between the
  two reads could be absent from BOTH and transiently vanish from that one
  snapshot. The `s_mutex` release now happens AFTER `rule_store_foreach_dirty`,
  so the merge runs while `s_mutex` is held: the flusher's `rule_store_save` /
  `rule_store_delete_err` then blocks on `s_mutex` and cannot commit-then-clear
  mid-merge (the slot stays WRITE in the overlay and is picked up). Deadlock-free
  — `load_all` nests `s_mutex ⊃ s_mtx` and the flusher never holds `s_mtx`
  while taking `s_mutex` (it releases `s_mtx` before the NVS write), so there is
  no opposite-order nesting; `merge_cb` dedups by `rule_id`, collapsing any
  transient NVS+overlay duplicate.

### Fixed — Medium (P4 findings batch, T27 device_shadow)

- **device_shadow** (MED, FINDINGS §9, `device_shadow.cpp` config-blob path):
  `set_config` stored a caller-supplied `DeviceConfig` and `nvs_load_config`
  loaded the raw NVS blob with **no integrity check and no bounds clamp** — a
  `filtered_count` / `debounce_ignore_count` > `DEVICE_CONFIG_FILTER_MAX` (8)
  made `shadow_pipeline_filter` and the debounce-bypass scan read past the
  8-slot `filtered[]` / `debounce_ignore[]` arrays. Both counts are now
  **clamped to `DEVICE_CONFIG_FILTER_MAX` on every ingest path** (caller
  `set_config` + `nvs_load_config`), and the config 'c' blob is now persisted
  as `[CfgBlobHdr][DeviceConfig]` with a version + CRC32 header — mirroring the
  F26 attr-blob defence — so a torn/corrupt/hand-poked config is **rejected on
  load** (entry falls back to defaults + re-seeds from the SPA) instead of
  being trusted. `NVS_SHADOW_VERSION` bumped 7→8 (headerless v7 'c' blobs are
  wiped on first boot, not rejected per-device).
- **device_shadow** (MED, FINDINGS §9 / SHA-F3, `device_shadow.cpp` table +
  NVS leak): shadow entries were **never freed** — there was no remove API and
  REST/HAP setters `find_or_create` arbitrary ieee, so departed / mistyped
  devices permanently consumed one of the `ZAP_MAX_DEVICES` (200) table slots
  **and** left their per-device debounce/occupancy `xTimer`s scheduled (a
  device-churn workload eventually exhausts the FreeRTOS timer pool and breaks
  `xTimerCreate` for legitimate joins); `clear_attrs` additionally erased only
  the 'a' attr-blob NVS key, leaking the 'c' config blob in flash forever. New
  **`device_shadow_remove(ieee)`** reclaims the slot (swap-with-last + timer-ID
  fix-up on the relocated entry), deletes both timers, and erases **both** the
  'a' and 'c' NVS keys. Honours the T10 LEAF lock model: the slot/timer work is
  under `s_mutex` (0-tick non-blocking timer deletes), the NVS erases run AFTER
  the lock is released, and no `event_bus` publish is performed. Wired into the
  P4 HAP **hard** DEVICE_DELETE ("forget forever") path in `hap_dispatch.cpp`
  (replacing the leaky `clear_attrs`), NOT the soft DEVICE_LEAVE — soft-leave
  intentionally keeps slot + NVS so a rejoin restores state without a fresh
  interview.
- **device_shadow** (MED, FINDINGS §9, `device_shadow.cpp` `upsert_cache`):
  when a device exceeded `SHADOW_ATTR_MAX` (32) distinct attrs, new keys were
  **silently dropped** (multi-gang switches / climate TRVs that expose many DPs
  lose late-reporting attrs). Now logs **once per device** (gated by a new
  `attr_overflow_logged` flag, re-armed by `clear_attrs` / `device_shadow_remove`)
  so the condition is diagnosable without per-frame spam on the radio RX path.
  Deliberately **no auto-eviction**: the only obvious eviction target
  (`_`-prefixed diagnostics) includes internal bookkeeping like `_last_seen`
  that the occupancy/last-seen logic depends on, so silent eviction would trade
  a visible dropped-attr for a subtle correctness bug. The 32-slot cap is now a
  documented limit (raising it is a schema bump, out of scope).

### Fixed — Medium (P4 findings batch, T28 metrics / zap_common)

- **metrics** (MED, FINDINGS §8, `metrics_export_mqtt.cpp` snapshot formatter):
  when the JSON snapshot did not fit the caller's buffer, the formatter
  truncated mid-document (dropping the closing `}}` and possibly a value
  mid-token) but **returned the truncated length anyway** — the `truncated`
  flag was computed and discarded. The MQTT publisher then shipped that
  **syntactically invalid JSON** to the broker, poisoning every subscriber's
  parser. `mqtt_format_snapshot_json` now **returns 0 when the writer
  truncated**, so the caller skips the publish entirely rather than emit
  garbage; the buffer is still left NUL-terminated. (Prometheus text stays
  valid line-wise under truncation, so its `return off` contract is unchanged.)
- **zap_common** (MED, FINDINGS §8, `sys_metrics.h` CPU% sampler): the
  per-core CPU%-baseline state was held in function-local `static` vars inside
  a `static inline` **header** function. Those statics are **per-translation-
  unit, not "per-call-site"** as the old doc claimed — two call sites compiled
  into one TU, or two tasks racing one TU's copy, shared and corrupted a single
  rolling window with **no synchronisation**, reporting bogus CPU%. The
  baseline now lives in a **caller-owned `sys_metrics_cpu_ctx_t`** passed by
  reference, so each measurement cadence owns its own window. Signature changed
  to `sys_metrics_sample_cpu_pct(sys_metrics_cpu_ctx_t&, uint8_t&, uint8_t&)`;
  both firmware callers updated (P4 heartbeat `hap_dispatch.cpp`, S3
  `/api/status` `api_system.cpp`), each with a private file-scope ctx touched
  by a single task. A `seeded` flag keeps the first sample at 0 (no garbage
  delta) and distinguishes a genuine zero baseline from "never sampled".
- **zap_common** (MED/SMELL, FINDINGS §8, `zcl_attribute.h` set helpers):
  `zcl_attr_set_int` / `zcl_attr_set_str` called `std::strncpy(dst, key, n)`
  with an **unguarded `key`** — `strncpy` from `NULL` is UB. The null guard
  existed only inside the optional `ZCL_ATTR_ASSERT_KEY_FITS` macro (and
  `set_str` guarded `val` but not `key`). Both helpers now **substitute `""`
  for a null `key` (and `val`)** before any copy, so a null name on the decode
  path yields a well-defined empty-keyed attribute instead of a crash.
- **metrics** (LOW/DUP, FINDINGS §8, `metrics_export_mqtt.cpp:31`): the
  `Writer` struct + `wput` bounded-format helper was duplicated **verbatim** in
  the Prometheus exporter and re-implemented as the `append` lambda in
  `metrics.cpp`'s text dump. Hoisted to **one** `metrics::detail::Writer` /
  `detail::wput` in the component-private `metrics_internal.h`; all three
  formatters now share it (the dump lambda forwards to `detail::wput`). The
  shared `wput` carries a `printf` format attribute so -Wformat coverage
  survives the hoist.

#### Tests
- **metrics** on-target (`test/main/test_metrics.cpp`): the MQTT truncation
  case now asserts the formatter **returns 0** (skip-publish contract) in
  addition to NUL-termination, plus a positive case asserting an untruncated
  snapshot returns >0 and closes its braces.
- **zap_common** host (`test/host/`): added `test_sys_metrics.cpp` (proves two
  contexts on interleaved cadences do **not** cross-corrupt baselines, first
  sample is 0, per-core independence — drives scripted FreeRTOS counters via
  new `stubs/freertos/*` + `stubs/sdkconfig.h`) and `test_zcl_attribute.cpp`
  (null key, null val, both-null → no UB; plus normal population + over-long
  key truncation). Both wired into the host ctest suite (now 3 executables).

### Fixed — Medium (P4 findings batch, T25 zigbee_mgr / znp_driver radio stack)

- **zigbee_mgr / zhc_send_bridge** (MED, FINDINGS §4, `zcl_commands.cpp:27`
  DUP): the AF_DATA_REQUEST header assembly + SRSP status check was
  copy-pasted across ~12 call-sites (on/off, level, color-temp, gen-time,
  default-resp, read, write, configure-report, cluster-command, magic
  packet, miboxer set-zones / tuya-setup) and in `zhc_send_bridge.cpp`, each
  with drifting retry params (timeouts 1000/2000/3000, attempts 1/2/3).
  Folded into ONE `af_data_request()` builder (+ exported `zigbee_af_send_zcl`
  for the adapter bridge); each call-site's original timeout/attempt count is
  **preserved** via parameters, not homogenised.
- **zigbee_mgr / zhc_send_bridge** (MED, FINDINGS §4, `zcl_commands.cpp:45`
  SMELL→correctness): AF_DATA_REQUEST was blind-retried up to 3× with the
  SAME trans_id after an SRSP loss — the SRSP only confirms the NCP
  *accepted* the frame, so if attempt 1 reached the NCP but its SRSP was
  dropped, the command executed twice on-air (a Toggle visibly double-fires,
  a level/color step overshoots). Non-idempotent commands (On/Off, Level,
  ColorTemp, cluster-specific device commands, the whole zhc_send_bridge
  adapter→radio path) now send EXACTLY ONCE and gate success on the
  asynchronous AF_DATA_CONFIRM via the existing `znp_confirm` ring — no
  blind re-send. Idempotent frames (attribute reads, absolute-value writes,
  configure-reporting, gen-time / magic-packet probes, default-resp) keep
  their multi-attempt SREQ retry since re-sending them is harmless.
- **zigbee_mgr** (MED, FINDINGS §4, `zcl_seq.cpp:17`): the TSN counter
  `fetch_add` wrapped 0xFF→0x00, handing every 256th frame the reserved
  "not-set" TSN 0 (which the send bridge writes as a placeholder and the
  confirm ring treats as a live key) → mis-correlation. Now a CAS loop
  that skips 0, so `zcl_seq_next()` always returns 1..255.
- **znp_driver** (MED, FINDINGS §4, `znp_rx.cpp:76`): the AREQ dedup scope
  named `0xA1` as "TC_DEV_IND", but `0xA1` is ZDO_BIND_RSP — TC_DEV_IND is
  `0xCA`. So the rapid device-announce double-bursts the dedup was meant to
  catch (Xiaomi devices fire two on wake) were never deduped, while two
  distinct BIND_RSPs within 200 ms were wrongly dropped (losing a bind
  outcome). Target corrected to `0xCA` (+ comment).
- **znp_driver** (MED, FINDINGS §4, `znp_driver_shim.cpp:30` DUP + `:85`
  BLOCK): the legacy `mt_fcs` / `mt_encode` reimplemented the MT framing
  already owned by `znp_parser.cpp` (two paths that could drift) → they now
  delegate to the parser's single `znp_mt_fcs` / `znp_mt_encode`. And
  `znp_sreq_retry` looped with NO backoff and retried even
  RESET_DURING_CALL, hammering a resetting NCP 3× immediately and bypassing
  the F43 backoff → it now routes through `znp_call_retry` (25/50/100/200 ms
  backoff, fail-fast on TRANSPORT_DOWN/INTERNAL_ERROR).
- **znp_driver** (MED, FINDINGS §4, `znp_worker.cpp:289` BLOCK): `znp_call`
  applied the FULL `timeout_ms` to each of acquire-slot, queue-send, and the
  worker's SRSP wait (≈3× the advertised timeout under contention) before
  blocking `portMAX_DELAY` on the slot sem. A single deadline now budgets
  all the pre-send waits; the worker's SRSP wait is the time LEFT after the
  request is queued (floored at 50 ms), so a whole call is bounded by
  ~`timeout_ms`.
- **zigbee_mgr** (MED/SEC, FINDINGS §4, `zigbee_interview.cpp:311`):
  ACTIVE_EP_RSP set `endpoint_count` from the device's claimed count while
  the endpoint memcpy clamped separately — a truncated frame left
  uninitialised stack bytes reported as real endpoints (then probed +
  registered). The count is now clamped to bytes-present (and to 8) BEFORE
  it is consumed.
- **zigbee_mgr** (MED/SEC, FINDINGS §4, `zigbee_interview.cpp:375`): the
  SIMPLE_DESC out-cluster-list offset `out_off = 13 + in_cnt*2` was computed
  as `uint8_t` and wrapped for `in_cnt ≥ 122` (attacker-influenced wire
  data), parsing the out-cluster list from the wrong offset. Now size_t math
  with an explicit bound against the frame length.
- **zigbee_mgr** (MED, FINDINGS §4, `zigbee_interview.cpp:96`): a duplicate
  matching ZDO AREQ delivered into `store_rsp` (ZNP RX task) could memcpy
  into `s_rsp_buf` WHILE the interview task (other core) read the previous
  response — a torn cross-core read. `store_rsp` now CLAIMs each wait
  single-shot via a CAS on the cmd1 filter, so exactly one writer touches
  the buffer per arm.
- **zigbee_mgr** (MED, FINDINGS §4, `zigbee_interview.cpp:251`): a NODE_DESC
  failure makes `do_interview` return early before the work-copy's FAILED
  state is committed, leaving the live slot at NONE — the FAILED-keyed
  opportunistic re-interview never fired and the device was stranded until
  rejoin. The live slot is now stamped FAILED after the final attempt.
- **zigbee_mgr** (MED, FINDINGS §4, `zigbee_interview.cpp:662` BLOCK):
  `on_tc_dev_ind` runs in the ZNP UART RX task and blocked up to 100 ms in
  `xQueueSend` on a full join queue — a join storm stalled byte intake →
  UART overrun. Now a zero-timeout send with drop-oldest (the pool is
  already seeded/refreshed and the interview task re-reads the pool nwk).
- **zigbee_mgr** (MED, FINDINGS §4, `zigbee_mgr.cpp:99`): `s_init_done` was
  a plain bool written by `coordinator_start` and read by `on_reset_ind` on
  the RX task (its neighbours were already `std::atomic` for exactly this,
  ZB-F4) → `std::atomic<bool>`.
- **zigbee_mgr** (MED/LEAK, FINDINGS §4, `zigbee_mgr.cpp:1021`):
  `zigbee_mgr_init` was not idempotent — a retry after a `coordinator_start`
  failure re-created `s_zcl_queue` + spawned a second `zcl_attr_task` (old
  queue leaked, duplicate consumer + duplicate AREQ subscriptions). The
  one-time wiring (queue, tasks, sub-module inits, AREQ registrations) is now
  guarded by a null-check on the queue.
- **zigbee_mgr** (MED/SEC, FINDINGS §4, `zigbee_mgr.cpp:405`): the PRECFGKEY
  (network key) NV write was hex-dumped in plaintext by the wire trace
  (`znp_worker.cpp` TX, `znp_rx.cpp` RX) — a debug capture would contain the
  live key. A new `znp_wire_is_sensitive()` flags SYS NV writes of key item
  ids (PRECFGKEY 0x0062, NWK active/altern key-info 0x003A/0x003B); both
  trace sites now print the header but REDACT the payload.
- **zigbee_mgr** (LOW/SEC, FINDINGS §4, `zigbee_mgr.cpp:342`): the generated
  `net_key[16]` stack buffer was never zeroized after commissioning →
  `explicit_bzero` immediately after its last use (the PRECFGKEY write).

### Fixed — High/Medium (P2 findings review, T19 mqtt_gw / tg_gw lifecycle & injection)

- **mqtt_gw (S3)** (HIGH, FINDINGS §7, `mqtt_gw_s3.cpp:53`): the `s_client`
  stop/destroy/recreate ran UNSYNCHRONIZED from REST handlers, the esp_timer
  re-arm/deferred-start callbacks, the STA-up handler, and the pub-worker's
  deferred-disable while the worker could be inside `esp_mqtt_client_publish`
  → use-after-free of the client handle. A new `s_client_mtx` (created in
  `mqtt_gw_init` at single-threaded boot) now fences EVERY
  `esp_mqtt_client_*` lifecycle call (init/start/stop/destroy/subscribe/
  unsubscribe) AND the worker's publish; the worker snapshots the handle
  under the lock and publishes under it. Publish-under-lock chosen over a
  snapshot-revalidate handshake: the worker is the sole publisher (already
  serialized by the queue), so the only task that can stall behind a blocking
  QoS>0 publish is a rare concurrent config write — acceptable for a gateway
  and far simpler/safer than reopening a destroy-vs-use window. The
  esp-mqtt **event-handler** subscribe/publish (CONNECTED) stay unlocked by
  design (they run on the mqtt task, which cannot destroy its own client and
  must not block on a mutex a lifecycle op could hold).
- **mqtt_gw (S3)** (MED, `:172`): `MQTT_EVENT_DATA` ignored fragmentation —
  payloads > the 4608 B buffer were forwarded to `rx_cb` truncated to the
  first chunk with no indication. Now drops any event where
  `data_len != total_data_len` and logs a one-shot warning; continuation
  chunks (`topic_len==0`) remain dropped by the existing guard. Reassembly
  is intentionally not added (the inbound command contract is sub-buffer).
- **mqtt_gw (S3)** (MED, `:419`): a rule/Lua publish topic was not sanitized
  for MQTT wildcards (`+`/`#`) or control chars — one wildcard PUBLISH makes a
  spec-compliant broker drop the connection (reconnect churn). New
  `mqtt_topic_ok()` rejects `+`, `#`, NUL/control/DEL bytes, and overlong
  names; the prefix-format overflow path (was silently publishing to the
  UNPREFIXED topic) now DROPS instead. Host-proven.
- **mqtt_gw (S3)** (MED, `:112`, `:306`, `:335`): the broker URL (sole carrier
  of `mqtt://user:pass@host` creds) was logged verbatim at INFO on every
  (re)start. New `redact_userinfo()` prints `scheme://host:port` only and is
  applied at all three log sites. Host-proven.
- **mqtt_gw (S3)** (LOW, `:407`): re-subscribe overwrote the single stored
  filter without unsubscribing the previous one (old subscription kept
  delivering until reconnect). Now unsubscribes the prior live filter before
  replacing it.
- **mqtt_gw (P4)** (MED, `mqtt_gw_p4.cpp:40`): the publish-path serialization
  mutex was lazily created (`if(!s_mutex)…`) in the hot path — two first
  callers each created one (one leaked, serialization broken). Created once in
  `mqtt_gw_init` at single-threaded boot.
- **tg_gw (S3)** (HIGH, FINDINGS §7, `tg_gw_s3.cpp:196`): `chat_id` and
  `parse_mode` (HAP/NVS-sourced, reachable from Lua via `tg_gw_setchat`/`send`)
  were interpolated UNESCAPED into the Telegram API JSON body — a `"` injected
  arbitrary request fields. Both are now run through `json_escape`, and
  `parse_mode` is whitelisted to {`Markdown`,`MarkdownV2`,`HTML`} (any other
  value is rejected and the send dropped). Host-proven.
- **tg_gw (S3/P4)** (MED, `tg_gw_s3.cpp:29` / `tg_gw_p4.cpp:29`): token-length
  cap drift — S3 rejected >80, P4 accepted up to 96, so an 81–96-char token was
  forwarded by P4 then silently dropped on S3. A single `TG_TOKEN_MAX` (80,
  comfortably over the ~46-char real token and within the 96-byte HAP field)
  now lives in `tg_gw.h` and is used by both cores.
- **tg_gw (S3)** (LOW, `tg_gw_s3.cpp:127`): `json_escape` truncated byte-wise
  and could split a UTF-8 multibyte sequence → invalid JSON the Telegram API
  rejects (HTTP 400). On truncation it now backs off to the previous UTF-8
  code-point boundary. Host-proven.
- **tg_gw (P4)** (MED, `tg_gw_p4.cpp:95`/`:76`): the static ~3.2 KB pack buffer
  (and the ~3.2 KB `HapTgSend`) were used WITHOUT a mutex — concurrent
  `tg_gw_send` from two tasks (rules + Lua) could corrupt the frame
  mid-pack/send, and a stack-local `HapTgSend{}` per call was a 3.2 KB stack
  hit. Both are now `static`, serialized by an init-created `s_send_mutex`
  (same pattern as `mqtt_gw_p4`).
- Added committed host tests (`mqtt_gw/test/host/` + `tg_gw/test/host/`)
  pinning the four pure security helpers — `mqtt_topic_ok`, `redact_userinfo`,
  `json_escape` (incl. the UTF-8 truncation back-off and the chat-id
  JSON-framing injection case) and the `parse_mode` whitelist — as a
  regression guard (mirror-source pattern, per the `zap_store/test/host`
  precedent). Also reworded stale `mqtt_gw_s3.cpp` comments that referenced a
  deleted `restart_client()` wrapper.

### Fixed — High/Medium (P2 findings review, T18 simple_rules / cron integrity)

- **simple_rules / rule_store** (HIGH, FINDINGS §7, `simple_rules.cpp:84`):
  `next_rule_id()` scanned only the 64-entry in-memory cache for the max id,
  but `rule_store` persists up to 256 NVS slots — a persisted-but-uncached
  rule's id was reissued and the deferred `rule_store_mark_dirty` silently
  overwrote the original (permanent data loss). New `rule_store_max_id()`
  walks every `r_%04X` NVS key + the writeback overlay (no blob loads);
  `next_rule_id` derives `max(store, cache) + 1`, and the wraparound free-id
  scan probes the store too. Host-proven (65 persisted, empty cache → next id
  = 66, never 1).
- **dsl_parser** (HIGH, FINDINGS §7, `dsl_parser.cpp:206`): an unclamped
  `strtod`→`int32_t` cast was UB for out-of-range literals (e.g. a
  REST/cloud-supplied `#temp>1e20`). Now checks `errno==ERANGE` and the
  rounded magnitude against the int32 bounds before the cast; `1e20`,
  `-1e20`, `99999999999`, and garbage all return `ERR_BAD_TRIGGER`, while
  `2147483647` (INT32_MAX) still round-trips. Follow-up: the magnitude-only
  guard let `nan` slip through (`nan>=X` / `nan<=Y` are both false) into
  `(int32_t)nan` = UB; a `!std::isfinite(d)` check now rejects `nan`/`-nan`/
  `inf`/`-inf` too (confirmed via UBSan `float-cast-overflow`).
- **simple_rules** (MED, FINDINGS §7, `:580`): a full active-rule cache used
  to persist to NVS yet return `true`, so the rule was accepted but never
  evaluated (silent no-op). `add` now returns `false` and sets
  `dsl_last_error()` = "rule cache full (max 64 active rules)"; the HAP
  `RULE_CREATE` handler already relays `dsl_last_error()` to the SPA/cloud, so
  no net-core change was needed.
- **simple_rules** (MED, FINDINGS §7, `:101`): `reload_locked` loaded only the
  first 64 NVS slots and silently dropped the rest. The 64-active cap is kept
  intentionally (raising to 256 = +~130 KB P4 DRAM); a new `rule_store_count()`
  drives an `ESP_LOGW` with the count of persisted-but-inert rules, and the
  64-active limit is documented in `simple_rules/README.md`.
- **simple_rules / dsl_parser** (MED, FINDINGS §7, `:574` + `dsl_parser.cpp:336`):
  a DSL ≥ 500 B parsed in full for the live rule but persisted truncated to
  499 (`slot.src`), so the rule mutated/failed-parse after reboot. `add`/`update`
  now reject `dsl_len >= sizeof(slot.src)` with "rule DSL too long (max 499
  bytes)"; an action-section overrun returns the new `ERR_ACTION_TOO_LONG`
  instead of a silent clamp. No truncate-persist path remains.
- **cron_parser** (MED, FINDINGS §7, `cron_parser.cpp:95`/`:54`): an expression
  or per-field buffer ≥ 128 chars was silently `strncpy`-truncated and could
  still parse into a WRONG schedule. Both now reject (`strlen >= sizeof(buf)`).
- **cron_parser** (MED, FINDINGS §7, `cron_parser.cpp:260`): `cron_next` did
  `t += 60 - tm_sec`, which is `+0` when `tm_sec == 60` (leap second; reachable
  on glibc host tests) → infinite loop. `tm_sec` is now clamped to 59 before
  the jump, matching `cron_matches`. New host suite under
  `cron_parser/test/host/`.
- **device_shadow / simple_rules** (MED, FINDINGS §7, `simple_rules.cpp:297`):
  the `ZIGBEE_TOGGLE` action put a `ShadowAttr[32]` (~2.7 KB) + a 522 B device
  snapshot on the shared event-drain task stack just to read one attr by key.
  New `device_shadow_get_attr(ieee, key, out)` (LEAF s_mutex only — no NVS,
  publish, or nested lock, per T10) returns the single slot; the toggle stack
  arrays are dropped.

### Fixed — Medium (P2 findings review, T14 HAP correlation edges)

- **hap_session**: enlarged the receive-side dedup `SEEN_RING` 16→64 entries
  and added a wrap-aware monotonic high-water fast-path. The 16-entry ring
  evicted a NEEDS_ACK frame's `(seq,type)` after 16 intervening distinct
  frames, so a burst plus one lost ACK re-dispatched the original on
  retransmit (double DEVICE_DELETE / double rule-create). The ring now catches
  recent exact dups; the high-water mark (`seq_diff(high_water, seq) >=
  WIN_SIZE`, uint16 wrap-safe via the signed-difference trick) catches
  burst-evicted dups. Both drop-without-dispatch but still re-ACK so the peer
  stops retransmitting. (FINDINGS §1.3, :252)
- **hap_session**: session clock `now_ms()` / `WinSlot.sent_ms` moved from a
  uint32 `xTaskGetTickCount()*portTICK_PERIOD_MS` (wrapped at ~49.7 days, and
  its `sent_ms==0` sentinel collided with a real post-wrap tick of 0 → one
  spurious retransmit per slot per wrap) to `int64_t esp_timer_get_time()/1000`.
  No magic sentinel — the per-slot `active` flag is the armed flag (the tick
  loop short-circuits inactive slots before reading `sent_ms`). The
  retransmit-timeout delta `ms - sent_ms < ACK_TIMEOUT_MS` stays exact under
  int64 (both monotonic ms-from-boot; small positive delta). Added `esp_timer`
  to the component's PRIV_REQUIRES. (FINDINGS §1.4, :68)
- **hap_session**: `hap_session_next_seq()` called before init returned 0,
  which the wire treats as "no correlation" — a roundtrip waiting on that seq
  silently timed out. It now returns the explicit `SEQ_SENTINEL_UNINIT` (0),
  and `hap_session_send()` (the shared send path used by BOTH P4 and S3
  transports) hard-rejects any frame carrying it with an `ESP_LOGE` and
  `return false`, so a pre-init send fails fast at the call site instead of
  eating a full timeout. (FINDINGS §1.5, :143)

### Fixed — Medium (P2 findings review, T17 zap_store capacity + delete robustness)

- **zap_store**: `zap_store_save_device` had no capacity check. At
  `count == ZAP_MAX_DEVICES` (200) a new IEEE took `idx = count`, bumped `cnt`
  past 200, and wrote an unreferenced 522 B blob; every later save of that
  IEEE re-missed the in-RAM index and re-appended another blob at an
  ever-higher idx — unbounded NVS growth until partition exhaustion. Now a new
  device at a full store is rejected with `ESP_LOGE` and `return false` BEFORE
  any blob write or `cnt` bump; an existing device is always an in-place
  rewrite and is never rejected. (The in-RAM `pool_add` already guards at 200;
  this is the persistence-layer safety net.) (FINDINGS §8.1, :150)
- **zap_store**: `zap_store_delete_device` always allocated
  `ZAP_MAX_DEVICES × 522 B` (~102 KB) regardless of the actual device count,
  so delete could fail on a fragmented heap with PSRAM unavailable. It now
  reads `cnt` under the store lock first and sizes the scratch buffer to the
  actual count (still PSRAM-preferred with internal-heap fallback); an empty
  store short-circuits with no allocation. (FINDINGS §8.2, :208)
- **zap_store**: `zap_store_load_devices` took no `store_lock` (racing
  save/delete once the flush task runs) and never null-checked `pool`. It now
  validates `pool`/`max_count` and holds the store lock across the multi-blob
  scan. Lock order is safe: `s_store_mutex` is the innermost lock — the flush
  layer always releases its own `s_mtx` before calling save/delete, so this
  cannot invert against it. (FINDINGS §8.3, :292)
- **zap_store**: `zap_device_crc` stack-copied the 522 B struct even though the
  save path already holds a crc-zeroed copy. Split into `zap_device_crc_zeroed`
  (no copy — save path CRCs its already-zeroed copy in place) and the existing
  `zap_device_crc` (load path, which must preserve the stored crc32 for the
  equality check). Same CRC bytes; one fewer 522 B stack frame + memcpy per
  save. (FINDINGS §8.4, :74)
- **zap_store**: the NVS namespace now references `zap_nvs::DEVICE_POOL` from
  the central registry instead of an inlined `"zap_v0"` literal. (FINDINGS §8.5, :17)
- Added a host test (`test/host/test_zap_store_logic.cpp`) covering the pure
  capacity-reject decision table and the CRC-in-place ⇔ CRC-with-copy
  equivalence against the real `ZapDevice` layout (plain cmake, `-Werror`).

### Changed — DRAM→PSRAM static buffer sweep (P1, T12)

- **device_shadow**: the four 32-slot `ZclAttribute` pipeline staging arrays
  (`filtered`/`bypass`/`merge`/`out`, 4 × 2,688 B ≈ 10.7 KB) moved to PSRAM
  via `EXT_RAM_BSS_ATTR` — warm path (mutex-serialised per-report staging),
  never ISR/DMA.
- **zhc_adapter**: `g_merged` (8192-entry merged-registry pointer array,
  32 KB) was commented as "PSRAM-resident" but actually sat in internal
  `.bss` — now genuinely placed in `.ext_ram.bss`; the `= {}` initialiser
  dropped (startup zeroes the section, same semantics).
- **tg_gw (S3 side)**: Telegram send staging `body`/`text_esc` (6.7 KB) to
  PSRAM — cold worker-task path.
- Net effect (`idf.py size`): P4 `.bss` 139,300 → 95,780 B (−43,520 B =
  device_shadow 10,752 + g_merged 32,768, exact). The tg_gw share lands in
  the S3 app's −35 KB sweep total. `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`
  verified in BOTH firmware sdkconfigs, so the attribute is effective on P4
  as well as S3.

### Added

- **zhc_adapter / zigbee_mgr**: wire the join-time `configure_write` hook so
  `ConfigStepOp::Write` steps actually transmit. embedded-zhc's runtime already
  invokes `ctx.configure_write` during configure, but nothing registered a
  transport, so it stayed null and Write steps were inert no-ops. Added
  `zhac_configure_write_fn_t` + a dedicated `zhac_adapter_register_configure_write`
  setter (separate from `..._register_configure_ex` so the existing caller's
  signature is untouched), a `configure_write_bridge` forwarding through the
  addr-mutex `g_cfg_ieee`/`g_cfg_nwk` globals exactly like `configure_read_bridge`
  (wired at both ctx-setup sites — configure path + inbound-decode path), and the
  `zhc_cfg_write_af` bridge backing it with `zigbee_zcl_write_attr`.
  `zigbee_zcl_write_attr` gained an optional trailing `manufacturer_code`
  parameter (default 0): non-zero builds a manufacturer-specific ZCL frame
  (FC=0x04, 5-byte header), mirroring `zigbee_zcl_read`'s manu branch exactly;
  the bridge forwards `manu` end-to-end. This makes lumi 0xFCC0 writes actually
  work — z2m emits them as `endpoint.write("manuSpecificLumi", {...},
  {manufacturerCode: 0x115f})` and Aqara hardware rejects a profile-wide write
  (the earlier "0xFCC0 is fine profile-wide / cluster id carries the
  specificity" rationale was wrong — the lib's own def/test thread
  `manu_code=0x115F` through to the transport). The default-0 param leaves
  every existing profile-wide caller (Tuya 0x8004, IAS CIE-address write)
  byte-for-byte unchanged. **NEEDS HARDWARE TEST** — host build cannot
  exercise the ZNP radio path.
- **device_shadow / hap_json**: per-device `throttle_ms` report rate-limit knob,
  carried over `DEVICE_OPTIONS_SET` and applied by the existing
  `shadow_pipeline_throttle_pass` (new `device_shadow_set_throttle_ms`, NVS-
  persisted). Caps the message flood from chatty Tuya-DP sensors (air-quality
  monitors) that report every few seconds with no device-side reporting-interval
  control. `hap_json_{encode,decode}_device_options_set` gained an optional
  `throttle_ms` field. (#84)

### Changed

- **zhc_adapter**: benign protocol housekeeping frames now log at debug as
  "(protocol frame, no state)" instead of the INFO "(no match)" line that
  read like a device-coverage gap — any ZCL Default Response (global cmd
  0x0B) and Tuya 0xEF00 MCU management (0x10/0x11 version, 0x24 sync-time,
  0x25 gateway-connection-status). Decode/shadow behaviour unchanged.

### Fixed — Critical

- **simple_rules / event_bus**: a self-feeding rule (`ON Event#x DO event x
  ENDON`) wedged the P4 main loop forever — the `event` action re-enqueued
  into the same queue `event_bus_drain` was draining with ticks=0, so the
  drain never returned, the watchdog rebooted, and the NVS-persisted rule
  re-wedged every boot. The old `MAX_DISPATCH_DEPTH` counter was dead code
  (delivery is queue-based; every hop is a fresh dispatch at depth 0) and is
  removed. `RuleEventPayload` now carries a `hop` TTL (`name` 96→95 B,
  external producers stay hop 0 via zero-init); the `event` action refuses
  to republish past `MAX_EVENT_HOPS` (8) and logs the offending rule id.
  New host test harness `simple_rules/test/host/` reproduces the wedge and
  verifies the cut. (simple_rules.cpp:411)
- **zhc_adapter**: the fallback pool (synthetic defs for unmatched devices)
  rebuilt a slot's `PreparedDefinition` + expose/fz/binding arrays IN PLACE on
  every `synth_definition()` call with no lock — while the radio task
  dispatched frames through the same pointers and httpd paths
  (`build_exposes_json` / `has_def`) triggered concurrent rebuilds: torn
  counts / nulled expose pointers in normal operation for any fallback
  device. The pool is now serialized by a FreeRTOS mutex (created from a
  global ctor, same pattern as `g_cfg_addr_mtx`), and a published def is
  never rewritten: each slot keeps an A/B double buffer — rebuilds (now
  gated on `built`/base/label change instead of unconditional) write the
  inactive half and publish by flipping the active index, so readers holding
  the old pointer keep seeing consistent bytes for one more generation
  (contract documented in `zhc_adapter_fallback.hpp`). LRU eviction (and
  `clear`) now notify a new internal hook
  `zhc_adapter_internal::invalidate_cached_defs_in(begin,end)` that clears
  any `IeeeSlot.cached_def`/`cached_supplement` pointing into the victim
  slot's storage before it is repurposed — previously the evicted device's
  frames silently kept decoding through the NEW device's def (cross-device
  state corruption). Eviction also picks a real victim now: `last_used_ms`
  is stamped from `esp_timer` on every touch instead of the hardcoded
  `now_ms=0` that always victimized slot 0. Costs ~25 KB extra .bss for the
  16-slot A/B halves. (zhc_adapter_fallback.cpp:455,92,406) **NEEDS
  HARDWARE TEST** — component is IDF-only; verified by host syntax check +
  reader/writer trace, full build gated on the IDF toolchain.
  Review follow-up: cache invalidation centralized in `reset_slot()` (now
  also covers the empty-slot realloc path), the decode-miss re-cache race
  closed via an ownership re-check under the pool mutex
  (`zhc_fallback::owns`), and `g_pool` moved to PSRAM (`EXT_RAM_BSS_ATTR`,
  freeing the full ~48 KB — including the pre-existing ~23 KB — of internal
  .bss).
- **zigbee_mgr**: hold pool mutex across the `on_tc_dev_ind` find-then-mutate
  sequence so a concurrent `pool_remove` (swap-with-last from user delete or
  ZDO_LEAVE_IND) can no longer relocate the entry between lookup and write,
  preventing corruption of an unrelated device's `nwk_addr`. (F-01)
- **zigbee_mgr**: collapse the two-call `pool_find_by_ieee` lookup in
  `do_interview` into a single locked find-or-create, eliminating the TOCTOU
  window where a delete between calls left `is_rejoin=true` but a freshly
  added pool slot, suppressing the support_state reset and clearing the
  shadow attrs for the wrong device. (F-02)
- **zap_store**: bump the persisted `cnt` BEFORE writing a new-device blob
  in `zap_store_save_device`, so a power loss between the two writes leaves
  a referenced-but-empty slot (caught by the load CRC check) instead of a
  written-but-unreferenced blob that load_devices would never see; prevents
  permanent loss of friendly name / configure state on hard crash. (F-03)

### Fixed — Important

- **zigbee_mgr**: the ZCL Default-Response TX gate is now spec-correct — it
  no longer answers global frames that are themselves *responses* (Read /
  Write Attributes Response, Configure-Reporting / Read-Reporting-Config
  Response, the Discover-* responses, Write-Structured Response) or
  Write-Attributes-No-Response (0x05). Previously every unsolicited unicast
  frame was ACK'd, so the coordinator sent a Default Response back at its own
  interview Read-Attributes Responses. Cluster-specific commands and the
  unsolicited Report Attributes (0x0A) stay DR-eligible, so the sleepy-Tuya
  retransmit suppression is unchanged. New helper
  `zcl_global_cmd_wants_default_response`.
- **zigbee_mgr**: switch `s_expected_rsp_cmd1` / `s_expected_src_nwk` from
  `volatile` to `std::atomic` with release/acquire ordering, and arm the
  filter BEFORE flushing the response semaphore in `wait_rsp`. Closes the
  ~700 µs micro-window where ZDO AREQs were dropped by `store_rsp` because
  the previous wait's cleared filter (`0xFF`) hadn't been re-armed yet —
  was the cause of spurious 3 s interview timeouts under load. (F-04)
- **zap_store**: stack-snapshot the device in the `zap_store_mark_dirty`
  table-full fallback before releasing the flush mutex and calling
  `save_device`. Prevents the interview path (which passes a raw pool
  pointer) from racing with `pool_remove` and persisting the wrong device
  under the original IEEE. (F-05)
- **device_shadow**: split `device_shadow_init` into init-only
  (mutex/queue/alloc/task spawn) and a new
  `device_shadow_restore_from_pool(pool, count)` that walks an
  already-loaded pool slice. Boot orchestrator on P4 now calls
  `zigbee_pool_init` + `zigbee_pool_restore_persisted` BEFORE
  `device_shadow_init`, then drives the restore from the populated pool
  under the pool lock. Eliminates the second NVS namespace open + the
  84 KB scratch PSRAM allocation + the O(n²) `save_device` blob scans
  that ran on every boot — boot is now flat instead of ~4 s for a
  200-device fleet. `zigbee_mgr_init` no longer calls
  `zigbee_pool_init` / `zigbee_pool_restore_persisted` (responsibility
  moved up to the boot orchestrator). (F-06)
- **zhc_adapter**: guard the module-level `g_cfg_ieee` / `g_cfg_nwk`
  globals with a FreeRTOS mutex covering the configure call sequence, the
  ZCL dispatch sequence, and `set_runtime_addr`. Prevents the dual-core
  P4 race where a parallel `try_decode` rewrote the destination address
  mid-configure and routed `configure_cmd_bridge` ZCL frames to the
  wrong device. Pushing addressing into `RuntimeContext` is the proper
  fix but requires upstream library signature changes; deferred. (F-07)
- **zigbee_mgr**: remove `extern ZapDevice* s_pool` / `extern uint16_t
  s_pool_count` from the public `zigbee_pool.h`, give the storage static
  linkage in `zigbee_pool.cpp`, replace the inline accessors with
  out-of-line versions, and move the `zigbee_pool_remove` implementation
  from `zcl_commands.cpp` into `zigbee_pool.cpp` next to the storage.
  Contributors can no longer bypass the pool mutex by indexing the array
  directly. (F-08)
- **zigbee_mgr**: bump `CONFIGURE_QUEUE_DEPTH` from 16 to `ZAP_MAX_DEVICES`
  (200) and fall back to `schedule_retry(1 s)` on queue-full instead of
  silently dropping. Always-on routers (Tuya dimmers, Hue) that never
  rejoin no longer get stranded in `ConfigureState::PENDING` after a
  coordinator-restart storm. (F-09)

### Changed — Medium

- **zap_store**: drop the misleading "NVS v0" string from the init log
  (the schema version is the meaningful axis; the namespace name was being
  confused as a parallel version axis), and add a long-form migration
  contract to the `zap_store.h` public header documenting when to bump
  `ZAP_STORE_SCHEMA_VERSION` versus when to introduce a new NVS namespace.
  The "zap_v0" NVS namespace itself is intentionally NOT renamed — that
  would orphan existing deployments. Rename deferred. (F-10)

### Fixed — Critical (HAP stack review, 02-hap-stack.md)

- **hap_protocol**: rewrite the v3 wire-layout comment in
  `include/hap_protocol.h` for v4 and lock the preamble version byte to
  `HAP_VERSION` via `static_assert(HAP_PREAMBLE[3] == HAP_VERSION)`.
  Prior comment trailed the implementation by a whole version, so a
  third-party reader following the header to build a peer would fail
  `HAP_DECODE_BAD_VERSION` and `HAP_DECODE_BAD_HDR_CRC`. The static
  assert prevents bumping either constant without the other.
  (HAP F-03)

### Fixed — Important (HAP stack review, 02-hap-stack.md)

- **hap_session**: correct the public `hap_session_tick()` comment in
  `include/hap_session.h` — was "100 ms ACK timeouts, retransmits up to
  3x", impl is `ACK_TIMEOUT_MS = 1000` / `MAX_RETRIES = 5` (~5 s budget).
  Callers sizing response budgets from the header underestimated retry
  by 5×. (HAP F-04)
- **hap_protocol**: author a 400+ line spec-grade `README.md` covering
  the v4 wire format, two-stage SPI DMA framing, CRC algorithms and
  polynomials, the full HapMsgType registry, ACK/SEQ correlation
  semantics, sequence-number lifecycle, and SYNC / HEARTBEAT control
  flow. Prerequisite for fuzz harness and alternative-transport
  bindings. (HAP F-06)

### Changed — Medium (HAP stack review, 02-hap-stack.md)

- **hap_protocol**: add `HAP_DECODE_RESYNC = 7` and emit it from
  `hap_decode_stream` when the scanner locates a fresh PREAMBLE
  candidate after a bad head. Callers previously saw the original
  decode error (e.g. `HAP_DECODE_BAD_HDR_CRC`) with `*consumed = i`,
  which mis-attributes the failure in logs. Equivalent to a CRC error
  for retry purposes — `hap_decode_with_counters` recognises the new
  code without bumping a per-failure metric (the upstream error metric
  was already bumped on the first decode attempt; `METRIC_HAP_RESYNC_BYTES`
  still tracks the byte loss). Existing
  `test_hap_frame.cpp` "stream decode skips corrupted prefix" updated
  to assert `RESYNC` instead of the previous `BAD_MAGIC`. (HAP F-09)

### Fixed — Critical (net-core glue review, 04-net-core-glue.md)

- **rule_store**: add `bool* out_tombstoned` out-param to
  `rule_store_load_overlay` and check it in `rule_store_load` so a
  pending-but-not-yet-flushed tombstone short-circuits before the NVS
  fallthrough. Previously the overlay returned `false` for both
  "tombstoned" and "not found", letting deleted rules reappear from NVS
  for up to 5 s (flush-task period) and permanently after a power-cut
  before flush. (F-02)

### Fixed — Important (net-core glue review, 04-net-core-glue.md)

- **cron_parser**: rewrite DOM/DOW evaluation in `cron_matches` and
  `cron_next` as a 4-quadrant table — `*` on a field is now treated as
  the vacuous match it is per POSIX/Vixie. A pair like `0 8 1 * 1`
  now fires every 1st of the month OR every Monday at 08:00 (POSIX OR
  semantics), where it previously fired only on Mondays that also fell
  on the 1st. Added fixture tests for all four quadrants plus a
  `cron_next` assertion. (F-06)
- **mqtt_gw**: surface the silent drop path of `mqtt_gw_publish`
  through a new `METRIC_MQTT_DROPPED_MSGS` counter so operators can
  detect broker stalls and log-storm saturation. Drop path stays
  silent w.r.t. ESP_LOG (log-pipeline recursion is the reason it was
  silent in the first place), but the counter surfaces in `/metrics`.
  (F-07)
- **mqtt_gw**: default `CONFIG_MQTT_BROKER_URL` to empty string in the
  component Kconfig and refuse to start the client in `restart_client`
  when the runtime broker URL is empty. Previously the Kconfig
  fallback silently connected to whatever URL a developer had baked
  into their local sdkconfig — open-source distribution and
  supply-chain hazard. (F-09)
- **metrics**: register `METRIC_MQTT_DROPPED_MSGS` in the shared
  metric registry; needed by F-07.

### Fixed — High (P2 findings review, zhc_adapter slot table + decode locking)

- **zhc_adapter**: the per-IEEE slot table (`g_slots` / `RuntimeStore
  g_store`) was capped at 32 (`kMaxDevices`) while the network holds up
  to `ZAP_MAX_DEVICES` (200). Device 33+ aliased onto slot index 0 —
  permanently sharing device 0's `RuntimeStore` entry (press/hold timers,
  Tuya action de-dup state corrupted across unrelated devices) and never
  getting a def cache, so EVERY frame re-walked the 5500-def × 3-pass
  registry on the radio task. Capped to `ZAP_MAX_DEVICES` (single source
  of truth, included from `zap_common`); both `g_slots` (~4.8 KB) and the
  grown `g_store` (~10.4 KB) moved to PSRAM via `EXT_RAM_BSS_ATTR`
  (warm-path, never ISR) so the bump costs zero internal DRAM — the
  32-entry `g_store` previously sat in internal `.bss`, so this nets a
  small dram0 *saving* on S3. On genuine overflow the device is dropped
  with a log-once `ESP_LOGE`, never aliased to slot 0. (F §9 def 1, :221)
- **zhc_adapter**: `g_slots` / `g_slot_count` were mutated lock-free from
  five tasks (radio `try_decode`, `configure`, command `dispatch_and_send`,
  interview `register_endpoint`, httpd `resolve_supplement`) → duplicate
  slots + torn `cached_def` reads. Added `s_slots_mtx` (global-ctor mutex,
  matching the fallback pool's `PoolMtxInit` style) guarding the
  append-only table and all lookups; callers now go through
  `snapshot_slot` / `store_cached_defs` / `clear_cached_defs_for` so the
  radio task never dereferences `g_slots` without the lock. Hold times are
  short — NO registry walk / synth / radio I/O under the mutex.
  **Lock order**: `s_slots_mtx` and the fallback `g_pool_mtx` are NEVER
  nested — slot resolve releases before any `owns()`/synth takes the pool
  lock, and the eviction walk (`invalidate_cached_defs_in`) holds the pool
  lock but touches `g_slots` via word-atomic pointer clears + the
  append-only invariant, so no inversion is possible. (F §9 def 2, :219)
- **zhc_adapter**: `try_decode` (radio RX hot path) blocked `portMAX_DELAY`
  on a shared addressing mutex (`g_cfg_addr_mtx`) that `zhac_adapter_
  configure` held across `run_configure` — including 1500 ms Wait steps
  and bind/report radio round-trips — causing multi-second frame-intake
  stalls and a deadlock if a configure hook awaited a response the blocked
  RX task delivers. **Removed the cross-call address globals
  (`g_cfg_ieee` / `g_cfg_nwk` / `g_cfg_addr_mtx`) entirely.** The
  library's `configure_*` bridge fn-ptrs carry the per-call
  `device_index`; since the slot table is append-only that index stably
  identifies the device, so each bridge now resolves its OWN destination
  from `g_slots[idx]` (`ieee` + a new per-slot `cfg_nwk`, latched by
  `zhac_adapter_set_runtime_addr` / `configure`). `try_decode` takes NO
  lock for addressing — a configure on one device and a decode on another
  use different slots and can't collide. The Tuya MCU sync-time / dataQuery
  response path threads the per-call nwk through `ctx.device_nwk` from the
  same slot, so converter replies route to the correct node.
  (F §9 defs 3+4, :1086 / :1087)
- **zhc_adapter**: unmatched devices are now negative-cached — a resolved
  no-match tags the slot with a distinct `kMissSentinel` def-ptr (separate
  from the `cached_supplement == primary` sentinel) so their frames skip
  the 5500-def registry re-walk; cleared on `register_endpoint` /
  `fallback_clear` / `invalidate_def_cache` so a device that later gains
  cluster data and matches via synth is not masked. The per-frame "no
  definition" resolve log demoted INFO → DEBUG. (F §9 def 5, :1001)
- **zhc_adapter**: `dispatch_and_send` (command path) re-resolved the
  definition on every command (full registry walk, or a fallback rebuild
  for synth devices). It now reuses the per-IEEE `cached_def` that
  `try_decode` maintains — snapshotted under `s_slots_mtx` and revalidated
  via `zhc_fallback::owns()` (one-generation A/B lifetime rule) before
  use, falling back to a fresh resolve only on miss. (F §9 def 6, :1137)
- **zhc_adapter**: the ESP-IDF one-shot timer pool raced between the caller
  (`idf_timer_schedule` / `_cancel`, decode/configure tasks) and the
  `esp_timer` service task (`idf_timer_fire_thunk`) on the slot's `in_use`
  / `handle` fields — a `_cancel` concurrent with a fire opened a
  double-`esp_timer_delete` window and an ABA cancel of a reused slot id.
  Slot transitions now run under a `portMUX` critical section (spinlock —
  fire-thunk must not block), the deletable handle is claimed under the
  lock and deleted outside it, and the `TimerId` is generation-tagged
  (`gen << 16 | slot+1`) so a cancel of a slot reused since the id was
  minted is a no-op. (F §9 def 7, :166)
- **zhc_adapter (CMake)**: added `zap_common` to `PRIV_REQUIRES` for the
  `ZAP_MAX_DEVICES` header.
- **HW-GATE**: host build cannot exercise the radio path. Pending hardware
  verification: decode burst during another device's configure (no
  stall/deadlock), Tuya sync-time frames route to the correct nwk, and the
  33rd+ device gets a real decode + its own runtime state (no index-0
  aliasing).

### Fixed — High (P1 findings review, zigbee_pool)

- **zigbee_mgr / zigbee_pool**: new locked-visitor API
  `zigbee_pool_with_device(ieee, fn, ctx)` /
  `zigbee_pool_with_device_by_nwk(nwk, fn, ctx)` — runs `fn` under the
  pool's internal recursive mutex (the same one `zigbee_pool_lock()` and
  `pool_remove()` take), so the `ZapDevice*` handed to `fn` cannot be
  retargeted by a concurrent swap-with-last remove for `fn`'s duration.
  `pool_find_by_ieee` / `pool_find_by_nwk` doc-comments now spell out the
  hazard: the returned pointer is only valid under `zigbee_pool_lock()` —
  snapshot under lock (house pattern, `zhc_shadow_bridge.cpp`) or use the
  visitor; plus `zigbee_pool_snapshot(ieee, out)` /
  `zigbee_pool_snapshot_by_nwk(nwk, out)` — locked find+copy convenience
  wrapping the snapshot pattern for pure-copy callers. (F6/F35)
- **zigbee_mgr**: `zcl_attr_task` no longer dereferences the
  `pool_find_by_nwk` pointer across the liveness write and the
  multi-second `zhac_adapter_try_decode` — find + liveness stamp +
  522 B snapshot now happen under one lock and the decode runs on the
  detached copy (`zigbee_mgr.cpp:742` pre-fix). `on_zdo_leave_ind`
  soft-removes via the locked visitor and marks NVS-dirty from a
  detached snapshot outside the mutex (`:801` pre-fix). (F6/F35)
- **zigbee_mgr**: `do_interview` no longer writes through a stale pool
  pointer across multi-second blocking ZNP I/O (the documented F6/F35
  residual at `zigbee_interview.cpp:269`). The ZDO/Basic pipeline now
  runs on a detached `work` copy snapshotted in the existing
  find-or-create critical section; results are committed field-by-field
  under a re-acquired lock at the end — preserving concurrent mid-interview
  mutations (rejoin `nwk_addr` refresh, rename, leave/rejoin flags,
  liveness) and yielding to the late-identity promotion path
  (`zigbee_identity.cpp`) when it won the race, exactly as the old code
  did. If the device was hard-removed mid-interview the commit is
  skipped — results dropped, no resurrection. Rejoin fast-path
  (`:499` pre-fix) and the per-attempt nwk re-read (`:537` pre-fix) in
  `task_interview`, plus `zigbee_interview_trigger`, now hold the lock
  across find + read/mutate. (F6/F35)
- **zigbee_pool**: `s_hash_dirty` was missing `static` — internal hash
  state leaked into the global namespace.

### Fixed — High (P1 findings review, event_bus)

- **event_bus**: drain-vs-unsubscribe use-after-free — `event_bus_drain`
  read the subscriber table, blocked in `xQueueReceive`, and invoked the
  handler with no lock at all; a concurrent `event_bus_unsubscribe` could
  `vQueueDelete` the very queue the drain was blocked on and null the
  `std::function` it was about to call. Drains now resolve the slot under
  the bus lock, pin the queue with a per-slot `inflight` count across the
  unlocked receive, and re-validate the subscription generation after every
  wake before dispatching (on a private handler copy, taken once per drain
  call). Unsubscribe never deletes a queue with users in flight: it marks
  the slot dying, wakes blocked drainers with a poison event, and the queue
  is reaped by a later publish/subscribe/drain once `inflight` hits 0
  (`s_dying` gates the scan, so the publish hot path pays one compare).
- **event_bus**: publish held the single global mutex across the whole
  fan-out including user filter callbacks — one slow filter stalled every
  publisher, and filters re-entered the bus with the lock held (cross-task
  ordering deadlock surface; device_shadow publishes while holding its own
  mutex). Publish now snapshots queue handles + filter copies (copied only
  when non-null — no in-tree subscriber sets one) under the lock and
  evaluates filters / sends outside it, pinned by `inflight`.
- **event_bus**: handles are now generation-stamped
  (`[type|gen|pos]` packing, still `uint16_t`/opaque) and bumped on both
  subscribe and unsubscribe — a stale double-unsubscribe after slot reuse
  previously deleted the new subscriber's queue; now it is rejected and
  logged. Residual: `uint8_t` gen wraps after 256 sub/unsub cycles on one
  slot (documented; memory-safe either way, and nothing in-tree even calls
  unsubscribe today).
- **event_bus**: `xQueueCreate` failure in subscribe was `configASSERT`-only
  — with asserts compiled out the null queue was stored and the handler ran
  synchronously under the global lock. Now unlocks and returns
  `EVENT_SUB_INVALID` (the queue-less direct-handler publish path is gone
  with it).
- **event_bus**: new `event_bus_drain_handle(handle, timeout_ms)` drains
  exactly one subscription; `event_bus_drain(type, …)` is kept (deprecated
  by comment — `[[deprecated]]` would `-Werror` the in-tree single-
  dispatcher main loop, which intentionally drains all types in one task)
  and rebuilt on the same gen+inflight core, preserving its
  timeout-on-first-queue semantics.
- **event_bus**: unsubscribe also clears the slot's `filter` (its captures
  leaked before); `event_bus_init` is re-init-guarded (warn + no-op — a
  second call used to wipe the table, leaking every live queue and
  orphaning all subscriptions; house style per hap_session Q19);
  `EVENT_TYPE_COUNT` now derives from a new `EventType::_COUNT` enum
  sentinel instead of a hand-maintained `11` (source-only; the 96-byte
  payload ABI asserts are untouched). Host test harness added at
  `components/event_bus/test/host/` reusing the simple_rules shims (which
  gained a one-shot `stub_queue_fail_next_create()` knob); also removed a
  stray `</content>` paste artifact that ended this file.

### Fixed — High (P1 findings review, device_shadow)

- **device_shadow**: no flash I/O or bus publish under `s_mutex` any more —
  the shadow lock is now a leaf. Pre-fix, `device_shadow_process` (radio RX
  path) committed attr blobs to NVS while holding the lock (:412), the
  task_shadow sweep held it across the FULL 200-entry table doing sequential
  `nvs_set_blob`+`commit` (:446), and `emit_zcl_attr` published to the event
  bus under it (:334) — nesting the shadow lock over the bus lock (deadlock
  surface for any bus filter touching shadow API) and stalling the radio
  path, readers and the FreeRTOS timer task for tens-hundreds of ms per
  flash commit. ALL attr persistence is now a dirty-mark consumed by the
  task_shadow sweep, which cycles the locks per entry (lock → serialize into
  a task-owned PSRAM scratch + clear flags → unlock → publish + flash write
  outside). Failed writes re-mark dirty after the interval stamp, giving an
  `NVS_MIN_INTERVAL_S` backoff instead of hammering a failing flash every
  100 ms. Worst-case added persistence latency is one sweep period (~100 ms,
  was: immediate when interval-eligible). Config setters split the F26
  dedupe into decide-under-lock / write-outside-lock halves (`CfgPersist`),
  and `clear_attrs` erases its NVS key after unlock. Documented residual of
  that move: a sweep flash write already in flight when `clear_attrs` erases
  the key can land after the erase and resurrect the pre-clear blob until the
  next clear/sweep persist cycle — RAM state stays correct, and only a reboot
  inside that window would load the stale blob.
- **device_shadow**: ZCL_ATTR events are staged under the lock and published
  after `xSemaphoreGive` via a new `s_emit_mutex` (always taken BEFORE
  `s_mutex`, owns the shared PSRAM staging buffer, held across the publish)
  — preserves the old publish-order totality while the bus (hardened in
  `22217df`) runs filters in the publisher's task with no shadow lock held.
  Read-only API (`get_attrs`/`get_config`) takes `s_mutex` alone and is no
  longer stalled by publishes or flash writes.
- **device_shadow**: `device_shadow_restore_from_pool` mutated
  `s_shadow`/`s_count` and loaded through the shared `s_attr_blob` scratch
  with NO lock (:500), racing the already-spawned task_shadow iterating the
  table every 100 ms. NVS reads now land in a boot-only PSRAM scratch
  outside the lock, the table install runs under `s_mutex`, and
  `DEVICE_JOIN`/`zap_store_mark_dirty` fire after release. (Spawning
  task_shadow after restore instead was rejected — restore is called by
  firmware after `init()` returns, so reordering needs a split init/start
  API across both cores.)
- **device_shadow**: the occupancy-timeout callback blocked the SHARED
  FreeRTOS timer service task on `s_mutex` with `portMAX_DELAY` (:248) —
  while an NVS sweep held the lock, every software timer in the firmware
  froze. The callback is now lock-free: zero-timeout enqueue of
  `{ieee, kind}` onto the (renamed, unified) task_shadow queue, with a
  per-entry fallback flag + log-once when full; the synthetic occupancy=0
  runs on task_shadow under proper locking, and an `xTimerIsTimerActive`
  guard drops timeouts made obsolete by a fresh occupancy=1 re-arm (a race
  the old run-in-callback code also had, narrower).
- **device_shadow**: debounce `xTimerCreate` failure fell through to
  `xTimerReset(NULL)` and tripped `configASSERT` (:396); now guarded like
  the occupancy timer, with `debounce_pending_flush` set as fallback so the
  merged attrs flush via the sweep instead of sitting in `pending` forever.

**NEEDS HARDWARE TEST** — full 200-device sweep under live radio traffic,
occupancy timers firing during a sweep, and ZCL_ATTR emit-order parity
need on-device verification.

### Fixed — High (P1 findings review, flush writeback)

- **zap_store / rule_store**: flush protocol cleared a slot's dirty state
  BEFORE its NVS write completed (`zap_store_flush_slot` :81,
  `rule_store_flush_slot` :70 pre-fix), so a concurrent
  `flush_now`/`flush_device` saw "nothing dirty" and returned while the
  write was still in flight — breaking the shutdown/OTA durability
  contract (the P4/S3 flush-before-restart calls could reboot mid-write),
  and letting rule_store overlay readers fall through to stale NVS during
  the commit window. Both dirty tables now run a
  DIRTY → FLUSHING → CLEAN/FREE state machine (replacing the occupancy
  bool): the slot stays visible and owned for the whole NVS write
  (transitions under the existing mutex, I/O outside it), a `remarked`
  flag records marks that land mid-write (settle then leaves the slot
  dirty so the newer data flushes next cycle), and a failed write reverts
  the slot in place for next-tick retry — eliminating the old
  re-queue-into-a-free-slot path, which in rule_store could insert a
  stale snapshot alongside a newer mark for the same `rule_id`
  (duplicate entries; index-ordered flushing could persist the stale
  copy last, :88 pre-fix) and which needed the F37 full-table
  synchronous-save fallback (now superseded on the retry path; the
  `mark_dirty` table-full fallback is unchanged).
- **zap_store / rule_store**: `flush_now()` (and zap's
  `flush_device()`) are now true durability barriers: they wait
  (bounded poll, 10 ms × ≤5 s) for FLUSHING slots owned by the tick task
  to settle, with a second pass for slots re-marked during those writes
  — on return, state pending at call time is on flash. Both are
  task-context-only (vTaskDelay); all existing callers qualify
  (P4 `esp_register_shutdown_handler` handlers run in the task calling
  `esp_restart`; S3 OTA handler task).
- **zap_store**: `flush_device(ieee)` resolved the slot index under the
  mutex, released it, then flushed the index (:169 pre-fix) — the slot
  could settle and be reused for a different IEEE in that window,
  force-flushing the wrong device. The flush attempt now revalidates the
  expected IEEE under the flush lock, and slot reuse during a write is
  structurally impossible (the free-list skips non-FREE slots, and a
  FLUSHING slot is not FREE).

### Fixed — High (P1 findings review, NVS error propagation)

- **zap_common**: new header-only `nvs_checked.h` — `nvs_seq(&acc, op,
  TAG, "what")` logs every failing NVS op and accumulates the first
  error of a multi-op sequence, making the honest check-every-return
  pattern a one-liner. Host ctest suite added at `zap_common/test/host/`
  (local esp_err/esp_log shims with an ESP_LOGE counter).
- **zap_common**: polish fold — `nvs_seq` accepts `acc == nullptr` for
  best-effort sites that only want per-op logging (host test added);
  rule_store / device_shadow best-effort cleanups drop their dead
  accumulators. `device_shadow_clear_attrs` gates its summary line: the
  unconditional "Cleared" INFO becomes a WARN ("RAM cleared; NVS erase
  failed — cached attrs may resurface on reboot") when the erase/commit
  failed. Log tense honesty: "retried / re-wiped next boot" → "will
  retry / will re-wipe next boot" (zap_store, device_shadow, rule_store).
- **zap_store**: the schema-mismatch wipe ignored
  `nvs_erase_all`/`nvs_set_u16`/`nvs_commit` (:107 pre-fix) — a failed
  erase followed by the version overwrite would present stale-layout
  blobs as current. The version marker is now written only after a clean
  erase and every op is checked (first-boot marker write checked too).
  "Device saved" was logged even when the commit failed (:195 pre-fix);
  the log is gated on the commit now and the commit error is logged (the
  return value was already honest). The delete-path erase-all/rewrite
  loop ignored per-key erase/set errors and committed anyway
  (:259-:265 pre-fix) — it now aborts WITHOUT the commit on the first
  failure, so a half-compacted slot table can never become durable.
- **rule_store**: the boot-time schema check ignored its
  `set_u16`/`commit` returns (:91 pre-fix) — a failed marker write
  silently re-wiped the rule store on every boot. Each op now logs its
  failure (marker written only after a clean wipe). Corrupt-entry
  cleanup erases (load + load_all) stay best-effort but log failures.
- **rule_store**: tombstone tri-state (T9 follow-up).
  `rule_store_delete` collapsed "not found" and "erase/commit failed"
  into one `false`, and the flush settle forced tombstones ok — a
  genuine erase failure cleaned the tombstone and the deleted rule
  resurrected from NVS on reboot. New internal
  `rule_store_delete_err()` distinguishes `ESP_OK` /
  `ESP_ERR_NVS_NOT_FOUND` / failure; the flush settles not-found
  (nothing was stored) and keeps the slot pending for next-tick retry on
  real failures, per the T9 FLUSHING protocol. Public bool API and
  semantics unchanged (no external callers; not-found no longer spams
  ESP_LOGE from the tombstone path).
- **device_shadow**: the v7 version bump ignored
  `erase_all`/`set_u8`/`commit` (:469 pre-fix) — a failed erase plus the
  marker overwrite would hide stale v6 blobs behind the v7 marker. The
  marker is now written only after a clean erase; the attr-cache clear's
  `erase_key`+`commit` are checked too (not-found stays silent — the
  device may never have persisted).
- **zap_store / rule_store flush**: `xTaskCreate` returns were ignored
  and `s_task_started` stayed true on failure (zap :206 pre-fix) — dirty
  marks would defer into a table no task ever drains (silent persistence
  loss). On create failure the flag rolls back so marks fall through to
  the direct-save/delete path, and the failure is logged.
- **simple_rules**: the TIMER action's block-time-0
  `xTimerChangePeriod`/`xTimerReset`/`xTimerStart` (and `xTimerCreate`)
  returns were ignored (:364 pre-fix) — on a full timer command queue
  the timer action was silently lost. Arm failures now warn once per
  boot.
