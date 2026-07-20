# Compile the application entry point and separated runtime responsibilities.
idf_component_register(
    SRCS "app.c" "board_identity.c" "management_api.c" "modbus_server.c"
         "network_config.c" "onboard_led.c" "ota_server.c" "tester_config.c"
    INCLUDE_DIRS "."
    # ESP-IDF 6 uses explicit component dependencies to expose public headers.
    REQUIRES
        app_update
        cjson
        esp_app_format
        esp_driver_gpio
        esp_driver_spi
        esp_eth
        esp_event
        esp_http_server
        esp_netif
        esp_partition
        esp_system
        esp_timer
        espressif__led_strip
        espressif__w5500
        heap
        lwip
        nvs_flash
)
