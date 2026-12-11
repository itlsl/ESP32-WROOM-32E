idf_component_register(SRCS "agent.c"
                       "tools.c"
                       INCLUDE_DIRS "include"
                       REQUIRES llm task zone_ctrl scheduler sht4x wifi_prov aliyun_mqtt
                                freertos esp_timer cjson)
