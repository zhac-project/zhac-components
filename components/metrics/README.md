# metrics — counters and timers inside the firmware

A build option, **on by default**. The firmware counts decode times, dropped
MQTT messages, Zigbee frames and Lua use in fixed memory: no heap, no locks.
The hub serves the numbers as Prometheus text at `GET /metrics`
(`zhac-wired-core/main/api_metrics.cpp`), while Metrics is on in Settings.

These are not the numbers of the Info page and of "Stream metrics to MQTT":
those come from `zhac-wired-core/main/sys_diag.cpp` and do not need this
component.

## Leave it out

`idf.py menuconfig` → Component config → Metrics engine → "Count internal
metrics and serve them at GET /metrics", or in an `sdkconfig.defaults` file:

```
CONFIG_METRICS_ENABLED=n
```

That saves about 7 KB of flash and 1 KB of internal RAM. Every `_METRIC_*`
macro then compiles to nothing and the functions are empty stubs, so no call
site needs an `#if`.

| Option | Default | What it does |
|--------|---------|--------------|
| `CONFIG_METRICS_ENABLED` | y | the whole engine |
| `CONFIG_METRICS_NUM_SHARDS` | 2 | one set of counters per core |
| `CONFIG_METRICS_ENABLE_MEMORY_METRICS` | y | heap values in `update_memory_snapshot()` |
| `CONFIG_METRICS_ENABLE_TEXT_DUMP` | y | `dump_text()` |
| `CONFIG_METRICS_ENABLE_PROMETHEUS_EXPORTER` | y | `prometheus_format()` |
| `CONFIG_METRICS_ENABLE_MQTT_EXPORTER` | n | `mqtt_format_snapshot_json()` |
| `CONFIG_METRICS_EXPORT_PREFIX` | `zhac` | prefix of the Prometheus names |

## Record

```cpp
#include "metrics/metrics_macros.h"

_METRIC_TIMER_SCOPE(METRIC_ZHC_DECODE);          // until the end of the scope
_METRIC_COUNTER_INC(METRIC_MQTT_DROPPED_MSGS, 1);
_METRIC_VALUE(METRIC_LUA_COROUTINES_LIVE, n);
```

Recorded today: `zhc_adapter` (decode time, frames, cache hits), `device_shadow`
(process time), `mqtt_gw` (dropped messages), `lua_engine` (heap, coroutines,
errors, yields, dropped events).

A new metric is one line in `include/metrics/metric_registry.def`; the enum and
the table are both made from it. Add only what is recorded somewhere:
`GET /metrics` shows every entry.

## Read

```cpp
#include "metrics/metrics.h"
#include "metrics/metrics_export_prometheus.h"

metrics::init();                                  // once at boot
metrics::update_memory_snapshot();                // heap values, before each read
size_t n = metrics::dump_text(buf, sizeof buf);   // or prometheus_format(buf, sizeof buf)
```

`read_timer`, `read_counter` and `read_value` give one metric; they return
false for an id of another kind. A formatter always ends the text with a NUL
and cuts it when the buffer is too small.

## Rules

- No heap in the core or in the formatters.
- All fields are relaxed atomics: a reader can see `count` one step ahead of
  `sum`.

## Test

`test/` is an ESP-IDF project for a board; its `sdkconfig.defaults` turns the
engine on.
