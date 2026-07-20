/*
 * Application entry point and W5500 Ethernet bring-up.
 *
 * Startup order matters:
 *   1. NVS is initialized so identity, network, and tester state can load.
 *   2. The identity, network, and LED modules initialize before any server.
 *   3. ESP networking/event infrastructure is created.
 *   4. The Modbus tasks start, but wait for a usable Ethernet address.
 *   5. Saved DHCP/static mode is applied before W5500 Ethernet starts.
 *   6. Address/link events enable Modbus and HTTP management/OTA.
 *
 * The final loop deliberately remains independent and prints "Hello World"
 * once per second. It is a simple serial heartbeat proving that networking,
 * management requests, and listener rebinds do not block app_main.
 */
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
#include "board_identity.h"
#include "modbus_server.h"
#include "network_config.h"
#include "onboard_led.h"
#include "ota_server.h"

/* Waveshare ESP32-S3-ETH revision-specific W5500 wiring. */
#define W5500_MOSI_GPIO 11
#define W5500_MISO_GPIO 12
#define W5500_SCLK_GPIO 13
#define W5500_CS_GPIO   14
#define W5500_INT_GPIO  10 // It Signals: received data
#define W5500_RESET_GPIO 9 // Resets the W5500

static const char *NVS_TAG = "nvs_sys";
static const char *ETH_TAG = "eth_sys";

/* Ethernet MAC derived from the ESP32's factory-programmed base address. */
static uint8_t mac_add[6];
static esp_netif_t *eth_netif;

/* SPI bus pins and transfer size shared with the W5500 MAC driver. */
spi_bus_config_t w5500_bus_config = {
    .mosi_io_num = W5500_MOSI_GPIO,
    .miso_io_num = W5500_MISO_GPIO,
    .sclk_io_num = W5500_SCLK_GPIO,
    .quadwp_io_num = -1, /* Quad-SPI pins are unused by the W5500. */
    .quadhd_io_num = -1,
    .max_transfer_sz = 2048,
};

/* W5500 SPI protocol framing and chip-select configuration. */
spi_device_interface_config_t w5500_interface_conf = {
   .command_bits = 16,
   .address_bits = 8 ,
   .mode = 0,
   .clock_speed_hz = 20 * 1000 * 1000,
   .spics_io_num = W5500_CS_GPIO,
   .queue_size = 16,
};

/* Kept for the lifetime of the application after driver installation. */
esp_eth_handle_t eth_handle = NULL;

/*
 * Create the SPI bus, W5500 MAC/PHY objects, and installed Ethernet driver.
 *
 * Ownership is transferred step by step. Each failure path releases only the
 * resources acquired so far, and out_handle stays NULL unless installation
 * succeeds. The caller later starts the installed driver with esp_eth_start.
 */
static esp_err_t w5500_driver_init(esp_eth_handle_t *out_handle) {
    /* A required output pointer prevents silently leaking the driver handle. */
    if (out_handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;

    /* SPI2 is dedicated to the onboard W5500 in this application. */
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &w5500_bus_config, SPI_DMA_CH_AUTO);

    if (err != ESP_OK) {
        return err;
    }

    /* The W5500 INT GPIO needs the shared GPIO ISR service. */
    err = gpio_install_isr_service(0);
    /* INVALID_STATE means another component already installed the service. */
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE ) {
        spi_bus_free(SPI2_HOST);
        return err;
    }

    /* Start with the component defaults, then apply board-specific pins. */
    eth_w5500_config_t w5500_config = ETH_W5500_DEFAULT_CONFIG(SPI2_HOST, &w5500_interface_conf);

    /* The MAC driver waits on this GPIO when the W5500 receives data. */
    w5500_config.base.int_gpio_num = W5500_INT_GPIO;

    /* MAC controls SPI/Ethernet frames; PHY controls link/reset behavior. */
    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.reset_gpio_num = W5500_RESET_GPIO;

    /* These constructors allocate driver-owned MAC and PHY objects. */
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
        /* Install failed before ownership transfer completed. */
        esp_eth_phy -> del(esp_eth_phy);
        esp_eth_mac -> del(esp_eth_mac);
        spi_bus_free(SPI2_HOST);
        return err;
    }

    /* Use the ESP32's Ethernet MAC identity rather than a hard-coded address. */
    err = esp_read_mac(mac_add, ESP_MAC_ETH);

    if (err != ESP_OK) {
        /* The installed driver is now responsible for deleting MAC and PHY. */
        esp_eth_driver_uninstall(*out_handle);
        *out_handle = NULL;
        spi_bus_free(SPI2_HOST);
        return err;
    }

    /* Program that identity into the W5500 driver before starting Ethernet. */
    err = esp_eth_ioctl(*out_handle, ETH_CMD_S_MAC_ADDR, mac_add);

    if (err != ESP_OK){
        /* Driver uninstall releases its MAC/PHY objects on this failure path. */
        esp_eth_driver_uninstall(*out_handle);
        *out_handle = NULL;
        spi_bus_free(SPI2_HOST);
        return err;
    }

    /* Log the address used on the wire for board identification/debugging. */
    ESP_LOGI(ETH_TAG, "obtained MAC add: " MACSTR, MAC2STR(mac_add));

    return ESP_OK;
}

/* Enable address-dependent services after DHCP acquisition or static link-up. */
static void network_became_ready(const esp_netif_ip_info_t *ip_info)
{
    ESP_LOGI(ETH_TAG, "IP: " IPSTR, IP2STR(&ip_info->ip));
    ESP_LOGI(ETH_TAG, "Gateway: " IPSTR, IP2STR(&ip_info->gw));
    ESP_LOGI(ETH_TAG, "Netmask: " IPSTR, IP2STR(&ip_info->netmask));
    modbus_server_set_network_ready(true);

    esp_err_t err = ota_server_start();
    if (err != ESP_OK) {
        ESP_LOGE(ETH_TAG, "Could not start OTA server: %s", esp_err_to_name(err));
    }
}

/* Ethernet link state is the readiness lifecycle for preconfigured static IP. */
void eth_event_handler(void *handler_arg, esp_event_base_t base, int32_t event_id, void *event_data) {
    switch (event_id) {

        case ETHERNET_EVENT_START:
            ESP_LOGI(ETH_TAG, "ethernet initialized");
            break;

        case ETHERNET_EVENT_CONNECTED:
            ESP_LOGI(ETH_TAG, "ethernet connected");
            if (network_config_mode() == NETWORK_MODE_STATIC) {
                esp_netif_ip_info_t ipv4;
                esp_ip4_addr_t dns;
                esp_err_t err = network_config_get_runtime(&ipv4, &dns);
                if (err == ESP_OK) {
                    network_became_ready(&ipv4);
                } else {
                    ESP_LOGE(ETH_TAG, "Could not read static IPv4 state: %s",
                             esp_err_to_name(err));
                }
            }
            break;

        case ETHERNET_EVENT_DISCONNECTED:
            ESP_LOGI(ETH_TAG, "ethernet disconnected");
            modbus_server_set_network_ready(false);
            break;

        case ETHERNET_EVENT_STOP:
            ESP_LOGI(ETH_TAG, "ethernet stopped");
            modbus_server_set_network_ready(false);
            break;
    }
}

/*
 * DHCP success means the board is actually addressable. Static mode instead
 * becomes ready from ETHERNET_EVENT_CONNECTED after its address is configured.
 */
void dhcp_event_handler(void *handler_arg, esp_event_base_t base, int32_t event_id, void *event_data){
    if (network_config_mode() != NETWORK_MODE_DHCP) {
        return;
    }
    /* ESP-IDF supplies the acquired address, gateway, and netmask here. */
    ip_event_got_ip_t *casted_event_data = event_data;
    network_became_ready(&casted_event_data->ip_info);
}

/* Stop accepting/serving Modbus traffic as soon as an address is lost. */
void lost_ip_event_handler(void *handler_arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    ESP_LOGI(ETH_TAG, "Ethernet address lost");
    modbus_server_set_network_ready(false);
}

/*
 * Attach the installed Ethernet driver to an ESP network interface.
 * The glue translates Ethernet driver events/packets into esp-netif/lwIP.
 */
static esp_err_t create_eth_netif(esp_eth_handle_t out_handle,
                                  esp_netif_t **out_netif){
    if (out_netif == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_netif = NULL;
    /* Default Ethernet netif enables a DHCP client. */
    esp_netif_config_t netif_config = ESP_NETIF_DEFAULT_ETH();

    /* The netif owns IP configuration and the lwIP-facing interface. */
    esp_netif_t *netif = esp_netif_new(&netif_config);
    if (netif == NULL) {
        return ESP_ERR_NO_MEM;
    }

    /* Glue binds this particular driver handle to the new netif. */
    esp_eth_netif_glue_handle_t glue_handle_eth_netif = esp_eth_new_netif_glue(out_handle);
    if (glue_handle_eth_netif == NULL) {
        esp_netif_destroy(netif);
        return ESP_ERR_NO_MEM;
    }

    /* Attachment transfers packets and lifecycle events between both sides. */
    esp_err_t err = esp_netif_attach(netif, glue_handle_eth_netif);

    if (err != ESP_OK){
        /* Attachment failed, so neither allocation has a long-term owner. */
        esp_eth_del_netif_glue(glue_handle_eth_netif);
        esp_netif_destroy(netif);
        return err;
    }

    *out_netif = netif;
    return ESP_OK;
}

/*
 * Initialize NVS, recovering from the two ESP-IDF conditions that require an
 * erase. Erasing here is limited to an unusable/incompatible NVS partition;
 * normal boots preserve the tester configuration and explicit held value.
 */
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
    /* Fail fast on boot-critical initialization errors. */
    ESP_ERROR_CHECK(init_nvs());
    ESP_ERROR_CHECK(board_identity_init());
    ESP_ERROR_CHECK(network_config_init());
    ESP_ERROR_CHECK(onboard_led_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(modbus_server_start());
    ESP_ERROR_CHECK(w5500_driver_init(&eth_handle));
    ESP_ERROR_CHECK(create_eth_netif(eth_handle, &eth_netif));
    /* Register callbacks before starting Ethernet so no event is missed. */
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
    /* Static mode stops DHCP and sets IPv4/DNS before driver link startup. */
    ESP_ERROR_CHECK(network_config_apply(eth_netif));
    /* Starting the driver begins link negotiation and, in DHCP mode, leasing. */
    ESP_ERROR_CHECK(esp_eth_start(eth_handle));

    /* Independent serial heartbeat retained from the learning baseline. */
    while (1) {
        printf("Hello World\n");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

}
