idf_component_register(
    SRCS "failsafe_ota.c"
    INCLUDE_DIRS "."
    REQUIRES freertos esp_wifi esp_event esp_netif nvs_flash esp_http_client
    PRIV_REQUIRES esp_app_format app_update esp_driver_gpio
)