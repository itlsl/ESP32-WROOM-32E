idf_component_register(SRCS "llm.c"
                       "llm_body.c"
                       "llm_sse.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_http_client esp-tls mbedtls cjson nvs_flash esp_timer freertos
                       EMBED_FILES "certs/minimax_ca.pem" "certs/deepseek_ca.pem"
                                  "certs/wotrus_dv_ca.pem" "certs/digicert_rapidssl_ca.pem"
                                  "certs/globalsign_gcc_r46_ca.pem")
