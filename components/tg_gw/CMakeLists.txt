# SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
# components/tg_gw: the hub posts to api.telegram.org itself.
idf_component_register(
    SRCS         "tg_gw_local.cpp" "tg_gw_body.cpp"
    INCLUDE_DIRS "include"
    REQUIRES     zap_common esp_http_client nvs_flash mbedtls zap_tls
)
