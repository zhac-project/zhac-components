// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Characterization harness for the zigbee_mgr component — the coordinator
// manager + ZCL command builder + device pool + interview state machine.
// Exercised end-to-end against the REAL zigbee_mgr sources (all 12 .cpp) over
// a MOCKED ZNP transport (stubs/znp_stub.cpp implements znp_driver.h +
// znp_confirm.h at the structured MtFrame level; znp_driver.cpp is NOT
// compiled). The mock RECORDS every SREQ the manager would send to the CC2652
// and INJECTS AREQ indications back to drive the state machine — see
// stubs/znp_stub.h.
//
// What is covered (all deterministic, single-threaded):
//   G1  zigbee_pool — add / find_by_ieee / find_by_nwk / count, multi-device
//       isolation, mark_dirty after in-place nwk mutation, active-vs-total
//       (soft-remove), zigbee_pool_remove swap-with-last compaction + adapter
//       cache invalidation + not-found, recursive lock/unlock, capacity (full).
//   G2  zigbee_pool_restore_persisted — rehydrate the pool from seeded zap_store.
//   G3  Every ZCL command builder — asserts the recorded AF_DATA_REQUEST /
//       ZDO SREQ carries the right cmd0/cmd1 + ZCL/ZDO payload (cluster,
//       command id, addressing, params, trans_id==TSN). Plus the failure
//       gates: SRSP status!=0, no-SRSP, MAC-confirm timeout, invalid inputs.
//   G4  zigbee_mgr_init — a scripted ZNP responder drives the startup SREQ
//       ladder to success (hw-reset→SYS_RESET_IND, NIB-present skips
//       commissioning, STARTUP_FROM_APP→state=9); asserts the ladder + the
//       captured coordinator IEEE.
//   G5  AREQ state machine — TC_DEV_IND seeds the pool, a second refreshes the
//       nwk, ZDO_LEAVE_IND soft-removes, a rejoin clears the removed flag, and
//       an unexpected SYS_RESET_IND flags a ZNP crash.
//   G6  interview_trigger / flush + configure-queue callable surface.
//
// NOT host-testable (documented — xTaskCreate is a no-op so the worker tasks
// never run): the deferred interview read ladder (task_interview), the
// configure-queue drain/apply with DONE-dedup + exponential backoff
// (task_configure), and the zcl_attr decode task. For the configure queue we
// characterize only the synchronous surface (init idempotency + enqueue).
//
// Characterization only — asserts the component's ACTUAL behavior; it never
// modifies production code. A failing CHECK means a prediction was wrong (fix
// the test) or the contract genuinely drifted (investigate).
#include <cstddef>         // size_t — zigbee_mgr.h uses it without including it
#include <cstdint>
#include <string>
#include "zigbee_mgr.h"
#include "zigbee_pool.h"
#include "zigbee_configure_queue.h"
#include "zigbee_interview_utils.h"   // zigbee_parse_basic_identity (G14)
#include "zigbee_diagnostics.h"        // the unhandled-frame ring and the per-device log (G20)
#include "zap_common.h"
#include "zap_store.h"
#include "zhc_adapter.h"   // zhac_shadow_update_fn_t (G12 battery mirroring)
#include "device_shadow.h"  // device_shadow_init (G12)
#include "event_bus.h"      // DEVICE_SEEN from the seen hook
#include "znp_stub.h"      // includes znp_driver.h (MtFrame, MT_SREQ/AREQ, ZNP_*)

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int s_failures = 0;
#define CHECK(cond, msg) do {                                              \
    if (!(cond)) { s_failures++; printf("  FAIL: %s\n", msg); }            \
    else         { printf("  ok:   %s\n", msg); }                          \
} while (0)

// ── little-endian pack helpers (mirror le16/le64 in the production code) ──
static void put_u16le(uint8_t* p, uint16_t v) { p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF; }
static void put_u64le(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (v >> (8 * i)) & 0xFF; }

// Drain the global device pool to empty between groups (pool_remove is
// swap-with-last; repeated removal of index 0 clears it).
static void pool_clear() { while (pool_count() > 0) pool_remove(0); }

// Did any recorded SREQ carry this (cmd0,cmd1)? Used for the init ladder.
static bool saw_req(uint8_t c0, uint8_t c1) {
    for (int i = 0; i < znp_stub_req_count(); i++) {
        const ZnpRecordedReq& r = znp_stub_req(i);
        if (r.cmd0 == c0 && r.cmd1 == c1) return true;
    }
    return false;
}

static constexpr uint64_t kCoordIeee = 0x00124B0011223344ULL;
static constexpr uint64_t kJoinIeee  = 0xAABBCCDDEEFF0011ULL;

// Scripted ZNP model that makes zigbee_mgr_init() succeed (see G4).
static bool init_responder(const ZnpRecordedReq& req, MtFrame& srsp) {
    static uint8_t buf[16];
    const uint8_t sys = MT_SREQ(ZNP_SYS);   // 0x21
    const uint8_t zdo = MT_SREQ(ZNP_ZDO);   // 0x25

    if (req.cmd0 == sys && req.cmd1 == 0x04) {          // SYS_GET_EXTADDR
        put_u64le(buf, kCoordIeee);
        znp_stub_set_srsp(srsp, buf, 8);
        return true;
    }
    if (req.cmd0 == sys && req.cmd1 == 0x13) {          // SYS_OSAL_NV_LENGTH
        put_u16le(buf, 116);                            // NIB present → configured
        znp_stub_set_srsp(srsp, buf, 2);
        return true;
    }
    if (req.cmd0 == zdo && req.cmd1 == 0x40) {          // ZDO_STARTUP_FROM_APP
        buf[0] = 0x00;
        znp_stub_set_srsp(srsp, buf, 1);
        const uint8_t state9 = 0x09;                    // → ZDO_STATE_CHANGE_IND=9
        znp_stub_inject_areq(MT_AREQ(ZNP_ZDO), 0xC0, &state9, 1);
        return true;
    }
    buf[0] = 0x00;                                      // default: status OK
    znp_stub_set_srsp(srsp, buf, 1);
    return true;
}

// ════════════════════════════════════════════════════════════════════════
// Captured by the zhc_adapter stub when zhc_shadow_bridge_register() runs;
// lets the test drive the real bridge callback.
extern zhac_shadow_update_fn_t g_stub_shadow_fn;
extern zhac_state_text_fn_t g_stub_state_text_fn;
extern zhac_poll_device_fn_t g_stub_poll_source;
extern zhac_seen_fn_t g_stub_seen_fn;
extern zhac_seen_fn_t g_stub_offline_fn;
extern zhac_node_endpoints_fn_t g_stub_node_endpoints;
extern zhac_node_refill_fn_t g_stub_node_refill;
extern zhac_attr_blob_load_fn_t g_stub_attr_load;
extern zhac_attr_blob_save_fn_t g_stub_attr_save;
extern bool g_nvs_stub_set_fails;
extern std::string g_stub_registered;
extern "C" void zhc_shadow_bridge_register(void);

int main() {
    printf("test_zigbee_mgr (coordinator mgr + ZCL builders + pool + state machine)\n");

    zap_store_init();          // in-memory NVS ready (needed by pool restore + leave persist)
    zigbee_pool_init();        // allocate the device pool

    ZapDevice snap;

    // ── G1: zigbee_pool ─────────────────────────────────────────────────
    {
        printf("\nG1 zigbee_pool\n");
        pool_clear();
        CHECK(pool_count() == 0, "pool starts empty");

        ZapDevice* a = pool_add();
        CHECK(a != nullptr, "pool_add returns a slot");
        a->ieee_addr = 0x1111000000000001ULL;
        a->nwk_addr  = 0x1001;
        CHECK(pool_count() == 1, "pool_count == 1 after one add");
        CHECK(zigbee_pool_snapshot(0x1111000000000001ULL, &snap) && snap.nwk_addr == 0x1001,
              "find_by_ieee locates the device (nwk matches)");
        CHECK(zigbee_pool_snapshot_by_nwk(0x1001, &snap) &&
                  snap.ieee_addr == 0x1111000000000001ULL,
              "find_by_nwk locates the device (ieee matches)");
        CHECK(!zigbee_pool_snapshot(0xDEAD, &snap), "find_by_ieee misses absent device");

        // Multi-device isolation.
        ZapDevice* b = pool_add();
        CHECK(b != nullptr, "second pool_add returns a slot");
        b->ieee_addr = 0x2222000000000002ULL;
        b->nwk_addr  = 0x2002;
        CHECK(pool_count() == 2, "pool_count == 2 after two adds");
        CHECK(zigbee_pool_snapshot(0x2222000000000002ULL, &snap) && snap.nwk_addr == 0x2002,
              "second device found independently");
        CHECK(zigbee_pool_snapshot(0x1111000000000001ULL, &snap) && snap.nwk_addr == 0x1001,
              "first device still intact after second add");

        // mark_dirty contract: in-place nwk mutation is invisible to the nwk
        // hash index until zigbee_pool_mark_dirty() forces a rebuild.
        pool_clear();
        ZapDevice* c = pool_add();
        c->ieee_addr = 0x3333000000000003ULL;
        c->nwk_addr  = 0x1001;
        CHECK(zigbee_pool_snapshot_by_nwk(0x1001, &snap), "nwk 0x1001 resolves before mutation");
        uint16_t newnwk = 0x2002;
        zigbee_pool_with_device(0x3333000000000003ULL,
            [](ZapDevice* d, void* ctx) { d->nwk_addr = *static_cast<uint16_t*>(ctx); },
            &newnwk);
        zigbee_pool_mark_dirty();
        CHECK(zigbee_pool_snapshot_by_nwk(0x2002, &snap) &&
                  snap.ieee_addr == 0x3333000000000003ULL,
              "new nwk resolves after mark_dirty");
        CHECK(!zigbee_pool_snapshot_by_nwk(0x1001, &snap),
              "old nwk no longer resolves after mark_dirty");
        CHECK(zigbee_pool_snapshot(0x3333000000000003ULL, &snap) && snap.nwk_addr == 0x2002,
              "find_by_ieee still works (ieee key unchanged) and sees new nwk");

        // Active count vs raw count: a soft-removed (tombstoned) device still
        // occupies a slot but is excluded from pool_count_active().
        pool_clear();
        ZapDevice* d = pool_add();
        d->ieee_addr = 0x4444000000000004ULL;
        d->nwk_addr  = 0x4004;
        CHECK(pool_count() == 1 && pool_count_active() == 1, "fresh device is active");
        zigbee_pool_with_device(0x4444000000000004ULL,
            [](ZapDevice* dev, void*) { zap_dev_mark_removed(dev); }, nullptr);
        CHECK(pool_count() == 1, "soft-remove keeps the slot in pool_count");
        CHECK(pool_count_active() == 0, "soft-remove excludes it from pool_count_active");

        // zigbee_pool_remove(ieee): swap-with-last compaction + adapter cache
        // invalidation.
        pool_clear();
        zhac_stub_reset();
        for (uint64_t i = 1; i <= 3; i++) {
            ZapDevice* e = pool_add();
            e->ieee_addr = 0xA000ULL + i;
            e->nwk_addr  = static_cast<uint16_t>(0xB000 + i);
        }
        CHECK(pool_count() == 3, "three devices added for removal test");
        CHECK(zigbee_pool_remove(0xA001ULL), "zigbee_pool_remove finds+removes head device");
        CHECK(pool_count() == 2, "count drops to 2 after hard-remove");
        CHECK(!zigbee_pool_snapshot(0xA001ULL, &snap), "removed device no longer found");
        CHECK(zigbee_pool_snapshot(0xA003ULL, &snap), "last device survives swap-with-last relocation");
        CHECK(zigbee_pool_snapshot(0xA002ULL, &snap), "middle device survives removal");
        CHECK(zhac_stub_last_invalidated_ieee() == 0xA001ULL,
              "hard-remove invalidates the adapter def-cache for that ieee");
        CHECK(zhac_stub_invalidate_count() == 1, "exactly one cache invalidation on remove");
        CHECK(!zigbee_pool_remove(0xDEADBEEFULL), "zigbee_pool_remove returns false for unknown ieee");

        // Recursive advisory lock is callable and nests through the public API.
        zigbee_pool_lock();
        CHECK(zigbee_pool_snapshot(0xA002ULL, &snap),
              "public lookup works while the advisory lock is held (recursive mutex)");
        zigbee_pool_unlock();

        // Capacity: fill to ZAP_MAX_DEVICES, the next add fails.
        pool_clear();
        bool all_ok = true;
        for (uint16_t i = 0; i < ZAP_MAX_DEVICES; i++) {
            ZapDevice* p = pool_add();
            if (!p) { all_ok = false; break; }
            p->ieee_addr = 0xC0000000ULL + i + 1;
        }
        CHECK(all_ok && pool_count() == ZAP_MAX_DEVICES,
              "pool fills to ZAP_MAX_DEVICES without a null add");
        CHECK(pool_add() == nullptr, "pool_add returns nullptr when full");
        CHECK(zigbee_pool_snapshot(0xC0000000ULL + 1, &snap), "first-of-capacity device findable");
        CHECK(zigbee_pool_snapshot(0xC0000000ULL + ZAP_MAX_DEVICES, &snap),
              "last-of-capacity device findable");
        pool_clear();
    }

    // ── G2: zigbee_pool_restore_persisted ───────────────────────────────
    {
        printf("\nG2 zigbee_pool_restore_persisted\n");
        pool_clear();
        CHECK(zap_store_is_ready(), "zap_store ready for restore");

        ZapDevice s1{};
        s1.ieee_addr = 0x5111000000000011ULL;
        s1.nwk_addr  = 0x0A0A;
        std::strcpy(s1.model_id, "MODEL_A");
        CHECK(zap_store_save_device(&s1), "seed device 1 into NVS");

        ZapDevice s2{};
        s2.ieee_addr = 0x5222000000000022ULL;
        s2.nwk_addr  = 0x0B0B;
        CHECK(zap_store_save_device(&s2), "seed device 2 into NVS");

        uint16_t n = zigbee_pool_restore_persisted();
        CHECK(n >= 2, "restore_persisted loads the seeded devices");
        CHECK(pool_count() == n, "pool_count reflects the restored set");
        CHECK(zigbee_pool_snapshot(0x5111000000000011ULL, &snap) && snap.nwk_addr == 0x0A0A,
              "restored device 1 present with its nwk");
        CHECK(zigbee_pool_snapshot(0x5222000000000022ULL, &snap) && snap.nwk_addr == 0x0B0B,
              "restored device 2 present with its nwk");
        pool_clear();
    }

    // ── G3: ZCL command builders (recorded-frame characterization) ──────
    {
        printf("\nG3 ZCL command builders\n");
        const uint8_t AF  = MT_SREQ(ZNP_AF);    // 0x24  AF_DATA_REQUEST subsystem
        const uint8_t ZDO = MT_SREQ(ZNP_ZDO);   // 0x25

        // On/Off — cluster 0x0006, ZCL [FC=0x01, seq, cmd].
        znp_stub_reset();
        CHECK(zigbee_zcl_on_off(0x1234, 5, 0x01), "on_off returns true (SRSP ok + MAC confirm ok)");
        CHECK(znp_stub_req_count() == 1, "on_off emits exactly one SREQ");
        {
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.cmd0 == AF && r.cmd1 == 0x01, "on_off = AF_DATA_REQUEST (cmd0=0x24 cmd1=0x01)");
            CHECK(r.payload_len == 13, "on_off AF payload = 10 header + 3 ZCL");
            CHECK(r.payload[0] == 0x34 && r.payload[1] == 0x12, "dst nwk 0x1234 little-endian");
            CHECK(r.payload[2] == 5, "dst endpoint");
            CHECK(r.payload[3] == 0x01, "src endpoint hardcoded 0x01");
            CHECK(r.payload[4] == 0x06 && r.payload[5] == 0x00, "cluster 0x0006 little-endian");
            CHECK(r.payload[7] == 0x00 && r.payload[8] == 0x0F, "AF options=0, radius=15");
            CHECK(r.payload[9] == 0x03, "AF data length = 3");
            CHECK(r.payload[10] == 0x01, "ZCL frame control 0x01 (cluster-specific)");
            CHECK(r.payload[6] == r.payload[11], "AF trans_id equals ZCL TSN");
            CHECK(r.payload[12] == 0x01, "ZCL command id = On (0x01)");
        }

        // permit_join — ZDO_MGMT_PERMIT_JOIN_REQ.
        znp_stub_reset();
        CHECK(zigbee_permit_join(60), "permit_join returns true");
        {
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.cmd0 == ZDO && r.cmd1 == 0x36, "permit_join = ZDO cmd 0x36");
            CHECK(r.payload_len == 5, "permit_join payload = 5 bytes");
            CHECK(r.payload[0] == 0x0F, "AddrMode = 0x0F broadcast");
            CHECK(r.payload[1] == 0xFC && r.payload[2] == 0xFF, "DstAddr 0xFFFC little-endian");
            CHECK(r.payload[3] == 60, "duration byte");
            CHECK(r.payload[4] == 0x01, "TCSignificance = 1");
        }

        // ZDO bind / unbind — 23-byte payload; bind cmd1=0x21, unbind cmd1=0x22.
        znp_stub_reset();
        CHECK(zigbee_zdo_bind(0x1234, 0x1122334455667788ULL, 1, 0x0006,
                              0xAABBCCDDEEFF0011ULL, 2), "zdo_bind returns true");
        {
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.cmd0 == ZDO && r.cmd1 == 0x21, "bind = ZDO cmd 0x21");
            CHECK(r.payload_len == 23, "bind payload = 23 bytes");
            CHECK(r.payload[0] == 0x34 && r.payload[1] == 0x12, "src nwk LE");
            CHECK(r.payload[2] == 0x88 && r.payload[9] == 0x11, "src ieee LE (byte0 / byte7)");
            CHECK(r.payload[10] == 1, "src endpoint");
            CHECK(r.payload[11] == 0x06 && r.payload[12] == 0x00, "cluster 0x0006 LE");
            CHECK(r.payload[13] == 0x03, "dst addr mode = 0x03 (IEEE)");
            CHECK(r.payload[14] == 0x11 && r.payload[21] == 0xAA, "dst ieee LE (byte0 / byte7)");
            CHECK(r.payload[22] == 2, "dst endpoint");
        }
        znp_stub_reset();
        CHECK(zigbee_zdo_unbind(0x1234, 0x1122334455667788ULL, 1, 0x0006,
                                0xAABBCCDDEEFF0011ULL, 2), "zdo_unbind returns true");
        CHECK(znp_stub_last().cmd1 == 0x22, "unbind = ZDO cmd 0x22");

        // leave_req — ZDO_MGMT_LEAVE_REQ, 11-byte payload.
        znp_stub_reset();
        CHECK(zigbee_leave_req(0x1234, 0x1122334455667788ULL), "leave_req returns true");
        {
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.cmd0 == ZDO && r.cmd1 == 0x34, "leave_req = ZDO cmd 0x34");
            CHECK(r.payload_len == 11, "leave_req payload = 11 bytes");
            CHECK(r.payload[0] == 0x34 && r.payload[1] == 0x12, "nwk LE");
            CHECK(r.payload[2] == 0x88 && r.payload[9] == 0x11, "ieee LE");
            CHECK(r.payload[10] == 0x00, "options byte = 0");
        }

        // Level — cluster 0x0008, ZCL [0x01, seq, 0x04, level, tt_lo, tt_hi].
        znp_stub_reset();
        CHECK(zigbee_zcl_level(0x1234, 3, 128, 0x000A), "level returns true");
        {
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.cmd0 == AF && r.cmd1 == 0x01, "level = AF_DATA_REQUEST");
            CHECK(r.payload[4] == 0x08 && r.payload[5] == 0x00, "cluster 0x0008 LE");
            CHECK(r.payload_len == 16, "level AF payload = 10 + 6 ZCL");
            CHECK(r.payload[10] == 0x01 && r.payload[12] == 0x04,
                  "ZCL FC 0x01, cmd 0x04 MoveToLevelWithOnOff");
            CHECK(r.payload[13] == 128, "level value");
            CHECK(r.payload[14] == 0x0A && r.payload[15] == 0x00, "transition tenths LE");
        }

        // Color temperature — cluster 0x0300, ZCL [0x01, seq, 0x0A, ct_lo, ct_hi, tt_lo, tt_hi].
        znp_stub_reset();
        CHECK(zigbee_zcl_color_temp(0x1234, 3, 370, 5), "color_temp returns true");
        {
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.payload[4] == 0x00 && r.payload[5] == 0x03, "cluster 0x0300 LE");
            CHECK(r.payload_len == 17, "color_temp AF payload = 10 + 7 ZCL");
            CHECK(r.payload[12] == 0x0A, "ZCL cmd 0x0A MoveToColorTemperature");
            CHECK(r.payload[13] == (370 & 0xFF) && r.payload[14] == (370 >> 8), "mireds LE");
            CHECK(r.payload[15] == 5 && r.payload[16] == 0, "transition tenths LE");
        }

        // Generic Read Attributes — profile-wide, then manufacturer-specific.
        znp_stub_reset();
        {
            const uint8_t attrs[4] = {0x00, 0x00, 0x01, 0x00};   // 0x0000, 0x0001
            CHECK(zigbee_zcl_read(0x1234, 1, 0x0000, attrs, 2, 0), "zcl_read (profile-wide) true");
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.payload_len == 10 + 3 + 4, "read body = 3B header + 2 attrs");
            CHECK(r.payload[10] == 0x00 && r.payload[12] == 0x00, "profile-wide FC 0x00, cmd READ 0x00");
            CHECK(r.payload[13] == 0x00 && r.payload[14] == 0x00 &&
                  r.payload[15] == 0x01 && r.payload[16] == 0x00, "attr id list copied LE");
        }
        znp_stub_reset();
        {
            const uint8_t attrs[2] = {0x00, 0x00};
            CHECK(zigbee_zcl_read(0x1234, 1, 0xFCC0, attrs, 1, 0x115F),
                  "zcl_read (manufacturer-specific) true");
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.payload[10] == 0x04, "manu FC 0x04 (manufacturer-specific)");
            CHECK(r.payload[11] == 0x5F && r.payload[12] == 0x11, "manu code 0x115F LE after FC");
            CHECK(r.payload[14] == 0x00, "manu cmd = READ 0x00 after TSN");
        }
        znp_stub_reset();
        CHECK(!zigbee_zcl_read(0x1234, 1, 0x0000, nullptr, 0, 0),
              "zcl_read rejects null/zero attr list");
        CHECK(znp_stub_req_count() == 0, "rejected read emits no SREQ");

        // Write Attributes — single attr, profile-wide.
        znp_stub_reset();
        {
            const uint8_t val = 0x01;
            CHECK(zigbee_zcl_write_attr(0x1234, 1, 0x0500, 0x0010, 0x20, &val, 1, 0),
                  "zcl_write_attr true");
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.payload[10] == 0x00 && r.payload[12] == 0x02, "profile FC 0x00, cmd WRITE 0x02");
            CHECK(r.payload[13] == 0x10 && r.payload[14] == 0x00, "attr id 0x0010 LE");
            CHECK(r.payload[15] == 0x20, "attr type 0x20 (u8)");
            CHECK(r.payload[16] == 0x01, "attr value byte");
        }
        znp_stub_reset();
        CHECK(!zigbee_zcl_write_attr(0x1234, 1, 0x0500, 0x0010, 0x20, nullptr, 0, 0),
              "zcl_write_attr rejects empty value");

        // Configure Reporting — analog type carries the reportable-change field;
        // discrete type omits it; unsupported type is rejected.
        znp_stub_reset();
        CHECK(zigbee_zcl_configure_report(0x1234, 1, 0x0402, 0x0000, 0x29,
                                          10, 300, 50, 0), "configure_report (s16) true");
        {
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.payload[10] == 0x00 && r.payload[12] == 0x06,
                  "profile FC 0x00, cmd CONFIGURE_REPORTING 0x06");
            CHECK(r.payload[13] == 0x00, "direction 0x00 (device reports to us)");
            CHECK(r.payload[14] == 0x00 && r.payload[15] == 0x00, "attr id 0x0000 LE");
            CHECK(r.payload[16] == 0x29, "attr type 0x29 (s16)");
            CHECK(r.payload[17] == 10 && r.payload[18] == 0, "min interval LE");
            CHECK(r.payload[19] == (300 & 0xFF) && r.payload[20] == (300 >> 8), "max interval LE");
            CHECK(r.payload[21] == 50 && r.payload[22] == 0, "reportable change = 2 bytes for s16");
            // 10 AF header + 3 ZCL header + record[dir1 + attr2 + type1 + min2 + max2 + chg2 = 10] = 23
            CHECK(r.payload_len == 23, "s16 configure body length (2B change field)");
        }
        znp_stub_reset();
        CHECK(zigbee_zcl_configure_report(0x1234, 1, 0x0500, 0x0002, 0x10,
                                          0, 3600, 0, 0), "configure_report (bool) true");
        // Discrete type: record[dir1 + attr2 + type1 + min2 + max2 = 8], no change field.
        CHECK(znp_stub_last().payload_len == 21,
              "bool configure body length (no reportable-change field)");
        znp_stub_reset();
        CHECK(!zigbee_zcl_configure_report(0x1234, 1, 0x0500, 0x0002, 0x99,
                                           0, 3600, 0, 0), "configure_report rejects unsupported type");
        CHECK(znp_stub_req_count() == 0, "rejected configure_report emits no SREQ");
        // Time of day / date / UTCTime are analog (herdsman isAnalogDataType): 4-byte change field.
        znp_stub_reset();
        CHECK(zigbee_zcl_configure_report(0x1234, 1, 0x000A, 0x0000, 0xE2,
                                          60, 3600, 15, 0), "configure_report (UTC 0xE2) true");
        {
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.payload[16] == 0xE2, "attr type 0xE2 (UTC)");
            CHECK(r.payload[21] == 15 && r.payload[22] == 0 && r.payload[23] == 0 && r.payload[24] == 0,
                  "reportable change = 4 bytes for UTC");
            CHECK(r.payload_len == 25, "UTC configure body length (4B change field)");
        }
        znp_stub_reset();
        CHECK(zigbee_zcl_configure_report(0x1234, 1, 0x000A, 0x0000, 0xE0, 0, 3600, 1, 0) &&
              znp_stub_last().payload_len == 25, "configure_report (ToD 0xE0) 4-byte change");
        znp_stub_reset();
        CHECK(zigbee_zcl_configure_report(0x1234, 1, 0x000A, 0x0000, 0xE1, 0, 3600, 1, 0) &&
              znp_stub_last().payload_len == 25, "configure_report (date 0xE1) 4-byte change");

        // Cluster-specific command — FC bit0 set; disable-default-response flag.
        znp_stub_reset();
        {
            const uint8_t pl[2] = {0x11, 0x22};
            CHECK(zigbee_zcl_cluster_command(0x1234, 1, 0x0006, 0x40, pl, 2, 0),
                  "cluster_command true");
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.payload[10] == 0x01, "FC 0x01 (cluster-specific, no disable-default-resp)");
            CHECK(r.payload[12] == 0x40, "command id 0x40");
            CHECK(r.payload[13] == 0x11 && r.payload[14] == 0x22, "command payload copied");
        }
        znp_stub_reset();
        CHECK(zigbee_zcl_cluster_command(0x1234, 1, 0x0006, 0x40, nullptr, 0, 0x01),
              "cluster_command with disable-default-response flag true");
        CHECK(znp_stub_last().payload[10] == 0x11, "FC 0x11 when kStepFlagDisableDefaultResponse set");
        znp_stub_reset();
        CHECK(zigbee_zcl_cluster_command_wait_confirm(0x1234, 1, 0x0006, 0x40, nullptr, 0, 0, 2000),
              "cluster_command_wait_confirm true (MAC confirm gated)");

        // Tuya magic packet — genBasic read of six fixed attrs.
        znp_stub_reset();
        CHECK(zigbee_tuya_magic_packet(0x1234, 1), "tuya_magic_packet true");
        {
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.payload[4] == 0x00 && r.payload[5] == 0x00, "cluster 0x0000 (genBasic)");
            CHECK(r.payload[9] == 15, "magic packet ZCL body = 3 + 6 attrs*2 = 15");
            CHECK(r.payload[10] == 0x00 && r.payload[12] == 0x00, "profile READ frame");
            CHECK(r.payload[13] == 0x04 && r.payload[14] == 0x00, "first attr 0x0004 (manufacturerName)");
        }

        // MiBoxer FUT089Z finalize — TWO cluster-specific commands.
        znp_stub_reset();
        CHECK(zigbee_miboxer_fut089z_finalize(0x1234, 1), "miboxer finalize true (both sends ok)");
        CHECK(znp_stub_req_count() == 2, "miboxer finalize emits exactly two SREQs");
        {
            const ZnpRecordedReq& r0 = znp_stub_req(0);
            CHECK(r0.payload[4] == 0x04 && r0.payload[5] == 0x00, "1st = genGroups 0x0004");
            CHECK(r0.payload[10] == 0x01 && r0.payload[12] == 0xF0, "1st FC 0x01, cmd 0xF0 setZones");
            CHECK(r0.payload[13] == 0x08, "zone count = 8");
            CHECK(r0.payload[14] == 0x65 && r0.payload[15] == 0x00 && r0.payload[16] == 0x01,
                  "zone1 → groupId 101 (0x0065) LE + zoneNum 1");
            const ZnpRecordedReq& r1 = znp_stub_req(1);
            CHECK(r1.payload[4] == 0x00 && r1.payload[5] == 0x00, "2nd = genBasic 0x0000");
            CHECK(r1.payload[10] == 0x11 && r1.payload[12] == 0xF0,
                  "2nd FC 0x11 (disable-default-resp), cmd 0xF0 tuyaSetup");
        }

        // Generic pre-built ZCL frame passthrough.
        znp_stub_reset();
        {
            const uint8_t body[2] = {0xAA, 0xBB};
            CHECK(zigbee_af_send_zcl(0x1234, 7, 0xEF00, 0x42, body, 2, true, 0),
                  "af_send_zcl true");
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.cmd0 == AF && r.cmd1 == 0x01, "af_send_zcl = AF_DATA_REQUEST");
            CHECK(r.payload[2] == 7 && r.payload[3] == 0x01, "dst ep 7, src ep 1");
            CHECK(r.payload[4] == 0x00 && r.payload[5] == 0xEF, "cluster 0xEF00 LE");
            CHECK(r.payload[6] == 0x42, "trans_id passed through verbatim");
            CHECK(r.payload[9] == 2 && r.payload[10] == 0xAA && r.payload[11] == 0xBB,
                  "pre-built body copied verbatim (no ZCL header prepended)");
        }

        // Read Attributes Response for genTime — attr 0x0007 answered with UTC.
        znp_stub_reset();
        {
            const uint8_t req_body[2] = {0x07, 0x00};   // requesting attr 0x0007 (LocalTime)
            CHECK(zigbee_respond_gen_time(0x1234, 1, 0x55, req_body, 2), "respond_gen_time true");
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.payload[4] == 0x0A && r.payload[5] == 0x00, "cluster 0x000A (genTime)");
            CHECK(r.payload[6] == 0x55, "AF trans_id mirrors the request TSN");
            CHECK(r.payload[10] == 0x18, "ZCL FC 0x18 (profile, S->C, disable-default-resp)");
            CHECK(r.payload[11] == 0x55, "ZCL TSN mirrors request");
            CHECK(r.payload[12] == 0x01, "cmd READ_ATTR_RESPONSE 0x01");
            CHECK(r.payload[13] == 0x07 && r.payload[14] == 0x00, "attr id 0x0007 echoed");
            CHECK(r.payload[15] == 0x00 && r.payload[16] == 0xE2,
                  "status SUCCESS + type 0xE2 (UTC) — host clock is post-2000");
        }
        znp_stub_reset();
        {
            const uint8_t req_body[2] = {0x00, 0x00};   // unsupported attr
            CHECK(zigbee_respond_gen_time(0x1234, 1, 0x55, req_body, 2),
                  "respond_gen_time true for unsupported attr");
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.payload[13] == 0x00 && r.payload[14] == 0x00 && r.payload[15] == 0x86,
                  "unsupported attr answered UNSUPPORTED_ATTRIBUTE 0x86 (no type/value)");
        }

        // Default Response — profile-wide and manufacturer-specific echo.
        znp_stub_reset();
        CHECK(zigbee_send_default_response(0x1234, 1, 0x0006, /*incoming_fc*/0x00,
                                           /*mfg*/0, /*tsn*/0x33, /*cmd*/0x0A, /*status*/0x00),
              "default_response (profile) true");
        {
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.payload[10] == 0x18, "out FC 0x18 (disable-default-resp + inverted direction)");
            CHECK(r.payload[11] == 0x33, "TSN echoed");
            CHECK(r.payload[12] == 0x0B, "global cmd 0x0B Default Response");
            CHECK(r.payload[13] == 0x0A && r.payload[14] == 0x00, "acked cmd id + status");
        }
        znp_stub_reset();
        CHECK(zigbee_send_default_response(0x1234, 1, 0xFCC0, /*incoming_fc*/0x04,
                                           /*mfg*/0x115F, /*tsn*/0x44, /*cmd*/0x01, /*status*/0x00),
              "default_response (manufacturer-specific) true");
        {
            const ZnpRecordedReq& r = znp_stub_last();
            CHECK(r.payload[10] == 0x1C, "out FC 0x1C (manu bit carried + disable-default-resp)");
            CHECK(r.payload[11] == 0x5F && r.payload[12] == 0x11, "mfg code 0x115F LE echoed");
            CHECK(r.payload[13] == 0x44 && r.payload[14] == 0x0B, "TSN + Default Response cmd");
        }

        // Failure gates.
        znp_stub_reset();
        znp_stub_set_responder([](const ZnpRecordedReq&, MtFrame& srsp) {
            static const uint8_t fail[1] = {0x01};       // non-zero SRSP status
            znp_stub_set_srsp(srsp, fail, 1);
            return true;
        });
        {
            const uint8_t attrs[2] = {0x00, 0x00};
            CHECK(!zigbee_zcl_read(0x1234, 1, 0x0000, attrs, 1, 0),
                  "builder returns false on non-zero SRSP status");
            CHECK(znp_stub_req_count() == 1, "frame still recorded despite status failure");
        }
        znp_stub_reset();
        znp_stub_set_responder([](const ZnpRecordedReq&, MtFrame&) { return false; });   // no SRSP
        {
            const uint8_t attrs[2] = {0x00, 0x00};
            CHECK(!zigbee_zcl_read(0x1234, 1, 0x0000, attrs, 1, 0),
                  "builder returns false when the radio never replies (no SRSP)");
        }
        znp_stub_reset();
        znp_stub_set_confirm_status(-1);   // MAC confirm timeout
        CHECK(!zigbee_zcl_on_off(0x1234, 5, 0x02),
              "non-idempotent on_off returns false on MAC-confirm timeout");
        CHECK(znp_stub_req_count() == 1, "on_off still sent the single frame (no blind retry)");
        znp_stub_set_confirm_status(0);
    }

    // ── G4: zigbee_mgr_init startup ladder ──────────────────────────────
    {
        printf("\nG4 zigbee_mgr_init\n");
        znp_stub_reset();
        znp_stub_set_responder(init_responder);
        bool init_ok = zigbee_mgr_init();
        CHECK(init_ok, "zigbee_mgr_init succeeds against the scripted ZNP responder");
        CHECK(zigbee_mgr_coordinator_ieee() == kCoordIeee,
              "coordinator IEEE captured from SYS_GET_EXTADDR");
        CHECK(saw_req(MT_SREQ(ZNP_SYS), 0x01), "ladder issued SYS_PING");
        CHECK(saw_req(MT_SREQ(ZNP_SYS), 0x04), "ladder issued SYS_GET_EXTADDR");
        CHECK(saw_req(MT_SREQ(ZNP_SYS), 0x13), "ladder queried NV length (is_configured)");
        CHECK(saw_req(MT_SREQ(ZNP_ZDO), 0x40), "ladder issued ZDO_STARTUP_FROM_APP");
        CHECK(saw_req(MT_SREQ(ZNP_AF),  0x00), "ladder issued AF_REGISTER");
        CHECK(saw_req(MT_SREQ(ZNP_ZDO), 0x3E), "ladder issued ZDO_MSG_CB_REGISTER");
        CHECK(!zigbee_mgr_crashed(), "coordinator not flagged crashed right after init");
    }

    // ── G5: AREQ-driven state machine (handlers now registered) ─────────
    {
        printf("\nG5 AREQ state machine\n");
        znp_stub_reset();       // keeps AREQ registrations, clears request log
        pool_clear();
        const uint16_t active0 = pool_count_active();

        uint8_t tc[11];
        put_u16le(tc, 0x1234);
        put_u64le(tc + 2, kJoinIeee);
        tc[10] = 0x00;
        CHECK(znp_stub_inject_areq(MT_AREQ(ZNP_ZDO), 0xCA, tc, 11),
              "TC_DEV_IND (join) dispatched to a registered handler");
        CHECK(zigbee_pool_snapshot(kJoinIeee, &snap), "join seeds the device into the pool");
        CHECK(snap.nwk_addr == 0x1234, "join records the announced nwk");
        CHECK(snap.interview_state == static_cast<uint8_t>(InterviewState::NONE),
              "seeded device starts in InterviewState::NONE");
        CHECK(pool_count_active() == active0 + 1, "active count +1 after join");

        put_u16le(tc, 0x5678);   // rejoin with a new short address
        znp_stub_inject_areq(MT_AREQ(ZNP_ZDO), 0xCA, tc, 11);
        CHECK(zigbee_pool_snapshot(kJoinIeee, &snap) && snap.nwk_addr == 0x5678,
              "rejoin refreshes the nwk in place");
        CHECK(pool_count_active() == active0 + 1, "rejoin does not allocate a second slot");

        uint8_t lv[12];
        put_u16le(lv, 0x5678);
        put_u64le(lv + 2, kJoinIeee);
        lv[10] = 0x00; lv[11] = 0x00;
        CHECK(znp_stub_inject_areq(MT_AREQ(ZNP_ZDO), 0xC9, lv, 12),
              "ZDO_LEAVE_IND dispatched to on_zdo_leave_ind");
        CHECK(zigbee_pool_snapshot(kJoinIeee, &snap) && (snap.flags & ZAP_DEV_REMOVED),
              "leave soft-removes (ZAP_DEV_REMOVED flag set)");
        CHECK(pool_count_active() == active0, "soft-remove drops the active count");
        CHECK(pool_count() >= 1, "soft-removed device still occupies a slot (survives rejoin)");

        put_u16le(tc, 0x9ABC);   // rejoin after leave
        znp_stub_inject_areq(MT_AREQ(ZNP_ZDO), 0xCA, tc, 11);
        CHECK(zigbee_pool_snapshot(kJoinIeee, &snap) && !(snap.flags & ZAP_DEV_REMOVED),
              "rejoin clears the ZAP_DEV_REMOVED flag");
        CHECK(snap.nwk_addr == 0x9ABC, "rejoin after leave refreshes nwk");
        CHECK(pool_count_active() == active0 + 1, "rejoined device is active again");

        // Unexpected SYS_RESET_IND after init = ZNP crash.
        CHECK(!zigbee_mgr_crashed(), "not crashed before the unexpected reset");
        znp_stub_inject_areq(MT_AREQ(ZNP_SYS), 0x80, nullptr, 0);
        CHECK(zigbee_mgr_crashed(),
              "post-init SYS_RESET_IND flags a ZNP crash (zigbee_mgr_crashed)");
    }

    // ── G6: interview trigger / flush + configure-queue surface ─────────
    {
        printf("\nG6 interview trigger + configure queue surface\n");
        CHECK(!zigbee_interview_trigger(0x0123456789ABCDEFULL),
              "interview_trigger returns false for a device not in the pool");
        CHECK(zigbee_interview_trigger(kJoinIeee),
              "interview_trigger returns true for a pooled device (queued)");
        zigbee_interview_flush_join_queue();
        CHECK(true, "flush_join_queue is callable without crashing");

        zigbee_configure_init();          // already run during init; must be idempotent
        zigbee_configure_enqueue(kJoinIeee);
        CHECK(true, "configure_init idempotent + enqueue callable "
                    "(worker drain/dedup not host-run — integration-shaped)");
    }


    // ── G12: battery_pct mirroring (zhc_shadow_bridge) ──────────────────
    // ZapDevice::battery_pct is read by hap_json's device list and by both
    // firmwares' ws_bridge, and used to be written by nothing at all — every
    // device reported 0% forever. These lock in the three things that were
    // easy to get wrong: the float ×100 scaling, the write-only-on-change
    // rule, and not reacting to unrelated keys.
    {
        printf("\nG12 battery_pct mirroring\n");
        pool_clear();
        // The bridge calls device_shadow_process(); nothing else in this
        // harness exercised that path, so the shadow was never initialised and
        // driving the callback segfaulted.
        device_shadow_init();
        zhc_shadow_bridge_register();
        CHECK(g_stub_shadow_fn != nullptr, "shadow bridge registers its callback");
        // zhc_adapter's contract: each decoded report ends with REPORT_END.
        auto report = [](uint64_t ieee, const char* key, uint8_t kind, int64_t i, uint64_t u, float f, bool b,
                         const char* str) {
            g_stub_shadow_fn(ieee, key, kind, i, u, f, b, str);
            g_stub_shadow_fn(ieee, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);
        };

        const uint64_t kBatIeee = 0x2222000000000009ULL;
        ZapDevice* d = pool_add();
        d->ieee_addr   = kBatIeee;
        d->nwk_addr    = 0x2009;
        d->battery_pct = 0;

        // Uint decode: percent lands verbatim.
        report(kBatIeee, "battery", 2 /*Uint*/, 0, 87, 0.0f, false, nullptr);
        CHECK(zigbee_pool_snapshot(kBatIeee, &snap) && snap.battery_pct == 87,
              "uint battery=87 mirrors to battery_pct");

        // Float decode: the bridge stores value × 100, so it must divide back.
        report(kBatIeee, "battery", 4 /*Float*/, 0, 0, 42.0f, false, nullptr);
        CHECK(zigbee_pool_snapshot(kBatIeee, &snap) && snap.battery_pct == 42,
              "float battery=42.0 unscales (NOT 4200)");

        // An unrelated key must not touch it.
        report(kBatIeee, "voltage", 2 /*Uint*/, 0, 3000, 0.0f, false, nullptr);
        CHECK(zigbee_pool_snapshot(kBatIeee, &snap) && snap.battery_pct == 42,
              "unrelated key leaves battery_pct alone");

        // Out-of-range input clamps rather than wrapping the uint16.
        report(kBatIeee, "battery", 2 /*Uint*/, 0, 250, 0.0f, false, nullptr);
        CHECK(zigbee_pool_snapshot(kBatIeee, &snap) && snap.battery_pct == 100,
              "out-of-range battery clamps to 100");

        // Unknown device: must not crash or invent a pool entry.
        const uint16_t before = pool_count();
        report(0xFEEDFACEULL, "battery", 2 /*Uint*/, 0, 50, 0.0f, false, nullptr);
        CHECK(pool_count() == before, "battery for an unknown device adds no pool entry");

        // "No motion" default: an occupancy report carries the matched def's
        // interval into the shadow (the stub adapter gives the Aqara PIR 90 s),
        // so a sensor that never reports "no motion" gets one without setup.
        const uint64_t kPirIeee = 0x2222000000000014ULL;
        ZapDevice* pir = pool_add();
        pir->ieee_addr = kPirIeee;
        pir->nwk_addr  = 0x2014;
        std::snprintf(pir->model_id, sizeof(pir->model_id), "%s", "lumi.sensor_motion.aq2");
        report(kPirIeee, "occupancy", 1 /*Bool*/, 0, 0, 0.0f, true, nullptr);
        CHECK(device_shadow_get_occupancy_timeout(kPirIeee) == 90,
              "an occupancy report passes the def's 90 s default to the shadow");
        const uint64_t kPlainIeee = 0x2222000000000015ULL;
        ZapDevice* plain = pool_add();
        plain->ieee_addr = kPlainIeee;
        plain->nwk_addr  = 0x2015;
        std::snprintf(plain->model_id, sizeof(plain->model_id), "%s", "TS0202");
        report(kPlainIeee, "occupancy", 1 /*Bool*/, 0, 0, 0.0f, true, nullptr);
        CHECK(device_shadow_get_occupancy_timeout(kPlainIeee) == 0,
              "a def without the option gets no interval (reports no-motion itself)");

        // Vibration reset: a vibration report carries the matched def's
        // vibration_timeout into the shadow (the stub adapter gives DJT11LM 90 s).
        const uint64_t kVibIeee = 0x2222000000000016ULL;
        ZapDevice* vib = pool_add();
        vib->ieee_addr = kVibIeee;
        vib->nwk_addr  = 0x2016;
        std::snprintf(vib->model_id, sizeof(vib->model_id), "%s", "lumi.vibration.aq1");
        report(kVibIeee, "vibration", 1 /*Bool*/, 0, 0, 0.0f, true, nullptr);
        CHECK(device_shadow_get_vibration_timeout(kVibIeee) == 90,
              "a vibration report passes the def's 90 s vibration_timeout to the shadow");
        report(kPlainIeee, "vibration", 1 /*Bool*/, 0, 0, 0.0f, true, nullptr);
        CHECK(device_shadow_get_vibration_timeout(kPlainIeee) == 0, "a def without the option gets none");

        // W6-H4: a legacy Tuya curtain motor's running report carries its def's 3 s reset (the stub: TS0601).
        const uint64_t kCoverIeee = 0x2222000000000017ULL;
        ZapDevice* cover = pool_add();
        cover->ieee_addr = kCoverIeee;
        cover->nwk_addr  = 0x2017;
        std::snprintf(cover->model_id, sizeof(cover->model_id), "%s", "TS0601");
        report(kCoverIeee, "running", 1 /*Bool*/, 0, 0, 0.0f, true, nullptr);
        CHECK(device_shadow_get_reset_timeout(kCoverIeee, "running") == 3,
              "a running report passes the def's 3 s running reset to the shadow");
        report(kPlainIeee, "running", 1 /*Bool*/, 0, 0, 0.0f, true, nullptr);
        CHECK(device_shadow_get_reset_timeout(kPlainIeee, "running") == 0 && device_shadow_get_vibration_timeout(kVibIeee) == 90,
              "a def without one gets none, and another device's vibration reset stays");

        // z2m's per-channel occupancy (TERNCY-PP01's occupancy_left / _right; zcl_attr_key_channel) carries the
        // default too; a setting that only starts with occupancy does not (task C7 fix round 1).
        const uint64_t kSidesIeee = 0x2222000000000021ULL;
        ZapDevice* sides = pool_add();
        sides->ieee_addr = kSidesIeee;
        sides->nwk_addr  = 0x2021;
        std::snprintf(sides->model_id, sizeof(sides->model_id), "%s", "TERNCY-PP01");
        report(kSidesIeee, "occupancy_timeout", 2 /*Uint*/, 0, 30, 0.0f, false, nullptr);
        CHECK(device_shadow_get_occupancy_timeout(kSidesIeee) == 0, "occupancy_timeout=30 is a setting: no default from it");
        report(kSidesIeee, "occupancy_left", 1 /*Bool*/, 0, 0, 0.0f, true, nullptr);
        CHECK(device_shadow_get_occupancy_timeout(kSidesIeee) == 90, "a side's occupancy passes the def's 90 s default");

        // A raw `dp_<id>` the definition now decodes: zhc_adapter sends
        // ZHAC_SHADOW_KIND_REMOVE and the saved value goes.
        report(kBatIeee, "dp_20", 3 /*Int*/, 5, 0, 0.0f, false, nullptr);
        ShadowAttr sa{};
        CHECK(device_shadow_get_attr(kBatIeee, "dp_20", &sa) && sa.int_val == 5, "raw dp_20 saved");
        report(kBatIeee, "dp_20", ZHAC_SHADOW_KIND_REMOVE, 0, 0, 0.0f, false, nullptr);
        CHECK(!device_shadow_get_attr(kBatIeee, "dp_20", &sa), "REMOVE kind drops the saved dp_20");
        CHECK(zigbee_pool_snapshot(kBatIeee, &snap) && snap.battery_pct == 100,
              "and leaves the device alone");

        // A float is stored ×100 to the nearest hundredth: 20.05f is 20.0499…,
        // which truncation stored as 2004 (shown 20.04).
        report(kBatIeee, "local_temperature", 4 /*Float*/, 0, 0, 20.05f, false, nullptr);
        CHECK(device_shadow_get_attr(kBatIeee, "local_temperature", &sa) && sa.int_val == 2005,
              "float 20.05 is stored as 2005, not 2004");
        report(kBatIeee, "local_temperature", 4 /*Float*/, 0, 0, -5.05f, false, nullptr);
        CHECK(device_shadow_get_attr(kBatIeee, "local_temperature", &sa) && sa.int_val == -505,
              "float -5.05 is stored as -505");

        // A manual re-interview forgets the cached rows. An interviewed device
        // takes task_interview's rejoin fast path, which never reaches
        // do_interview's clear, so a key its definition no longer reports
        // (BHT-002 `state`, now `system_mode`) would otherwise stay forever.
        report(kBatIeee, "state", 1 /*Bool*/, 0, 0, 0.0f, true, nullptr);
        CHECK(device_shadow_get_attr(kBatIeee, "state", &sa), "state row cached before re-interview");
        CHECK(zigbee_interview_trigger(kBatIeee), "re-interview accepted for a pooled device");
        CHECK(!device_shadow_get_attr(kBatIeee, "state", &sa) &&
                  !device_shadow_get_attr(kBatIeee, "local_temperature", &sa),
              "re-interview clears the cached rows");
        CHECK(zigbee_pool_snapshot(kBatIeee, &snap) && snap.battery_pct == 100,
              "and keeps the device record");
        zigbee_interview_flush_join_queue();
    }

    // ── G12b: after a restart nothing has reported yet, so nobody has set the definitions' intervals: boot does ──
    {
        printf("\nG12b resets resumed at boot\n");
        pool_clear();
        device_shadow_init();
        auto dev = [](uint64_t ieee, const char* model, const char* key) {
            ZapDevice* z = pool_add();
            z->ieee_addr = ieee;
            strcpy(z->model_id, model);
            ZclAttribute a[1]{};
            zcl_attr_set_int(&a[0], key, 1, VAL_BOOL);
            device_shadow_process_ieee(ieee, a, 1);   // the restored value; no definition asked
        };
        dev(0x2222000000000021ULL, "lumi.sensor_motion.aq2", "occupancy");
        dev(0x2222000000000022ULL, "TERNCY-PP01", "occupancy_left");
        dev(0x2222000000000023ULL, "lumi.vibration.aq1", "vibration");
        dev(0x2222000000000024ULL, "TS0601", "running");
        dev(0x2222000000000025ULL, "TS011F", "state");
        CHECK(device_shadow_get_occupancy_timeout(0x2222000000000021ULL) == 0, "before: no interval");
        zhc_shadow_resume_timers();
        CHECK(device_shadow_get_occupancy_timeout(0x2222000000000021ULL) == 90, "a motion sensor has its 90 s");
        CHECK(device_shadow_get_occupancy_timeout(0x2222000000000022ULL) == 90, "a channel's occupancy too");
        CHECK(device_shadow_get_vibration_timeout(0x2222000000000023ULL) == 90, "a vibration sensor has its reset");
        CHECK(device_shadow_get_reset_timeout(0x2222000000000024ULL, "running") == 3, "a curtain motor has its 3 s");
    }

    // ── G13: meter-poll device source (zhc_shadow_bridge) ───────────────
    // zhc_adapter's meter polling walks the pool through this hook: it must
    // list live devices with their nwk/power source/identity, blank removed
    // or unidentified entries (ieee 0), and stop past the end.
    {
        printf("\nG13 meter-poll device source\n");
        pool_clear();
        zhc_shadow_bridge_register();
        CHECK(g_stub_poll_source != nullptr, "shadow bridge registers the poll source");

        ZapDevice* plug = pool_add();
        plug->ieee_addr = 0xA4C1380000000001ULL;
        plug->nwk_addr = 0x1234;
        plug->power_source = 0x01;
        plug->device_type = 1;               // a router, from the node descriptor
        strcpy(plug->model_id, "TS011F");
        strcpy(plug->manufacturer_name, "_TZ3000_okaz9tjs");
        plug->endpoint_count = 2;
        plug->endpoints[0] = 242;            // Green Power: never the ping endpoint
        plug->endpoints[1] = 11;
        ZapDevice* gone = pool_add();
        gone->ieee_addr = 0xA4C1380000000002ULL;
        strcpy(gone->model_id, "TS011F");
        zap_dev_mark_removed(gone);
        ZapDevice* fresh = pool_add();   // interview not done: no model yet
        fresh->ieee_addr = 0xA4C1380000000003ULL;

        zhac_poll_device_t pd{};
        CHECK(g_stub_poll_source(0, &pd) && pd.ieee == 0xA4C1380000000001ULL &&
              pd.nwk == 0x1234 && pd.power_source == 0x01 &&
              strcmp(pd.model_id, "TS011F") == 0 &&
              strcmp(pd.manufacturer_name, "_TZ3000_okaz9tjs") == 0,
              "live device listed with nwk, power source and identity");
        CHECK(pd.ping_ep == 11, "pings go to the first endpoint that is not Green Power");
        CHECK(pd.logical_type == 1, "the node descriptor's logical type goes with it (pinged or not)");
        CHECK(g_stub_poll_source(1, &pd) && pd.ieee == 0, "removed device blanked");
        CHECK(g_stub_poll_source(2, &pd) && pd.ieee == 0, "device without model blanked");
        CHECK(!g_stub_poll_source(3, &pd), "false past the end");

        // A frame that ended a long silence (an answered ping) reaches the
        // event bus as DEVICE_SEEN with the ieee, for the last_seen push.
        CHECK(g_stub_seen_fn != nullptr, "shadow bridge registers the seen hook");
        event_bus_init();   // nothing earlier in this harness started the bus
        uint64_t seen_ieee = 0;
        // This harness's queues never deliver; a subscriber filter runs inside
        // event_bus_publish itself, so it sees the event.
        const EventSubHandle h = event_bus_subscribe(EventType::DEVICE_SEEN, [](const Event&) {},
            [&seen_ieee](const Event& e) {
                memcpy(&seen_ieee, e.data, sizeof(seen_ieee));
                return true;
            });
        CHECK(h != EVENT_SUB_INVALID, "subscribe DEVICE_SEEN");
        if (g_stub_seen_fn) g_stub_seen_fn(0xA4C1380000000001ULL);
        CHECK(seen_ieee == 0xA4C1380000000001ULL, "seen hook publishes DEVICE_SEEN with the ieee");
        event_bus_unsubscribe(h);

        // A device that let its ping go unanswered reaches the bus as DEVICE_OFFLINE (research 2026-11-18 B7).
        CHECK(g_stub_offline_fn != nullptr, "shadow bridge registers the offline hook");
        uint64_t gone_ieee = 0;
        const EventSubHandle h2 = event_bus_subscribe(EventType::DEVICE_OFFLINE, [](const Event&) {},
            [&gone_ieee](const Event& e) {
                memcpy(&gone_ieee, e.data, sizeof(gone_ieee));
                return true;
            });
        if (g_stub_offline_fn) g_stub_offline_fn(0xA4C1380000000002ULL);
        CHECK(gone_ieee == 0xA4C1380000000002ULL, "offline hook publishes DEVICE_OFFLINE with the ieee");
        event_bus_unsubscribe(h2);
    }

    // ── G16: a decoded report reaches the bus as one report (review 2026-11-19 P3 #1) ──
    // zhc_adapter hands the bridge one key per call and closes the report with
    // REPORT_END. The shadow must get the keys in one call: then every ZCL_ATTR
    // event but the report's last says `more`, and mqtt_glue sends the device's
    // full state once per report instead of once per value.
    {
        printf("\nG16 a decoded report is published as one report\n");
        const uint64_t kPlugIeee = 0x2222000000000020ULL;
        ZapDevice* plug = pool_add();
        plug->ieee_addr = kPlugIeee;
        plug->nwk_addr  = 0x2016;
        std::vector<uint8_t> more;
        const EventSubHandle h = event_bus_subscribe(EventType::ZCL_ATTR, [](const Event&) {},
            [&more, kPlugIeee](const Event& e) {
                ZclAttrEvent z;
                memcpy(&z, e.data, sizeof(z));
                if (z.ieee == kPlugIeee) more.push_back(z.more);
                return true;
            });
        CHECK(h != EVENT_SUB_INVALID, "subscribe ZCL_ATTR");
        g_stub_shadow_fn(kPlugIeee, "voltage", 2 /*Uint*/, 0, 230, 0.0f, false, nullptr);
        g_stub_shadow_fn(kPlugIeee, "current", 4 /*Float*/, 0, 0, 0.5f, false, nullptr);
        g_stub_shadow_fn(kPlugIeee, "power", 2 /*Uint*/, 0, 115, 0.0f, false, nullptr);
        CHECK(more.empty(), "nothing is published before the report ends");
        g_stub_shadow_fn(kPlugIeee, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);
        CHECK(more == (std::vector<uint8_t>{1, 1, 0}), "the end publishes the three keys as one report");
        ShadowAttr sa{};
        CHECK(device_shadow_get_attr(kPlugIeee, "power", &sa) && sa.int_val == 115, "  and the shadow holds them");
        more.clear();
        g_stub_shadow_fn(kPlugIeee, "power", 2 /*Uint*/, 0, 120, 0.0f, false, nullptr);
        g_stub_shadow_fn(kPlugIeee, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);
        CHECK(more == (std::vector<uint8_t>{0}), "a one-key report is its own last");
        more.clear();
        g_stub_shadow_fn(kPlugIeee, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);
        CHECK(more.empty(), "an end with no keys publishes nothing");
        event_bus_unsubscribe(h);
    }

    // ── G14: radio text is stored JSON-safe (review 2026-10-24 ZR-03) ───
    // A control byte in a model or manufacturer string reached every JSON
    // the hub writes raw (ArduinoJson escapes only a few), and one such
    // device emptied the hub page's device list. Control bytes and invalid
    // UTF-8 become '?', and a cut never splits a character.
    {
        printf("\nG14 identity and string values are stored JSON-safe\n");
        const uint8_t model[] = {'A', 0x01, 'B', 0x1F, 0x7F, 'C', 0xC3, 0xA9};   // ..."Cé"
        uint8_t mfg[34];                                     // 32 x 'x' + "é": the cut lands inside it
        memset(mfg, 'x', 32);
        mfg[32] = 0xC3; mfg[33] = 0xA9;
        uint8_t f[3 + 5 + sizeof(model) + 5 + sizeof(mfg)];
        size_t n = 0;
        f[n++] = 0x18; f[n++] = 0x01; f[n++] = 0x01;        // Read Attributes Response
        f[n++] = 0x05; f[n++] = 0x00; f[n++] = 0x00; f[n++] = 0x42; f[n++] = sizeof(model);
        memcpy(f + n, model, sizeof(model)); n += sizeof(model);
        f[n++] = 0x04; f[n++] = 0x00; f[n++] = 0x00; f[n++] = 0x42; f[n++] = sizeof(mfg);
        memcpy(f + n, mfg, sizeof(mfg)); n += sizeof(mfg);
        char mo[34] = {}, mf[34] = {};
        uint16_t code = 0;
        CHECK(zigbee_parse_basic_identity(f, (uint8_t)n, mo, sizeof(mo), mf, sizeof(mf), &code),
              "the identity frame parses");
        CHECK(strcmp(mo, "A?B??C\xC3\xA9") == 0, "control bytes become '?', UTF-8 stays");
        CHECK(strlen(mf) == 32 && strspn(mf, "x") == 32, "a cut never keeps half a character");

        // W6-B2 H6: Basic applicationVersion (0x0001, uint8) out of the interview's read: HOBEIAN ZG-101Z answers
        // 145 (z2m's fingerprint), so the hub can tell it from ZG-101ZD. A failed read or none: -1.
        const uint8_t av[] = {0x18, 0x04, 0x01, 0x04, 0x00, 0x86,                      // 0x0004 unsupported
                              0x01, 0x00, 0x00, 0x20, 145,                             // 0x0001 uint8 145
                              0x05, 0x00, 0x00, 0x42, 0x06, 'T', 'S', '0', '0', '4', 'F'};
        CHECK(zigbee_parse_app_version(av, sizeof(av)) == 145, "applicationVersion 145 read");
        const uint8_t no_av[] = {0x18, 0x05, 0x01, 0x01, 0x00, 0x86, 0x05, 0x00, 0x00, 0x42, 0x01, 'X'};
        CHECK(zigbee_parse_app_version(no_av, sizeof(no_av)) == -1, "  unsupported: -1");
        CHECK(zigbee_parse_app_version(nullptr, 0) == -1, "  no frame: -1");
        // W6-B fix round 2 (I-B): the late path sees Basic reports too (no status byte).
        const uint8_t av_rep[] = {0x18, 0x06, 0x0A, 0x01, 0x00, 0x20, 145};
        CHECK(zigbee_parse_app_version(av_rep, sizeof(av_rep)) == 145, "  from a Basic report too");
        // W6-B fix round 3 (m-d): global, not manufacturer-specific frames only.
        const uint8_t mfr_rep[] = {0x1C, 0x5F, 0x11, 0x07, 0x0A, 0x01, 0x00, 0x20, 145};   // a vendor's own 0x0001
        CHECK(zigbee_parse_app_version(mfr_rep, sizeof(mfr_rep)) == -1, "  not from a manufacturer-specific report");
        const uint8_t cmd[] = {0x19, 0x08, 0x0A, 0x01, 0x00, 0x20, 145};                  // a cluster command 0x0A
        CHECK(zigbee_parse_app_version(cmd, sizeof(cmd)) == -1, "  nor from a cluster-specific command");

        const uint8_t bad[] = {0xFF, 0x80, 'Z', 0x00, 'Q'};
        uint8_t g[3 + 5 + sizeof(bad)] = {0x18, 0x02, 0x01, 0x05, 0x00, 0x00, 0x42, sizeof(bad)};
        memcpy(g + 8, bad, sizeof(bad));
        CHECK(zigbee_parse_basic_identity(g, sizeof(g), mo, sizeof(mo), nullptr, 0, nullptr) &&
              strcmp(mo, "??Z") == 0, "invalid UTF-8 becomes '?', a NUL ends the text");

        // Two definitions match on such text and carry these stored forms (embedded-zhc
        // lumi/SJCGQ12LM_ES.cpp, lonsonho/generated/Lon_ZB_RGBCW.cpp): keep them in step.
        char t[40];
        const uint8_t es[] = {'l', 'u', 'm', 'i', '.', 'f', 'l', 'o', 'o', 'd', '.', 'a', 'g', 'l', '0', '2',
                              '\t', 'F', 0x01};
        zigbee_copy_text(t, sizeof(t), es, sizeof(es));
        CHECK(strcmp(t, "lumi.flood.agl02?F?") == 0, "Aqara SJCGQ12LM-ES modelID as stored");
        const uint8_t ew[] = {'e', 'W', 'e', 'L', 'i', 0x01, 0x00, 0x10};
        zigbee_copy_text(t, sizeof(t), ew, sizeof(ew));
        CHECK(strcmp(t, "eWeLi?") == 0, "Lonsonho manufacturer eWeLi 01 00 10 as stored (the NUL ends it)");

        // C9: a NUL-led modelIdentifier (EcoSmart's 32-byte ids, which z2m matches whole) is kept whole in the
        // form embedded-zhc ecosmart/Eco_D15xx.cpp lists: control -> '?', each invalid UTF-8 sequence -> '~'.
        uint8_t eco[32] = {0x00, 0x02, 0x00, 0x04, '^', 0xFF, 0xFE, '&'};   // the rest NUL, then 0x0E
        eco[31] = 0x0E;
        uint8_t h[3 + 5 + sizeof(eco)] = {0x18, 0x03, 0x01, 0x05, 0x00, 0x00, 0x42, sizeof(eco)};
        memcpy(h + 8, eco, sizeof(eco));
        CHECK(zigbee_parse_basic_identity(h, sizeof(h), mo, sizeof(mo), nullptr, 0, nullptr) &&
              strcmp(mo, "????^~~&????????????????????????") == 0, "EcoSmart D1531 NUL-led id kept whole");
        const uint8_t sub[] = {0x00, 'A', 0xE2, 0x82, 'B', 0xF0, 0x9F, 0x98, 0x80, 0xC3};
        zigbee_copy_model_id(t, sizeof(t), sub, sizeof(sub));
        CHECK(strcmp(t, "?A~B\xF0\x9F\x98\x80~") == 0, "one '~' per maximal invalid subpart (as Node), UTF-8 kept");
        const uint8_t padded[] = {'T', 'S', '0', '6', '0', '1', 0x00, 0x00};
        zigbee_copy_model_id(t, sizeof(t), padded, sizeof(padded));
        CHECK(strcmp(t, "TS0601") == 0, "NUL padding after an id still ends it");
        const uint8_t nuls[] = {0x00, 0x00, 0x01};
        zigbee_copy_model_id(t, sizeof(t), nuls, sizeof(nuls));
        CHECK(t[0] == '\0', "an id of NUL / control bytes only stays empty");
        // W6-T2 (ledger 372): Trust ZYCT-202's old firmware reports 17 NUL bytes, which z2m matches whole (its first
        // zigbeeModel). Kept in the NUL-led form: one '?' per NUL, so a definition can list it.
        const uint8_t zyct[17] = {};
        zigbee_copy_model_id(t, sizeof(t), zyct, sizeof(zyct));
        CHECK(strcmp(t, "?????????????????") == 0, "an all-NUL id (ZYCT-202) is kept as one '?' per NUL");

        // A record stored before this fix is cleaned when it is restored.
        pool_clear();
        ZapDevice old{};
        old.ieee_addr = 0x5333000000000033ULL;
        std::strcpy(old.model_id, "TS\x01" "0601");
        std::strcpy(old.manufacturer_name, "_TZ\x02");
        CHECK(zap_store_save_device(&old), "seed a stored record with control bytes");
        zigbee_pool_restore_persisted();
        CHECK(zigbee_pool_snapshot(0x5333000000000033ULL, &snap) &&
              strcmp(snap.model_id, "TS?0601") == 0 && strcmp(snap.manufacturer_name, "_TZ?") == 0,
              "restore stores the cleaned identity");
        zap_store_delete_device(0x5333000000000033ULL);

        // String values a definition decodes from radio bytes.
        zhc_shadow_bridge_register();
        const uint64_t kPad = 0x2222000000000016ULL;
        ZapDevice* pad = pool_add();
        pad->ieee_addr = kPad;
        g_stub_shadow_fn(kPad, "mode", 5 /*String*/, 0, 0, 0.0f, false, "12\x01" "4");
        g_stub_shadow_fn(kPad, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);   // the report ends
        ShadowAttr sa{};
        CHECK(device_shadow_get_attr(kPad, "mode", &sa) && strcmp(sa.str_val, "12?4") == 0,
              "a decoded string value is stored with '?' for the control byte");
        // The one such value seen so far, a keypad's action_code, is the PIN
        // typed on it: published with its press, never kept (review ZR-06).
        g_stub_shadow_fn(kPad, "action_code", 5 /*String*/, 0, 0, 0.0f, false, "1234");
        g_stub_shadow_fn(kPad, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);   // the report ends
        CHECK(!device_shadow_get_attr(kPad, "action_code", &sa), "a keypad code is not kept in the shadow");
        pool_clear();
    }

    // ── G15: the decoder reads a kept setting (security review 2026-11-03 F-04)
    // A restart zeroes the decoder's per-device memory; until a device reports
    // its temperature unit (floor sensor, meter mode) again, the decoder asks
    // for the text the shadow kept, restored from flash at boot.
    {
        printf("\nG15 kept settings for the decoder\n");
        pool_clear();
        zhc_shadow_bridge_register();
        CHECK(g_stub_state_text_fn != nullptr, "shadow bridge registers the state-text hook");
        const uint64_t kIr = 0x2222000000000017ULL;
        ZapDevice* ir = pool_add();
        ir->ieee_addr = kIr;
        g_stub_shadow_fn(kIr, "temperature_unit", 5 /*String*/, 0, 0, 0.0f, false, "fahrenheit");
        g_stub_shadow_fn(kIr, "humidity", 2 /*Uint*/, 0, 40, 0.0f, false, nullptr);
        g_stub_shadow_fn(kIr, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);   // the report ends
        char out[48] = "x";
        CHECK(g_stub_state_text_fn && g_stub_state_text_fn(kIr, "temperature_unit", out, sizeof(out)) &&
              strcmp(out, "fahrenheit") == 0, "a kept text value is handed back");
        // A number is handed back as decimal text (R-8c, state_text_int_and_bool below).
        CHECK(g_stub_state_text_fn && g_stub_state_text_fn(kIr, "humidity", out, sizeof(out)) &&
              strcmp(out, "40") == 0, "a whole number is handed back as decimal text");
        CHECK(g_stub_state_text_fn && !g_stub_state_text_fn(kIr, "sensor", out, sizeof(out)), "nothing kept: false");
        // W6-B9: a decoded key the definition does not expose is kept and handed back all the same (SR-ZG9093TRV's
        // setpoint writer reads `away_or_boost_mode`, published from 0x2002 and in no expose; the shadow keeps
        // every key the decoder emits).
        g_stub_shadow_fn(kIr, "away_or_boost_mode", 5 /*String*/, 0, 0, 0.0f, false, "away");
        g_stub_shadow_fn(kIr, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);
        CHECK(g_stub_state_text_fn && g_stub_state_text_fn(kIr, "away_or_boost_mode", out, sizeof(out)) &&
                  strcmp(out, "away") == 0,
              "an unexposed decoded key (away_or_boost_mode) is kept and handed back");
        CHECK(g_stub_state_text_fn && !g_stub_state_text_fn(0xFEEDFACEULL, "temperature_unit", out, sizeof(out)),
              "unknown device: false");
        char small[10];   // "fahrenheit" needs 11: never handed back cut
        CHECK(g_stub_state_text_fn && !g_stub_state_text_fn(kIr, "temperature_unit", small, sizeof(small)),
              "a text that does not fit: false, not a prefix");
        pool_clear();
    }

    // ── C10: a decoded text past a slot (round 2026-12-07 C10) ─────────────
    // A zone list or a valve's history as JSON text, up to ZHAC_TEXT_MAX - 1 bytes, reaches the shadow whole (its
    // slot holds the marker), and a converter reading it back as kept state gets it whole. 1024 bytes and more: not
    // kept at all, never cut.
    {
        printf("\nC10 long decoded text\n");
        pool_clear();
        zhc_shadow_bridge_register();
        const uint64_t kFp = 0x2222000000000C10ULL;
        ZapDevice* fp = pool_add();
        fp->ieee_addr = kFp;
        const std::string zones = "[" + std::string(400, 'z') + "]";
        g_stub_shadow_fn(kFp, "native_zones", 5 /*String*/, 0, 0, 0.0f, false, zones.c_str());
        g_stub_shadow_fn(kFp, "history", 5 /*String*/, 0, 0, 0.0f, false, std::string(ZHAC_TEXT_MAX, 'h').c_str());
        g_stub_shadow_fn(kFp, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);
        ShadowAttr a{};
        ShadowText t;
        CHECK(device_shadow_get_attr(kFp, "native_zones", &a) && device_shadow_text(kFp, "native_zones", a.str_val, &t) &&
                  t.s == zones,
              "a 402-byte text reaches the shadow whole");
        CHECK(!device_shadow_get_attr(kFp, "history", &a), "a 1024-byte text is not kept (never cut)");
        char out[ZHAC_TEXT_MAX] = {};
        CHECK(g_stub_state_text_fn && g_stub_state_text_fn(kFp, "native_zones", out, sizeof(out)) && out == zones,
              "a converter reads the long text back whole");
        char small[100];
        CHECK(g_stub_state_text_fn && !g_stub_state_text_fn(kFp, "native_zones", small, sizeof(small)),
              "  and gets false, not a prefix, when it does not fit");
        // Fix round 1 (C10 ruling): a text the decoder marks JSON (a leading kZclJsonMark) is kept as JSON without
        // the mark, short ones too, so WS / MQTT publish it as JSON; the mark never reaches a reader.
        const std::string list = "[{\"zone_id\":1}]";
        g_stub_shadow_fn(kFp, "zones_json", 5 /*String*/, 0, 0, 0.0f, false, (std::string(1, kZclJsonMark) + list).c_str());
        g_stub_shadow_fn(kFp, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);
        ShadowText tj;
        CHECK(device_shadow_get_attr(kFp, "zones_json", &a) && device_shadow_text(kFp, "zones_json", a.str_val, &tj) &&
                  tj.json && tj.s == list,
              "a JSON-marked text (14 bytes) is kept as JSON, the mark stripped");
        ShadowText tp;
        CHECK(device_shadow_text(kFp, "native_zones", nullptr, &tp) == false &&
                  device_shadow_get_attr(kFp, "native_zones", &a) && device_shadow_text(kFp, "native_zones", a.str_val, &tp) &&
                  !tp.json,
              "  an unmarked text is not JSON");
        // Fix round 2 (N1): any device can send the mark. A forged one with JSON that decodes to a control byte is
        // kept as the device sent it (escapes intact, raw control bytes still made '?'); the publishers then show it
        // as text (json_text.h, wired host suites device_get / mqtt_state).
        const std::string forged = std::string(1, kZclJsonMark) + "[\"a\\u0001b\"]\x01";
        g_stub_shadow_fn(kFp, "forged", 5 /*String*/, 0, 0, 0.0f, false, forged.c_str());
        g_stub_shadow_fn(kFp, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);
        ShadowText tf;
        CHECK(device_shadow_get_attr(kFp, "forged", &a) && device_shadow_text(kFp, "forged", a.str_val, &tf) && tf.json &&
                  std::string(tf.s) == "[\"a\\u0001b\"]?",
              "a forged mark from a radio frame: kept as sent, its raw control byte made '?'");
        pool_clear();
    }

    // ── D2: a meter's multiplier / divisor kept in flash across a restart ──
    // The adapter hands each device's kept pairs to the platform as one blob; the bridge keeps it in NVS so the
    // next boot reads it back (no re-interview), and drops it with the device.
    {
        printf("\nD2 kept meter pairs (attr blob)\n");
        zhc_shadow_bridge_register();
        CHECK(g_stub_attr_load && g_stub_attr_save, "shadow bridge registers the attr-blob hooks");
        if (g_stub_attr_load && g_stub_attr_save) {
            const uint64_t kMeter = 0x2222000000000D02ULL;
            const uint8_t blob[9] = {1, 0x04, 0x0B, 0x05, 0x06, 10, 0, 0, 0};   // ep 1, 0x0B04, 0x0605 = 10
            uint8_t out[32] = {};
            CHECK(g_stub_attr_load(kMeter, out, sizeof(out)) == 0, "nothing kept yet: empty");
            g_nvs_stub_set_fails = true;   // fix round 2, N1: the adapter tries again only when told it failed
            CHECK(!g_stub_attr_save(kMeter, blob, sizeof(blob)) && g_stub_attr_load(kMeter, out, sizeof(out)) == 0,
                  "a write flash refuses reports false");
            g_nvs_stub_set_fails = false;
            CHECK(g_stub_attr_save(kMeter, blob, sizeof(blob)), "a write that lands reports true");
            CHECK(g_stub_attr_load(kMeter, out, sizeof(out)) == static_cast<int>(sizeof(blob)) &&
                      memcmp(out, blob, sizeof(blob)) == 0,
                  "the blob comes back after a restart");
            CHECK(g_stub_attr_load(0x2222000000000D03ULL, out, sizeof(out)) == 0, "another device: none");
            CHECK(g_stub_attr_save(kMeter, nullptr, 0), "dropped with the device: true");
            CHECK(g_stub_attr_load(kMeter, out, sizeof(out)) == 0, "dropped with the device");
            CHECK(g_stub_attr_save(kMeter, nullptr, 0), "dropping what is not there: true (nothing to retry)");
        }
    }

    // ── state_text_int_and_bool (fp-gating-light-parity Task 8, R-8c) ────
    // A light's encoder reads the brightness and the on/off state it needs for a fade through the same hook; both
    // are shadow numbers, not text. VAL_INT is decimal, VAL_BOOL is "1" / "0"; a float (stored x100) stays a miss.
    {
        printf("\nstate_text_int_and_bool\n");
        pool_clear();
        zhc_shadow_bridge_register();
        const uint64_t kLt = 0x2222000000000018ULL;
        ZapDevice* lt = pool_add();
        lt->ieee_addr = kLt;
        g_stub_shadow_fn(kLt, "brightness", 2 /*Uint*/, 0, 200, 0.0f, false, nullptr);
        g_stub_shadow_fn(kLt, "offset", 3 /*Int*/, -15, 0, 0.0f, false, nullptr);
        g_stub_shadow_fn(kLt, "on", 1 /*Bool*/, 0, 0, 0.0f, true, nullptr);
        g_stub_shadow_fn(kLt, "off", 1 /*Bool*/, 0, 0, 0.0f, false, nullptr);
        g_stub_shadow_fn(kLt, "temperature", 4 /*Float*/, 0, 0, 21.5f, false, nullptr);
        g_stub_shadow_fn(kLt, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);   // the report ends
        char out[16] = "x";
        CHECK(g_stub_state_text_fn && g_stub_state_text_fn(kLt, "brightness", out, sizeof(out)) &&
              strcmp(out, "200") == 0, "VAL_INT 200 is \"200\"");
        CHECK(g_stub_state_text_fn && g_stub_state_text_fn(kLt, "offset", out, sizeof(out)) &&
              strcmp(out, "-15") == 0, "a negative VAL_INT keeps its sign");
        CHECK(g_stub_state_text_fn && g_stub_state_text_fn(kLt, "on", out, sizeof(out)) &&
              strcmp(out, "1") == 0, "VAL_BOOL true is \"1\"");
        CHECK(g_stub_state_text_fn && g_stub_state_text_fn(kLt, "off", out, sizeof(out)) &&
              strcmp(out, "0") == 0, "VAL_BOOL false is \"0\"");
        CHECK(g_stub_state_text_fn && g_stub_state_text_fn(kLt, "temperature", out, sizeof(out)) &&
              strcmp(out, "21.5") == 0, "a float (stored x100) is its natural number, \"21.5\"");
        char tiny[3];   // "200" needs 4: never handed back cut
        CHECK(g_stub_state_text_fn && !g_stub_state_text_fn(kLt, "brightness", tiny, sizeof(tiny)),
              "a number that does not fit: false, not a prefix");
        CHECK(g_stub_state_text_fn && g_stub_state_text_fn(kLt, "on", tiny, sizeof(tiny)) &&
              strcmp(tiny, "1") == 0, "a short buffer still takes \"1\"");
        pool_clear();
    }

    // ── state_text_float (z2m parity C2): WT-A03E reads its kept preset temperatures
    // back as text (strtod) to write the whole preset table; a VAL_FLOAT is kept x100.
    {
        printf("\nstate_text_float\n");
        pool_clear();
        zhc_shadow_bridge_register();
        const uint64_t kTh = 0x2222000000000019ULL;
        ZapDevice* th = pool_add();
        th->ieee_addr = kTh;
        g_stub_shadow_fn(kTh, "preset_home_temperature", 4 /*Float*/, 0, 0, 21.5f, false, nullptr);
        g_stub_shadow_fn(kTh, "preset_away_temperature", 4 /*Float*/, 0, 0, 16.0f, false, nullptr);
        g_stub_shadow_fn(kTh, "local_temperature_calibration", 4 /*Float*/, 0, 0, -0.05f, false, nullptr);
        g_stub_shadow_fn(kTh, "power", 4 /*Float*/, 0, 0, 1234.25f, false, nullptr);
        g_stub_shadow_fn(kTh, "offset", 4 /*Float*/, 0, 0, -12.3f, false, nullptr);
        g_stub_shadow_fn(kTh, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);
        char out[16] = "x";
        auto text = [&](const char* key) {
            return g_stub_state_text_fn && g_stub_state_text_fn(kTh, key, out, sizeof(out)) ? std::string(out)
                                                                                           : std::string("<none>");
        };
        CHECK(text("preset_home_temperature") == "21.5", "21.5 -> \"21.5\"");
        CHECK(text("preset_away_temperature") == "16", "a whole float has no fraction: \"16\"");
        CHECK(text("local_temperature_calibration") == "-0.05", "a small negative keeps its sign: \"-0.05\"");
        CHECK(text("power") == "1234.25", "two decimals: \"1234.25\"");
        CHECK(text("offset") == "-12.3", "\"-12.3\"");
        char tiny[4];   // "21.5" needs 5: never handed back cut
        CHECK(g_stub_state_text_fn && !g_stub_state_text_fn(kTh, "preset_home_temperature", tiny, sizeof(tiny)),
              "a float that does not fit: false, not a prefix");
        pool_clear();
    }

    // ── long_key_and_text_through_the_bridge (z2m parity C2) ──────────────────
    {
        printf("\nlong_key_and_text_through_the_bridge\n");
        pool_clear();
        zhc_shadow_bridge_register();
        const uint64_t kSr = 0x222200000000001AULL;
        ZapDevice* sr = pool_add();
        sr->ieee_addr = kSr;
        const char* kKey47 = "allow_the_use_of_an_external_temperature_sensor";
        const std::string text90 = std::string(30, '1') + std::string(30, '2') + std::string(30, '3');
        g_stub_shadow_fn(kSr, kKey47, 1 /*Bool*/, 0, 0, 0.0f, true, nullptr);
        g_stub_shadow_fn(kSr, "schedule_settings", 5 /*String*/, 0, 0, 0.0f, false, text90.c_str());
        g_stub_shadow_fn(kSr, nullptr, ZHAC_SHADOW_KIND_REPORT_END, 0, 0, 0.0f, false, nullptr);
        ShadowAttr sa{};
        CHECK(device_shadow_get_attr(kSr, kKey47, &sa) && strcmp(sa.key, kKey47) == 0 && sa.int_val == 1,
              "a 47-character key reaches the shadow whole");
        CHECK(device_shadow_get_attr(kSr, "schedule_settings", &sa) && text90 == sa.str_val,
              "a 90-byte text reaches the shadow whole");
        char big[128];
        CHECK(g_stub_state_text_fn && g_stub_state_text_fn(kSr, "schedule_settings", big, sizeof(big)) &&
              text90 == big, "and the decoder reads it back whole");
        pool_clear();
    }

    // ── G17: the endpoints a node lists a cluster on (round 2026-12-07 C5 fix 1, round 4) ──
    // A definition's bind / report row with endpoint 0 goes to them, as z2m configures every endpoint it finds with
    // the cluster (Develco sensors carry theirs on vendor endpoints). None found while a descriptor is missing (an
    // endpoint that lists no cluster: its Simple_Desc failed at the interview) is "not known" (-1), so the row can
    // say the device needs a re-interview rather than "no endpoint lists the cluster".
    {
        printf("\nG17 endpoints that list a cluster\n");
        pool_clear();
        zhc_shadow_bridge_register();
        CHECK(g_stub_node_endpoints != nullptr, "shadow bridge registers the endpoint lookup");
        const uint64_t kDev = 0x0015BC0000000201ULL;
        ZapDevice* d = pool_add();
        d->ieee_addr      = kDev;
        d->endpoint_count = 3;
        d->endpoints[0] = 35;
        d->endpoints[1] = 38;
        d->endpoints[2] = 39;
        d->clusters[0][0] = 0x0000;
        d->clusters[0][1] = 0x0001;
        d->clusters[0][2] = 0x0500;
        d->clusters[1][0] = 0x0402;
        d->clusters[2][0] = 0x0400;
        d->clusters[2][1] = 0x0402;
        uint8_t eps[8] = {};
        auto lookup = [&](uint64_t ieee, uint16_t cluster, size_t cap) {
            return g_stub_node_endpoints ? g_stub_node_endpoints(ieee, cluster, eps, cap) : -2;
        };
        CHECK(lookup(kDev, 0x0402, 8) == 2 && eps[0] == 38 && eps[1] == 39, "temperature: endpoints 38 and 39");
        CHECK(lookup(kDev, 0x0400, 8) == 1 && eps[0] == 39, "illuminance: endpoint 39");
        CHECK(lookup(kDev, 0x0006, 8) == 0, "known descriptors without the cluster: none (0)");
        CHECK(lookup(0xDEADULL, 0x0402, 8) == -1, "an unknown node: not known (-1)");
        CHECK(lookup(kDev, 0x0402, 1) == 1 && eps[0] == 38, "no more than the room given");
        // A sleeper whose Simple_Desc failed everywhere: endpoint 1 assumed, no cluster lists.
        const uint64_t kAsleep = 0x0015BC0000000202ULL;
        d = pool_add();
        d->ieee_addr      = kAsleep;
        d->endpoint_count = 1;
        d->endpoints[0]   = 1;
        CHECK(lookup(kAsleep, 0x0402, 8) == -1, "no descriptor read: not known (-1)");
        // A partial read: endpoint 1 answered, the vendor endpoints 35 / 38 did not.
        const uint64_t kPart = 0x0015BC0000000203ULL;
        d = pool_add();
        d->ieee_addr      = kPart;
        d->endpoint_count = 3;
        d->endpoints[0] = 1;
        d->endpoints[1] = 35;
        d->endpoints[2] = 38;
        d->clusters[0][0] = 0x0000;
        d->clusters[0][1] = 0x0003;
        CHECK(lookup(kPart, 0x0402, 8) == -1, "partial read, cluster not found: not known (-1), not 'none'");
        CHECK(lookup(kPart, 0x0003, 8) == 1 && eps[0] == 1, "partial read, cluster found: the endpoints it knows");
        pool_clear();
    }

    // ── G18: the adapter's cluster fallback refilled from the stored descriptors (round 2026-12-07 C8 fix 1, I1) ──
    // The fallback gets a device's clusters from its interview, which does not run again after a reboot; a registry
    // definition's supplement (exposes, decoding, binds) is built from them. The bridge hands them back endpoint by
    // endpoint, as the interview registered them (a zero is an empty slot; genBasic, 0x0000, the fallback never maps).
    {
        printf("\nG18 cluster fallback refilled from the stored descriptors\n");
        pool_clear();
        zhc_shadow_bridge_register();
        CHECK(g_stub_node_refill != nullptr, "shadow bridge registers the refill");
        const uint64_t kDev = 0x0015BC0000000211ULL;
        ZapDevice* d = pool_add();
        d->ieee_addr      = kDev;
        d->endpoint_count = 2;
        d->endpoints[0] = 1;
        d->endpoints[1] = 2;
        d->clusters[0][0] = 0x0000;
        d->clusters[0][1] = 0x0006;
        d->clusters[0][2] = 0x0702;
        d->clusters_out[0][0] = 0x0019;
        d->clusters[1][0] = 0x0006;
        g_stub_registered.clear();
        if (g_stub_node_refill) g_stub_node_refill(kDev);
        CHECK(g_stub_registered == "11:1 in 0006 0702 out 0019;11:2 in 0006 out;",
              "every stored endpoint, its input and output clusters");
        g_stub_registered.clear();
        if (g_stub_node_refill) g_stub_node_refill(0xDEADULL);
        CHECK(g_stub_registered.empty(), "an unknown node: nothing");
        // C8 review R2: an endpoint whose descriptor was never read (no cluster in or out) the interview skipped; the
        // refill skips it too, or it takes one of the fallback's 4 endpoint slots from a real one (5 here).
        const uint64_t kFive = 0x0015BC0000000212ULL;
        d = pool_add();
        d->ieee_addr      = kFive;
        d->endpoint_count = 5;
        for (uint8_t e = 0; e < 5; e++) d->endpoints[e] = e + 1;
        d->clusters[0][0] = 0x0006;
        d->clusters[2][0] = 0x0006;   // endpoint 2 (index 1): no descriptor
        d->clusters[3][0] = 0x0006;
        d->clusters[4][0] = 0x0702;
        g_stub_registered.clear();
        if (g_stub_node_refill) g_stub_node_refill(kFive);
        CHECK(g_stub_registered == "12:1 in 0006 out;12:3 in 0006 out;12:4 in 0006 out;12:5 in 0702 out;",
              "an endpoint with no cluster is skipped, as the interview skipped it");
        zap_dev_mark_removed(d);   // review N1: a removed device's frame takes no fallback slot
        g_stub_registered.clear();
        if (g_stub_node_refill) g_stub_node_refill(kFive);
        CHECK(g_stub_registered.empty(), "a removed device: nothing");
        pool_clear();
    }

    // ── G19: the definition's power source when the device reported none (Task 34, z2m configureSetPowerSourceWhenUnknown) ──
    // The worker applies it after a successful configure under the pool lock; the rule is zigbee_apply_power_source_when_unknown.
    // The stub adapter names TS011F mains (0x01) and TS0201 battery (0x03), as the library does for the z2m plug / sensor extends.
    {
        printf("\nG19 power source when unknown\n");
        pool_clear();
        auto dev = [](uint64_t ieee, const char* model, uint8_t reported) {
            ZapDevice* d = pool_add();
            d->ieee_addr = ieee;
            std::snprintf(d->model_id, sizeof(d->model_id), "%s", model);
            d->power_source = reported;
            return d;
        };
        auto settle = [](ZapDevice* d) {   // what the worker does with a successful configure
            return zigbee_apply_power_source_when_unknown(d, zhac_adapter_power_source_when_unknown(d->model_id, d->manufacturer_name));
        };
        ZapDevice* plug = dev(0x3333000000000001ULL, "TS011F", 0);
        CHECK(settle(plug) && plug->power_source == 0x01, "a plug that reported nothing gets the definition's mains");
        ZapDevice* sensor = dev(0x3333000000000002ULL, "TS0201", 0);
        CHECK(settle(sensor) && sensor->power_source == 0x03, "a sensor that reported nothing gets the definition's battery");
        ZapDevice* reported = dev(0x3333000000000003ULL, "TS011F", 0x03);
        CHECK(!settle(reported) && reported->power_source == 0x03, "a power source the device reported is never replaced (battery stays battery)");
        ZapDevice* backup = dev(0x3333000000000004ULL, "TS0201", 0x81);
        CHECK(!settle(backup) && backup->power_source == 0x81, "a reported mains with the backup bit set stays as reported");
        ZapDevice* none = dev(0x3333000000000005ULL, "TS0202", 0);
        CHECK(!settle(none) && none->power_source == 0, "a definition with no when-unknown value leaves the device unknown");
        CHECK(!zigbee_apply_power_source_when_unknown(nullptr, 0x01), "no device: nothing");
        CHECK(!zigbee_apply_power_source_when_unknown(plug, 0) && plug->power_source == 0x01, "value 0 changes nothing");
        pool_clear();
    }

    // ── G20: unhandled frames — one id parse, and a log per device (R4 D5) ──
    // The ring used to file a frame under zcl[2]: the command id (0x0A for every report), or a byte of the
    // manufacturer code on a manufacturer-specific frame. zb_diag_frame_id is the one parse; the device log is
    // keyed by IEEE, so a reused pool slot never shows another device's frames.
    {
        printf("\nG20 unhandled frames: id parse and per-device log\n");
        using Bytes = std::vector<uint8_t>;
        const Bytes kReport  = {0x18, 0x01, 0x0A, 0x00, 0x00, 0x29, 0x10, 0x09};
        const Bytes kXiaomi  = {0x1C, 0x5F, 0x11, 0x01, 0x0A, 0xF7, 0xFF, 0x41};
        const Bytes kDefRsp  = {0x18, 0x03, 0x0B, 0x01, 0x00};
        auto rec = [](uint16_t cluster, const Bytes& f, uint64_t ieee) {
            zb_diag_record_unhandled(cluster, f.data(), f.size(), ieee);
        };
        auto report_of = [](uint16_t attr) {   // a global Report Attributes frame for one attribute
            return Bytes{0x18, 0x01, 0x0A, uint8_t(attr & 0xFF), uint8_t(attr >> 8), 0x29, 0x10, 0x09};
        };
        auto ring_n = [](ZbUnhandledFrame* out) { return zb_diag_snapshot(out, 40); };
        const uint64_t A = 0x00124B00AAAA0001ULL, B = 0x00124B00BBBB0002ULL, C = 0x00124B00CCCC0003ULL;
        ZbDevUnhandled dv[16];
        ZbUnhandledFrame ring[40];
        zb_diag_init();
        zb_diag_reset();

        // frame_id_*: the parse
        ZbFrameId f = zb_diag_frame_id(kReport.data(), kReport.size());
        CHECK(!f.is_cmd && f.has_id && f.id == 0x0000 && !f.has_mfr && !f.cluster_specific,
              "frame_id_report_first_attr: a global report -> attr, the first attribute id, no mfr");
        f = zb_diag_frame_id(kXiaomi.data(), kXiaomi.size());
        CHECK(!f.is_cmd && f.has_id && f.id == 0xFFF7 && f.has_mfr && f.mfr == 0x115F,
              "frame_id_mfr_specific_report: the Xiaomi report -> attr 0xFFF7, mfr 0x115F (not 0x5F / 0x11)");
        const Bytes cc = {0x11, 0x07, 0x02};
        f = zb_diag_frame_id(cc.data(), cc.size());
        CHECK(f.is_cmd && f.has_id && f.id == 0x02 && !f.has_mfr && f.cluster_specific,
              "frame_id_cluster_command: a cluster command -> cmd 0x02, cluster_specific");
        const Bytes mc = {0x05, 0x02, 0x10, 0x33, 0x07};
        f = zb_diag_frame_id(mc.data(), mc.size());
        CHECK(f.is_cmd && f.has_id && f.id == 0x07 && f.has_mfr && f.mfr == 0x1002 && f.cluster_specific,
              "frame_id_mfr_cluster_command: a mfr-specific cluster command -> cmd 0x07, mfr 0x1002");
        f = zb_diag_frame_id(kDefRsp.data(), kDefRsp.size());
        CHECK(f.is_cmd && f.has_id && f.id == 0x0B && !f.cluster_specific,
              "frame_id_default_response: a Default Response -> cmd 0x0B, not cluster_specific");
        f = zb_diag_frame_id(nullptr, 5);
        CHECK(f.is_cmd && !f.has_id && !f.has_mfr && f.id == 0 && f.mfr == 0, "frame_id: a null frame counts as length 0");

        // frame_id_every_prefix: cut each frame to every length, with 0xEE after it; nothing may read past `len`
        for (const Bytes* fr : {&kXiaomi, &kReport}) {
            const bool mfr = fr == &kXiaomi;
            for (size_t n = 0; n <= fr->size(); n++) {
                uint8_t buf[16];
                std::memset(buf, 0xEE, sizeof buf);
                std::memcpy(buf, fr->data(), n);
                f = zb_diag_frame_id(buf, n);
                const size_t hdr = mfr ? 5 : 3;
                bool ok = (f.id & 0xFF) != 0xEE && (f.id >> 8) != 0xEE && (f.mfr & 0xFF) != 0xEE && (f.mfr >> 8) != 0xEE;
                if (n < hdr)            ok = ok && f.is_cmd && !f.has_mfr && !f.has_id && f.id == 0 && f.mfr == 0;
                else if (n < hdr + 2)   ok = ok && !f.is_cmd && f.has_mfr == mfr && f.mfr == (mfr ? 0x115F : 0) && !f.has_id;
                else                    ok = ok && !f.is_cmd && f.has_mfr == mfr && f.has_id && f.id == (mfr ? 0xFFF7 : 0x0000);
                char msg[96];
                std::snprintf(msg, sizeof msg, "frame_id_every_prefix: %s frame cut to %zu bytes",
                              mfr ? "mfr-specific" : "plain", n);
                CHECK(ok, msg);
            }
        }

        // the ring files a report under its attribute id, a manufacturer-specific one under the right id
        zb_diag_reset();
        rec(0x0402, kReport, A);
        uint16_t n = ring_n(ring);
        CHECK(n == 1 && ring[0].cluster_id == 0x0402 && ring[0].attr_or_cmd_id == 0x0000 && ring[0].is_cmd == 0,
              "ring_files_report_by_attr_id: a 0x0402 report of attribute 0 -> id 0x0000, attr (was 0x0A)");
        zb_diag_reset();
        rec(0xFCC0, kXiaomi, A);
        n = ring_n(ring);
        CHECK(n == 1 && ring[0].attr_or_cmd_id == 0xFFF7 && ring[0].is_cmd == 0,
              "ring_files_report_by_attr_id: the Xiaomi report -> id 0xFFF7, attr (was a mfr-code byte)");
        zb_diag_reset();
        rec(0x0402, report_of(1), A);
        rec(0x0402, Bytes{0x11, 0x08, 0x01}, A);   // cluster command 1 and attribute 1
        n = ring_n(ring);
        CHECK(n == 2, "ring: the key is (cluster, id, is_cmd): attribute 1 and command 1 are two entries");

        // device_log_keyed_by_ieee
        zb_diag_reset();
        rec(0x0402, report_of(1), A);
        rec(0x0402, report_of(2), A);
        rec(0x0402, report_of(1), B);
        CHECK(zb_diag_device_snapshot(A, dv, 16) == 2 && zb_diag_device_snapshot(B, dv, 16) == 1,
              "device_log_keyed_by_ieee: A holds 2, B holds 1");
        zb_diag_forget(A);
        CHECK(zb_diag_device_snapshot(A, dv, 16) == 0 && zb_diag_device_snapshot(B, dv, 16) == 1,
              "device_log_keyed_by_ieee: forget(A) leaves A empty and B with 1");
        rec(0x0006, Bytes{0x11, 0x09, 0x02}, C);
        n = zb_diag_device_snapshot(C, dv, 16);
        CHECK(n == 1 && dv[0].cluster_id == 0x0006 && dv[0].f.id == 0x02 && dv[0].f.is_cmd && dv[0].count == 1,
              "device_log_keyed_by_ieee: a new device takes the freed block and holds only its own frame");
        CHECK(zb_diag_device_snapshot(A, dv, 16) == 0, "device_log_keyed_by_ieee: the freed block shows nothing of A");
        rec(0x0402, report_of(7), A);   // the same IEEE paired again
        n = zb_diag_device_snapshot(A, dv, 16);
        CHECK(n == 1 && dv[0].f.id == 7 && dv[0].count == 1, "device_log_keyed_by_ieee: a re-paired IEEE starts with an empty log");
        CHECK(zb_diag_device_snapshot(A, dv, 0) == 0 && zb_diag_device_snapshot(A, nullptr, 16) == 0 && zb_diag_device_snapshot(0, dv, 16) == 0,
              "device_log: max 0, no buffer, ieee 0 -> 0");
        zb_diag_forget(0);   // no device: a no-op
        zb_diag_forget(0x00124B00DDDD0004ULL);   // a device with no log: a no-op

        // device_log_skips_plumbing: ZCL's own housekeeping never fills the 8 entries
        zb_diag_reset();
        rec(0x0006, kDefRsp, A);                                              // a Default Response
        rec(0x0402, Bytes{0x18, 0x04, 0x07, 0x00}, A);                        // a Configure Reporting Response
        rec(0x0000, Bytes{0x18, 0x05, 0x01, 0x05, 0x00, 0x00, 0x42, 0x01, 0x41}, A);   // a Read Attributes Response on Basic
        rec(0x0019, Bytes{0x01, 0x05, 0x01, 0x00, 0x7C, 0x11}, A);             // an OTA Query Next Image
        CHECK(zb_diag_device_snapshot(A, dv, 16) == 0 && ring_n(ring) == 4,
              "device_log_skips_plumbing: A's log is empty, the ring holds all 4");
        rec(0x0402, Bytes{0x18, 0x06, 0x01, 0x00, 0x00, 0x00, 0x29, 0x10, 0x09}, A);   // a Read Attributes Response on a sensor cluster
        CHECK(zb_diag_device_snapshot(A, dv, 16) == 0 && ring_n(ring) == 5,
              "device_log: a Read Attributes Response answers a read the hub sent, so it is not logged (the ring keeps it)");
        rec(0x0003, Bytes{0x11, 0x0A, 0x40}, A);   // a cluster command on an input-housekeeping cluster (Identify)
        CHECK(zb_diag_device_snapshot(A, dv, 16) == 0, "device_log: a cluster command on a housekeeping cluster is not logged");
        rec(0x0006, Bytes{0x11, 0x0B, 0x40}, A);   // a remote's cluster command is a real gap
        n = zb_diag_device_snapshot(A, dv, 16);
        CHECK(n == 1 && dv[0].cluster_id == 0x0006 && dv[0].f.is_cmd && dv[0].f.cluster_specific && dv[0].f.id == 0x40,
              "device_log: a cluster-specific command off a housekeeping cluster is logged (cmd)");
        rec(0x0402, Bytes{0x18, 0x07, 0x0A, 0x00, 0x00, 0x29, 0x10, 0x09}, A);   // a global Report Attributes is the device's own data
        CHECK(zb_diag_device_snapshot(A, dv, 16) == 2, "device_log: a global Report Attributes is logged (attr)");

        // device_log_skips_read_responses: the IAS interview reads 0x0500 0x0010; its answer is in the ring only
        zb_diag_reset();
        const Bytes kIasRead = {0x18, 0x08, 0x01, 0x10, 0x00, 0x00, 0xF0, 1, 2, 3, 4, 5, 6, 7, 8};   // Read Attributes Response: 0x0010 = an IEEE address
        rec(0x0500, kIasRead, A);
        n = ring_n(ring);
        CHECK(n == 1 && ring[0].cluster_id == 0x0500 && ring[0].attr_or_cmd_id == 0x0010 && ring[0].is_cmd == 0,
              "device_log_skips_read_responses: the ring holds the 0x0500 read response under attribute 0x0010");
        CHECK(zb_diag_device_snapshot(A, dv, 16) == 0, "device_log_skips_read_responses: the device log does not");
        rec(0x0500, Bytes{0x18, 0x09, 0x01, 0x10}, A);   // cut after the command id: still a read response
        CHECK(zb_diag_device_snapshot(A, dv, 16) == 0, "device_log_skips_read_responses: a read response cut before its id is not logged either");

        // device_log_skips_tuya_mcu_housekeeping: the hub answers or handles 0x11 / 0x24 / 0x25 itself
        zb_diag_reset();
        rec(0xEF00, Bytes{0x19, 0x0A, 0x11, 0x00, 0x00}, A);   // MCU version request
        rec(0xEF00, Bytes{0x19, 0x0B, 0x24, 0x00, 0x00}, A);   // time sync request
        rec(0xEF00, Bytes{0x19, 0x0C, 0x25, 0x00, 0x01, 0x00}, A);
        CHECK(ring_n(ring) == 3 && zb_diag_device_snapshot(A, dv, 16) == 0,
              "device_log_skips_tuya_mcu_housekeeping: 0xEF00 commands 0x11, 0x24, 0x25 are in the ring, not in the device log");

        // device_log_keeps_tuya_data_reports: the rest of 0xEF00 is the device's data
        rec(0xEF00, Bytes{0x19, 0x0D, 0x02, 0x00, 0x01, 0x01, 0x01, 0x00, 0x01, 0x01}, A);   // dp report (cmd 0x02)
        n = zb_diag_device_snapshot(A, dv, 16);
        CHECK(n == 1 && dv[0].cluster_id == 0xEF00 && dv[0].f.is_cmd && dv[0].f.cluster_specific && dv[0].f.id == 0x02,
              "device_log_keeps_tuya_data_reports: 0xEF00 command 0x02 is in the device log");
        rec(0x0006, Bytes{0x19, 0x0E, 0x11, 0x00}, A);   // 0x11 is Tuya housekeeping on 0xEF00 only
        CHECK(zb_diag_device_snapshot(A, dv, 16) == 2, "device_log: command 0x11 off 0xEF00 is a real command, logged");

        // device_log_keeps_mfr_reports: a manufacturer-specific Report Attributes on 0xFCC0
        zb_diag_reset();
        rec(0xFCC0, kXiaomi, A);
        n = zb_diag_device_snapshot(A, dv, 16);
        CHECK(n == 1 && dv[0].cluster_id == 0xFCC0 && !dv[0].f.is_cmd && dv[0].f.id == 0xFFF7 && dv[0].f.has_mfr && dv[0].f.mfr == 0x115F,
              "device_log_keeps_mfr_reports: the Xiaomi report on 0xFCC0 is in the device log (attr 0xFFF7, mfr 0x115F)");

        // a frame too short for its header has no command id: it may be a real report, so it is logged (no id) and counted
        zb_diag_reset();
        rec(0x0402, Bytes{0x1C, 0x5F}, A);
        rec(0x0402, Bytes{0x1C, 0x5F, 0x11}, A);
        n = zb_diag_device_snapshot(A, dv, 16);
        CHECK(n == 1 && dv[0].count == 2 && dv[0].f.is_cmd && !dv[0].f.has_id && !dv[0].f.has_mfr,
              "device_log: a frame shorter than its header is logged once, with no id, and counted");
        n = ring_n(ring);
        CHECK(n == 1 && ring[0].attr_or_cmd_id == 0 && ring[0].is_cmd == 1 && ring[0].count == 2,
              "ring: a frame with no id is filed under id 0, cmd");

        // device_log_counts_and_keeps_first_8
        zb_diag_reset();
        for (int i = 0; i < 3; i++) rec(0x0402, kReport, A);
        n = zb_diag_device_snapshot(A, dv, 16);
        CHECK(n == 1 && dv[0].count == 3, "device_log_counts_and_keeps_first_8: one frame 3 times -> one entry, count 3");
        zb_diag_reset();
        for (uint16_t a = 1; a <= 9; a++) rec(0x0402, report_of(a), A);
        n = zb_diag_device_snapshot(A, dv, 16);
        bool in_order = n == ZB_DIAG_DEVICE_MAX;
        for (uint16_t i = 0; in_order && i < n; i++) in_order = dv[i].f.id == i + 1 && dv[i].count == 1;
        CHECK(in_order, "device_log_counts_and_keeps_first_8: 9 distinct reports -> 8 entries, attributes 1-8 in order");
        CHECK(zb_diag_device_snapshot(A, dv, 3) == 3 && dv[2].f.id == 3, "device_log: the snapshot honours max (first seen first)");
        rec(0x0402, report_of(2), A);
        n = zb_diag_device_snapshot(A, dv, 16);
        CHECK(n == 8 && dv[1].count == 2, "device_log: a frame already held still counts once the 8 are full");
        // the same attribute on another cluster, or as a command, or with another mfr code, is another entry
        zb_diag_reset();
        rec(0x0402, report_of(1), A);
        rec(0x0405, report_of(1), A);
        rec(0x0402, Bytes{0x11, 0x01, 0x01}, A);
        rec(0x0402, Bytes{0x1C, 0x5F, 0x11, 0x01, 0x0A, 0x01, 0x00, 0x41}, A);
        rec(0x0402, Bytes{0x1C, 0x60, 0x11, 0x01, 0x0A, 0x01, 0x00, 0x41}, A);
        CHECK(zb_diag_device_snapshot(A, dv, 16) == 5, "device_log: cluster, kind and manufacturer code each make a new entry");
        // count saturates
        zb_diag_reset();
        for (int i = 0; i < 65540; i++) rec(0x0402, kReport, A);
        n = zb_diag_device_snapshot(A, dv, 16);
        CHECK(n == 1 && dv[0].count == 65535, "device_log: count saturates at 65535");

        // unknown_source_ring_only
        zb_diag_reset();
        rec(0x0402, kReport, 0);
        CHECK(ring_n(ring) == 1 && zb_diag_device_snapshot(0, dv, 16) == 0, "unknown_source_ring_only: ieee 0 -> a ring entry, no device log");

        // the pool of blocks: ZAP_MAX_DEVICES devices fit; one more is not logged until a block is freed (the ring still has it)
        zb_diag_reset();
        for (uint32_t i = 1; i <= ZAP_MAX_DEVICES; i++) rec(0x0402, kReport, 0x00124B0100000000ULL + i);
        const uint64_t extra = 0x00124B01FFFFFFFFULL;
        rec(0x0402, kReport, extra);
        CHECK(zb_diag_device_snapshot(extra, dv, 16) == 0 && zb_diag_device_snapshot(0x00124B0100000000ULL + ZAP_MAX_DEVICES, dv, 16) == 1,
              "device_log: with every block taken, a new IEEE is not logged");
        zb_diag_forget(0x00124B0100000000ULL + 5);
        rec(0x0402, kReport, extra);
        CHECK(zb_diag_device_snapshot(extra, dv, 16) == 1, "device_log: a forgotten device frees its block for the next IEEE");

        // zb_diag_reset clears both
        zb_diag_reset();
        CHECK(ring_n(ring) == 0 && zb_diag_device_snapshot(extra, dv, 16) == 0, "zb_diag_reset clears the ring and the device log");
        rec(0x0402, report_of(1), A);
        n = zb_diag_device_snapshot(A, dv, 16);
        CHECK(n == 1, "a recorded frame after the reset is held again");
        zb_diag_reset();
    }

    printf("\n%s (failures=%d)\n", s_failures ? "FAILED" : "OK", s_failures);
    return s_failures ? 1 : 0;
}
