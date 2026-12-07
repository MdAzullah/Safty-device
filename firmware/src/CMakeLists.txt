idf_component_register(
    SRCS "location_engine.c" "wifi_locator.c" "net_locator.c" "battery.c" "geofence.c" "buzzer.c" "main.c" "a9g_module.c" "device_state.c" "cloud_sync.c"
    INCLUDE_DIRS "." "../include"
    REQUIRES driver esp_driver_gpio esp_driver_ledc esp_driver_uart esp_timer freertos log esp_common esp_system esp_hw_support esp_wifi esp_event nvs_flash esp_http_client esp_netif esp-tls mbedtls
)
