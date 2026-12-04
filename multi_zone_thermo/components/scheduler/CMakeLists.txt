idf_component_register(SRCS "scheduler.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_netif esp_timer nvs_flash zone_ctrl)
