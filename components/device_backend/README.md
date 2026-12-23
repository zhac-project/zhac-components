# device_backend

The radio behind the hub, as a small table of functions. A radio registers one `DeviceBackend` at startup; the rest of
the hub asks for it by protocol. Today there is one: `zhac-wired-core/components/esp_zigbee_backend` (`PROTO_ZIGBEE`).

```cpp
struct DeviceBackend {
    NcpProtocol protocol;
    const char* name;
    bool (*init)(void);                      // brings the radio up
    bool (*is_running)(void);                // the network is formed; behind "zigbee_running" in the status
    bool (*remove_device)(uint64_t ieee);    // a hard delete: leave request plus everything stored
};
```

| Function | Notes |
|---|---|
| `device_backend_register(b)` | False when the table is full (`DEVICE_BACKEND_MAX`, 4) or the protocol is taken |
| `device_backend_find(proto)` | `nullptr` when nothing is registered for it |
| `device_backend_count()` / `device_backend_get(i)` | Walk the table |

No locks: registration happens at startup, lookups only read. The other radio operations (permit join, bind, groups,
interview) are plain functions declared in `zigbee_mgr/include/zigbee_mgr.h`.
