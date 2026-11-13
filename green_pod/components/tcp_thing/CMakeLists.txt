idf_component_register(SRCS "tcp_thing.c"
                       INCLUDE_DIRS "include"
                       REQUIRES tcp_client zone_ctrl scheduler cjson)
