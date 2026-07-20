idf_component_register(
    SRCS "app.c" "management_api.c" "modbus_server.c" "ota_server.c" "tester_config.c"
    INCLUDE_DIRS "."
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
        espressif__w5500
        heap
        lwip
        nvs_flash
)
