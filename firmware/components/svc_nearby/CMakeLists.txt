idf_component_register(SRCS "svc_nearby.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_event json svc_wifi svc_storage sys_core s3w_crypto)
