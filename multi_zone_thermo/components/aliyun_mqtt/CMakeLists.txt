idf_component_register(SRCS "aliyun_mqtt.c"
                       INCLUDE_DIRS "include"
                       REQUIRES mqtt mbedtls nvs_flash esp-tls)
