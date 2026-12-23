# mqtt_gw

The hub's MQTT client: one connection to the configured broker, for every task that publishes (Home Assistant bridge,
rules, scripts, log sink) and for one inbound subscription.

`mqtt_gw_publish` copies the message into a queue and returns at once; the worker task `mqtt_pub` hands it to
`esp-mqtt`. A caller therefore never waits for the network. With the queue full the message is dropped and counted.

`mqtt_gw_cfg.cpp` judges what the user enters (broker address, topic prefix, client id) and says what is wrong with it;
`zap_tls` checks an `mqtts://` broker. The full API, with one comment per function, is `include/mqtt_gw.h`.

## Topic structure

z2m-compatible. The root prefix is configurable (default `"zhac"`); operator
can run two controllers on one broker by giving each a unique root.

```
<root>/devices/<IEEE>/<key>              one retained value per attribute (ha_bridge, when on)
<root>/devices/<IEEE>/<key>/set          commands in (ha_bridge, when on)
<root>/availability                      online / offline (retained, Last Will)
<root>/bridge/config                     bridge configuration
<root>/bridge/request                    inbound requests
<root>/bridge/response                   outbound responses
<root>/log/<level>                       log lines (mqtt sink)
<root>/status                            system status
```

Use `mqtt_gw_format_topic(buf, cap, "log/info")` to compose a topic; it
joins the configured root and suffix with `/` and returns bytes written
(or -1 on overflow).

## NVS storage

All MQTT settings live in NVS namespace `mqtt_cfg`, written by the hub's settings
handlers and read at boot.

| Key          | Type | Description                                         |
|--------------|------|-----------------------------------------------------|
| `enabled`    | u8   | 0/1; gates whether the client starts at all         |
| `broker_url` | str  | Full MQTT URI (e.g. `mqtt://192.168.1.10:1883`)      |
| `root_topic` | str  | Topic prefix (32 chars max)                         |
| `client_id`  | str  | MQTT client id (32 chars max)                       |

## Threading

One mutex owns the client's life (create, start, stop, reconnect, subscribe) and the settings it is built from. Never take
it inside the MQTT event handler or in `mqtt_gw_publish`. The RX callback runs on the esp-mqtt task: keep it short.

## Error and failure modes

| Log line                                                  | Meaning                                                  |
|-----------------------------------------------------------|----------------------------------------------------------|
| `I MQTT connected`                                        | esp-mqtt has TCP+CONNACK with broker.                    |
| `I MQTT subscribed to <filter> qos=N`                     | After connect (or after `mqtt_gw_subscribe` while up).   |
| `W MQTT disconnected (fail K/20)`                         | Reconnect underway. esp-mqtt does its own backoff.       |
| `E MQTT auto-disabled after 20 consecutive failures`      | `MQTT_MAX_FAILS` exceeded; client destroyed. Operator must `mqtt_gw_start` (or reboot) to retry. Prevents log floods on a permanently bad URL. |
| `E mqtt init failed`                                      | `esp_mqtt_client_init` returned NULL — usually bad URL. |
| `E MQTT error type=N`                                     | TLS, transport, or DNS error from esp-mqtt event.        |
