idf_component_register(SRCS "aliyun_thing.c"
                       INCLUDE_DIRS "include"
                       REQUIRES aliyun_mqtt zone_ctrl scheduler cjson)
