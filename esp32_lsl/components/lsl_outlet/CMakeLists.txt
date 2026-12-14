# SPDX-License-Identifier: MIT
idf_component_register(
    SRCS "lsl_outlet.c" "lsl_proto.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_timer lwip
)
