# zigbee_mgr

The protocol-neutral half of Zigbee: the device pool, the unhandled-frame log, identity parsing, the configure queue,
and the bridge from decoded values to the shadow and the event bus. There is no radio here. The radio is the firmware's
backend, `zhac-wired-core/components/esp_zigbee_backend` (Espressif's esp-zigbee-lib).

| File | What it does |
|---|---|
| `zigbee_pool.cpp` | Known devices in PSRAM behind a recursive mutex |
| `zigbee_diagnostics.cpp` | Frames no definition understood: a 32-slot ring and a short log per device |
| `zigbee_identity.cpp`, `zigbee_interview_utils.cpp` | Model and manufacturer from Basic-cluster frames, also the late ones |
| `zigbee_configure_queue.cpp` | Binds and reporting after the interview, with retries |
| `zhc_shadow_bridge.cpp` | Decoded value -> `device_shadow` -> event bus; the device list for polling; reset intervals |
| `zcl_seq.cpp` | The transaction number of every outbound ZCL frame |

## Radio operations (`include/zigbee_mgr.h`)

Declared here, defined by the backend: `zigbee_permit_join`, `zigbee_zcl_group_add` / `_remove`,
`zigbee_zcl_get_group_membership`, `zigbee_mgr_coordinator_ieee`, `zigbee_zdo_bind` / `_unbind`, `zigbee_leave_req`,
`zigbee_interview_trigger`, `zigbee_force_recommission`. `zigbee_pool_remove` and `zhc_shadow_resume_timers` are this
component's own.

## In-memory pool (`include/zigbee_pool.h`)

PSRAM-backed (200 × 522 B = ~104 KB), fall-back to internal RAM if PSRAM
alloc fails. Two open-addressing hash tables (256 slots each, Knuth's
multiplicative hash) provide O(1) lookups by IEEE and NWK.

```cpp
void        zigbee_pool_init();
void        zigbee_pool_lock();
void        zigbee_pool_unlock();
void        zigbee_pool_mark_dirty();   // rebuild hash on next lookup

ZapDevice*  pool_find_by_ieee(uint64_t ieee);   // O(1)
ZapDevice*  pool_find_by_nwk (uint16_t nwk);    // O(1)
ZapDevice*  pool_add ();                        // append, nullptr if full
void        pool_remove(uint16_t idx);          // rare — rebuilds hash
inline ZapDevice* pool_all  () { return s_pool; }
inline uint16_t   pool_count() { return s_pool_count; }
```

**Concurrency:** the pool is shared between the interview task, the ZCL
task, and the REST and WebSocket handlers. The
public lookups take a recursive internal mutex. Use the advisory pair
`zigbee_pool_lock/unlock` around any sequence that must be atomic
(e.g. find-then-iterate-endpoints), and call `zigbee_pool_mark_dirty()`
after **any** in-place mutation to a hashed field (`ieee_addr`,
`nwk_addr`) — forgetting this causes rejoins to fail with
"AF_INCOMING from unknown nwk=…" because the hash still maps the old
nwk to the slot.

## Configure queue (`include/zigbee_configure_queue.h`)

Separates the slow,
retry-friendly **configure** (binding, `Configure Reporting` setup,
cluster-specific writes, vendor activation) from the synchronous
interview. A dedicated worker:

- never blocks the interview task on a flaky bind round-trip;
- retries failures with exponential backoff;
- dedupes via `ConfigureState::DONE` so rejoins don't spam the
  binding-table on constrained devices.

```cpp
void zigbee_configure_init();                 // start the worker
void zigbee_configure_enqueue(uint64_t ieee); // idempotent
```

## Diagnostics (`include/zigbee_diagnostics.h`)

32-slot LRU ring keyed by `(cluster, attr_or_cmd, is_cmd)`.
Repeats bump a counter rather than flooding the ring.

```cpp
struct ZbUnhandledFrame {
    uint16_t cluster_id;
    uint16_t attr_or_cmd_id;   // is_cmd == 0: the first attribute id of a report / read response; else the command id
    uint8_t  is_cmd;           // 0 = attr, 1 = cmd
    uint8_t  _pad;
    uint32_t count;
    uint32_t last_seen_s;
    uint64_t last_ieee;
};

void      zb_diag_init();
ZbFrameId zb_diag_frame_id(const uint8_t* zcl, size_t len);   // the one id parse; never reads past len
void      zb_diag_record_unhandled(uint16_t cluster, const uint8_t* zcl, size_t len, uint64_t ieee);
uint16_t  zb_diag_snapshot         (ZbUnhandledFrame* out, uint16_t max);   // most-recent first
uint16_t  zb_diag_device_snapshot(uint64_t ieee, ZbDevUnhandled* out, uint16_t max);   // one device's log, first seen first
void      zb_diag_forget(uint64_t ieee);   // the device was removed
void      zb_diag_reset();                 // the ring and every device log
```

The id is the header's own: for a global Report Attributes (0x0A) or Read Attributes
Response (0x01) the first attribute id, otherwise the command id; the manufacturer
code needs the 5-byte header. A frame shorter than its header has no id and no code.

Each device also has a log of its first 8 distinct frames (`ZB_DIAG_DEVICE_MAX`),
`(cluster, id, kind, manufacturer code)` with a count that saturates at 65535, in
PSRAM (`ZAP_MAX_DEVICES` blocks found by IEEE, RAM only, same lock as the ring).
It keeps what the device itself sends: a global Report Attributes (0x0A) and
cluster-specific commands. ZCL plumbing is left out of it: every other global command
(a Read Attributes Response answers a read the hub sent), every frame on an
input-housekeeping cluster (`zcl_cluster_is_housekeeping_in`), and the Tuya MCU
housekeeping commands 0x11 / 0x24 / 0x25 on cluster 0xEF00; the ring keeps everything.
`device_cmd_remove` calls `zb_diag_forget`.

Backs `/api/diagnostics/unhandled` so an operator can decide whether a
miss is a genuine pipeline gap or a benign ZCL housekeeping frame.

## Identity enrichment (`include/zigbee_identity.h`)

Late-Basic-cluster path. Sleepy end-devices commonly miss the
synchronous identity read at join. Every inbound cluster-0x0000 frame
is forwarded to a worker queue with zero blocking; the worker promotes
`InterviewState::IDENTITY_PENDING → IDENTITY_READY`, persists the
device once per identity change, and triggers ZHC re-match.

```cpp
void zigbee_identity_init();
void zigbee_identity_on_af_incoming(const uint8_t* af_payload, uint8_t af_payload_len);
```

## Interview helpers (`include/zigbee_interview_utils.h`)

```cpp
uint8_t zigbee_interview_build_basic_probe_order(const ZapDevice& dev,
                                                 uint8_t* out_eps, uint8_t out_cap);
bool    zigbee_parse_basic_identity(const uint8_t* data, uint8_t data_len,
                                    char* model_out, uint8_t model_cap,
                                    char* mfg_out,   uint8_t mfg_cap,
                                    uint16_t* mfg_code_out);
```

Endpoints advertising cluster 0x0000 in their in-cluster list are
probed first (preserves order); the parser tolerates partial frames and
unknown attribute types.

## ZCL TSN (`include/zcl_seq.h`)

```cpp
uint8_t zcl_seq_next();   // wraps 0x01..0xFF; zero is reserved
```

Shared monotonic counter used by every outbound ZCL frame.

## Tests

`test/host`: `cmake -B build -S . && cmake --build build && ctest --test-dir build`.
