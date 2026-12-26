idf_component_register(SRCS "svc_weather.c"
                       INCLUDE_DIRS "include"
                       REQUIRES svc_link proto svc_wifi svc_settings svc_worker sys_core
                                esp_http_client json esp-tls nvs_flash esp_timer)
