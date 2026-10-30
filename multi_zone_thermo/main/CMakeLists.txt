idf_component_register(SRCS "multi_zone_thermo.c"
                    INCLUDE_DIRS "."
                    REQUIRES esp_driver_i2c u8g2 esp_http_client
                             wifi_prov web_server bemfa_mqtt bemfa_timer temp_sensors zone_ctrl scheduler)
