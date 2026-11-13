idf_component_register(SRCS "factory_reset.c"
                    INCLUDE_DIRS "include"
                    REQUIRES esp_driver_gpio esp_wifi esp_timer
                             nvs_flash wifi_prov)
