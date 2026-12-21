idf_component_register(SRCS "rr1_nvs.c"
                       INCLUDE_DIRS "include"
                       REQUIRES nvs_flash
                       PRIV_REQUIRES mbedtls rr1_capture)
