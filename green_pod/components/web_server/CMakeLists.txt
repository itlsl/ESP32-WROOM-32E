idf_component_register(SRCS "web_server.c"
                    "web_server_auth.c"
                    INCLUDE_DIRS "include"
                    REQUIRES esp_http_server esp_netif wifi_prov
                             tcp_client factory_reset zone_ctrl scheduler
                             nvs_flash mbedtls)
