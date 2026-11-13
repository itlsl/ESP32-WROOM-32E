idf_component_register(SRCS "green_pod.c"
                    INCLUDE_DIRS "."
                    REQUIRES esp_driver_i2c u8g2 esp_http_client
                             wifi_prov web_server tcp_thing
                             temp_sensors zone_ctrl scheduler)
