idf_component_register(SRCS "bemfa_timer.c"
                       INCLUDE_DIRS "include"
                       REQUIRES scheduler esp_http_client mbedtls cjson)
