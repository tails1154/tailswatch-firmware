idf_component_register(SRCS "svc_crypto.c"
                       INCLUDE_DIRS "include"
                       REQUIRES svc_wifi svc_worker esp_http_client json esp-tls nvs_flash esp_timer)
