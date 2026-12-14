# SPDX-License-Identifier: MIT
idf_component_register(
    SRCS "main.c"
    PRIV_REQUIRES lsl_outlet esp_wifi esp_netif esp_event nvs_flash
)
