idf_component_register(SRCS "knob_ha.c"
                       INCLUDE_DIRS "."
                       REQUIRES knob_logic
                       PRIV_REQUIRES tcp_transport mbedtls esp_timer freertos log heap)
