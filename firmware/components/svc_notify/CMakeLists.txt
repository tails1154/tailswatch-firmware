idf_component_register(SRCS "svc_notify.c"
                       INCLUDE_DIRS "include"
                       REQUIRES bsp_s3w esp_driver_gpio esp_http_client json sys_core
                                svc_power svc_settings svc_wifi ui_framework mbedtls)
