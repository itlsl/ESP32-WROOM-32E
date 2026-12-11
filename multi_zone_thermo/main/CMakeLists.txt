idf_component_register(SRCS "multi_zone_thermo.c"
                    INCLUDE_DIRS "."
                    REQUIRES esp_driver_i2c u8g2 esp_http_client
                             wifi_prov web_server aliyun_mqtt aliyun_thing
                             temp_sensors zone_ctrl scheduler sht4x device_id
                             llm agent task
                             app_update)
