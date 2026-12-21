idf_component_register(SRCS "rr1_wifi.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_wifi
                       PRIV_REQUIRES network_provisioning nvs_flash esp_netif
                                     esp_event esp_driver_gpio
                                     rr1_blink rr1_capture)
