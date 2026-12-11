idf_component_register(SRCS "web_server.c"
                    "web_server_auth.c"
                    INCLUDE_DIRS "include"
                    REQUIRES esp_http_server esp_netif wifi_prov aliyun_mqtt
                             aliyun_thing factory_reset zone_ctrl scheduler
                             nvs_flash mbedtls sht4x device_id app_update
                             llm agent task cjson)
