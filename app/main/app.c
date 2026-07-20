#include <stdint.h>
#include <stdio.h>
#include "driver/gpio.h"
#include "driver/spi_common.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_eth_com.h"
#include "esp_eth_driver.h"
#include "esp_eth_mac.h"
#include "esp_eth_netif_glue.h"
#include "esp_eth_phy.h"
#include "esp_event_base.h"
#include "esp_netif_ip_addr.h"
#include "esp_netif_types.h"
#include "freertos/FreeRTOS.h" // IWYU pragma: keep; required before task.h
#include "freertos/task.h"
#include "hal/spi_types.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_eth_mac_w5500.h"
#include "esp_eth_phy_w5500.h"
#include "esp_mac.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "modbus_client.h"
#include "ota_server.h"

// Wired ethernet controller chip GPIO
#define W5500_MOSI_GPIO 11
#define W5500_MISO_GPIO 12
#define W5500_SCLK_GPIO 13
#define W5500_CS_GPIO   14
#define W5500_INT_GPIO  10 // It Signals: received data
#define W5500_RESET_GPIO 9 // Resets the W5500

static const char *NVS_TAG = "nvs_sys";
static const char *ETH_TAG = "eth_sys";

static uint8_t mac_add[6]; // Variable to store the mac address

spi_bus_config_t w5500_bus_config = {
    .mosi_io_num = W5500_MOSI_GPIO,
    .miso_io_num = W5500_MISO_GPIO,
    .sclk_io_num = W5500_SCLK_GPIO,
    .quadwp_io_num = -1, // unused
    .quadhd_io_num = -1,
    .max_transfer_sz = 2048,
};

spi_device_interface_config_t w5500_interface_conf = {
   .command_bits = 16,
   .address_bits = 8 ,
   .mode = 0,
   .clock_speed_hz = 20 * 1000 * 1000,
   .spics_io_num = W5500_CS_GPIO,
   .queue_size = 16,
};

esp_eth_handle_t eth_handle = NULL;

static esp_err_t w5500_driver_init(esp_eth_handle_t *out_handle) {

    // Checking the handle is valid
    if (out_handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;

    // Initializing SPI bus
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &w5500_bus_config, SPI_DMA_CH_AUTO);

    if (err != ESP_OK) {
        return err;
    }

    // Initializing hardware interruption service (receive events from pins)
    err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE ) { // ESP_ERR_INVALID_STATE says that maybe was initialized already
        spi_bus_free(SPI2_HOST);
        return err;
    }

    // Creating default 25500 configuration using macro that becomes the structure at compile time
    eth_w5500_config_t w5500_config = ETH_W5500_DEFAULT_CONFIG(SPI2_HOST, &w5500_interface_conf);

    // Defining pin of interruption
    w5500_config.base.int_gpio_num = W5500_INT_GPIO;

    // Initialyzing MAC and PHY configs
    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.reset_gpio_num = W5500_RESET_GPIO; // overriding project specific values

    // Initialyzing MAC and PHY "objects"
    esp_eth_mac_t *esp_eth_mac = esp_eth_mac_new_w5500(&w5500_config, &mac_config);

    if (esp_eth_mac == NULL) {
        spi_bus_free(SPI2_HOST);
        return ESP_ERR_NO_MEM;
    }

    esp_eth_phy_t *esp_eth_phy = esp_eth_phy_new_w5500(&phy_config);

    if (esp_eth_phy == NULL) {
        esp_eth_mac -> del(esp_eth_mac);
        spi_bus_free(SPI2_HOST);
        return ESP_ERR_NO_MEM;
    }

    esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(esp_eth_mac, esp_eth_phy);
    err = esp_eth_driver_install(&eth_config, out_handle);
    if (err != ESP_OK) {
        // Free resources to avoid leaks
        esp_eth_phy -> del(esp_eth_phy);
        esp_eth_mac -> del(esp_eth_mac);
        spi_bus_free(SPI2_HOST);
        return err;
    }

    // Obtaining mac address from the chip
    err = esp_read_mac(mac_add, ESP_MAC_ETH);

    if (err != ESP_OK) {
        // Resource cleanup after fail
        esp_eth_driver_uninstall(*out_handle);
        *out_handle = NULL;
        spi_bus_free(SPI2_HOST);
        return err;
    }

    // Applying address to the installed driver
    err = esp_eth_ioctl(*out_handle, ETH_CMD_S_MAC_ADDR, mac_add);

    if (err != ESP_OK){
        // Free resources
        esp_eth_driver_uninstall(*out_handle);
        *out_handle = NULL;
        spi_bus_free(SPI2_HOST);
        return err;
    }

    // Display obtained MAC ADRESS
    ESP_LOGI(ETH_TAG, "obtained MAC add: " MACSTR, MAC2STR(mac_add));

    return ESP_OK;
}

//
void eth_event_handler(void *handler_arg, esp_event_base_t base, int32_t event_id, void *event_data) {
    switch (event_id) {

        case ETHERNET_EVENT_START:
            ESP_LOGI(ETH_TAG, "ethernet initialized");
            break;

        case ETHERNET_EVENT_CONNECTED:
            ESP_LOGI(ETH_TAG, "ethernet connected");
            break;

        case ETHERNET_EVENT_DISCONNECTED:
            ESP_LOGI(ETH_TAG, "ethernet disconnected");
            modbus_client_set_network_ready(false);
            break;

        case ETHERNET_EVENT_STOP:
            ESP_LOGI(ETH_TAG, "ethernet stopped");
            modbus_client_set_network_ready(false);
            break;
    }
}

void dhcp_event_handler(void *handler_arg, esp_event_base_t base, int32_t event_id, void *event_data){
    // Casting event data
    ip_event_got_ip_t *casted_event_data = event_data;

    // Login values out
    ESP_LOGI(ETH_TAG, "IP: " IPSTR, IP2STR(&casted_event_data->ip_info.ip));
    ESP_LOGI(ETH_TAG, "Gateway: " IPSTR, IP2STR(&casted_event_data->ip_info.gw));
    ESP_LOGI(ETH_TAG, "Netmask: " IPSTR, IP2STR(&casted_event_data->ip_info.netmask));

    modbus_client_set_network_ready(true);

    esp_err_t err = ota_server_start();
    if (err != ESP_OK) {
        ESP_LOGE(ETH_TAG, "Could not start OTA server: %s", esp_err_to_name(err));
    }
}

void lost_ip_event_handler(void *handler_arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    ESP_LOGI(ETH_TAG, "DHCP address lost");
    modbus_client_set_network_ready(false);
}

static esp_err_t create_eth_netif(esp_eth_handle_t out_handle){

    // Create eth interface config
    esp_netif_config_t netif_config = ESP_NETIF_DEFAULT_ETH();

    // Create eth interface instance
    esp_netif_t *netif = esp_netif_new(&netif_config);
    if (netif == NULL) {
        return ESP_ERR_NO_MEM;
    }

    // Create glue handle
    esp_eth_netif_glue_handle_t glue_handle_eth_netif = esp_eth_new_netif_glue(out_handle);
    if (glue_handle_eth_netif == NULL) {
        esp_netif_destroy(netif);
        return ESP_ERR_NO_MEM;
    }

    // Apply glue
    esp_err_t err = esp_netif_attach(netif, glue_handle_eth_netif);

    if (err != ESP_OK){
        // Resource cleanup
        esp_eth_del_netif_glue(glue_handle_eth_netif);
        esp_netif_destroy(netif);
        return err;
    }

    return ESP_OK;
}

static esp_err_t init_nvs(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        err = nvs_flash_erase();
        if (err != ESP_OK) {
            return err;
        }

        err = nvs_flash_init();
    }

    if (err != ESP_OK) {
        return err;
    }

    ESP_LOGI(NVS_TAG, "NVS initialized");
    return ESP_OK;
}


void app_main(void)
{

    ESP_ERROR_CHECK(init_nvs());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(modbus_client_start());
    ESP_ERROR_CHECK(w5500_driver_init(&eth_handle));
    ESP_ERROR_CHECK(create_eth_netif(eth_handle));
    // Registering event handlers
    ESP_ERROR_CHECK(esp_event_handler_register(
        ETH_EVENT,
        ESP_EVENT_ANY_ID,
        eth_event_handler,
        NULL)
    );
    ESP_ERROR_CHECK(esp_event_handler_register(
        IP_EVENT,
        IP_EVENT_ETH_GOT_IP,
        dhcp_event_handler,
        NULL)
    );
    ESP_ERROR_CHECK(esp_event_handler_register(
        IP_EVENT,
        IP_EVENT_ETH_LOST_IP,
        lost_ip_event_handler,
        NULL)
    );
    // Ethernet
    ESP_ERROR_CHECK(esp_eth_start(eth_handle));

    while (1) {
        printf("Hello World\n");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

}
