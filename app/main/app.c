#include <stdio.h>
#include "driver/gpio.h"
#include "driver/spi_common.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_eth_driver.h"
#include "esp_eth_mac.h"
#include "esp_eth_phy.h"
#include "freertos/FreeRTOS.h" // IWYU pragma: keep; required before task.h
#include "freertos/task.h"
#include "hal/spi_types.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_eth_mac_w5500.h"
#include "esp_eth_phy_w5500.h"
#include "esp_eth.h"

// Wired ethernet controller chip GPIO
#define W5500_MOSI_GPIO 11
#define W5500_MISO_GPIO 12
#define W5500_SCLK_GPIO 13
#define W5500_CS_GPIO   14
#define W5500_INT_GPIO  10 // It Signals: received data
#define W5500_RESET_GPIO 9 // Resets the W5500

static const char *NVS_TAG = "nvs_sys";
static const char *NVS_NAMESPACE = "storage";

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

static void init_w500_ethernet(void) {

    // Initializing SPI bus
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &w5500_bus_config, SPI_DMA_CH_AUTO));

    // Initializing hardware interruption service (receive events from pins)
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE ) { // ESP_ERR_INVALID_STATE says that maybe was initialized already
        ESP_ERROR_CHECK(err);
    }

    // Creating default 25500 configuration using macro that becomes the structure at compile time
    eth_w5500_config_t w5500_config = ETH_W5500_DEFAULT_CONFIG(SPI2_HOST, &w5500_interface_conf);

    // Defining pin of interruption
    w5500_config.base.int_gpio_num = W5500_INT_GPIO;

    // Initialyzing MAC and PHY components
    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.reset_gpio_num = W5500_RESET_GPIO; // overriding project specific values

    esp_eth_mac_t *esp_eth_mac = esp_eth_mac_new_w5500(&w5500_config, &mac_config);
    esp_eth_phy_t *esp_eth_phy = esp_eth_phy_new_w5500(&phy_config);

    esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(esp_eth_mac, esp_eth_phy);
    esp_eth_handle_t *eth_handle = NULL;
    err = esp_eth_driver_install(&eth_config, eth_handle);


}

void init_nvs(void){

    // Initialize NVS
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // NVS partition was truncated and needs to be erased
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    // Open NVS handle (accessing the namespace)
    ESP_LOGI(NVS_TAG, "\nOpening Non-Volatile Storage (NVS) %s handle...", NVS_NAMESPACE);
}


void app_main(void)
{

    init_nvs();

    while (1) {
        printf("Hello World\n");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

}
