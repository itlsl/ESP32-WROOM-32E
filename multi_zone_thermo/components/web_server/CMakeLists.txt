idf_component_register(SRCS "web_server.c"
                    INCLUDE_DIRS "include"
                    REQUIRES esp_http_server esp_netif wifi_prov bemfa_mqtt zone_ctrl scheduler bemfa_timer)
