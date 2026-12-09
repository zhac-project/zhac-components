// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "zap_common.h"
#include <cstddef>
#include <cstdint>

// Build the endpoint probe order for Basic-cluster identity reads.
// Endpoints that advertise the Basic cluster (0x0000) in their in-cluster
// list are probed first, preserving the original endpoint order. Remaining
// endpoints follow in their original order.
uint8_t zigbee_interview_build_basic_probe_order(const ZapDevice& dev,
                                                 uint8_t* out_eps,
                                                 uint8_t out_cap);

// Parse Basic-cluster (0x0000) identity attributes out of a ZCL frame payload
// (either Read Attributes Response, cmd 0x01, or Report Attributes, cmd 0x0A).
// `data` points at the ZCL frame body (past AF_INCOMING_MSG header up to ZCL
// payload, i.e. frame_ctrl..data_end).
//
// Writes NUL-terminated strings to model_out / mfg_out when attr 0x0005
// (modelIdentifier) / 0x0004 (manufacturerName) are present; writes the
// little-endian u16 manufacturerCode to mfg_code_out when attr 0x0001 is
// present. Any of the out-pointers may be NULL (skip). The strings are stored
// as zigbee_copy_text leaves them.
//
// Returns true if at least one identity field was extracted. Tolerates
// partial frames and unknown attribute types (skips them where possible).
bool zigbee_parse_basic_identity(const uint8_t* data, uint8_t data_len,
                                 char* model_out, uint8_t model_cap,
                                 char* mfg_out, uint8_t mfg_cap,
                                 uint16_t* mfg_code_out);

// Basic applicationVersion (0x0001, uint8) from a global, not manufacturer-specific Basic Read Attributes Response or
// report, -1 when it is not there, the read failed, or the frame is another kind. Definition matching uses it (z2m fingerprint applicationVersion; W6-B2 H6).
int zigbee_parse_app_version(const uint8_t* data, uint8_t data_len);

// Copy text a device sent (a ZCL string, a decoded string value) into a C
// string the hub can put in any JSON it writes: each control byte (< 0x20,
// 0x7F) and each byte of an invalid UTF-8 sequence becomes '?', a NUL ends
// the text, and a cut at `cap` never splits a character (review 2026-10-24
// ZR-03). `dst` may be `src` (in place). Returns the length written.
size_t zigbee_copy_text(char* dst, size_t cap, const uint8_t* src, size_t len);

// Copy a modelIdentifier (Basic 0x0005). One that starts with a NUL byte and
// has text after it (z2m's NUL-stripped form would be empty: EcoSmart's 32-byte
// ids, which z2m matches whole) is kept whole as herdsman decodes it (UTF-8,
// each invalid sequence as one U+FFFD): each control character, NUL included,
// becomes '?', each U+FFFD '~'; the definitions list z2m's ids in that form.
// So is an id of NUL bytes only (Trust ZYCT-202's 17 NULs: "?????????????????").
// Any other id: zigbee_copy_text. Returns the length written.
size_t zigbee_copy_model_id(char* dst, size_t cap, const uint8_t* src, size_t len);
