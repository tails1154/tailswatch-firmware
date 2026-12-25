idf_component_register(
    SRCS "main.c" "download_play.c"
    INCLUDE_DIRS "." "../../components/bsp_s3w/include"
    PRIV_REQUIRES esp_wifi esp_event esp_netif esp_timer nvs_flash fatfs sdmmc app_update)
