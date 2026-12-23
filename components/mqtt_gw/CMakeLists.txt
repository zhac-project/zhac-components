# SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
idf_component_register(
    SRCS "mqtt_gw.cpp" "mqtt_gw_cfg.cpp"
    INCLUDE_DIRS "include"
    # `metrics` carries METRIC_MQTT_DROPPED_MSGS (F-07).
    # `zap_tls` judges an mqtts:// broker (CA bundle, dates, the pin: review HS-11, HS-13).
    REQUIRES mqtt freertos zap_common metrics nvs_flash arduinojson zap_tls
)
