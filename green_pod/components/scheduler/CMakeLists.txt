idf_component_register(SRCS "scheduler.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_netif nvs_flash zone_ctrl)
