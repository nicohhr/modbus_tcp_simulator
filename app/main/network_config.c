/* Persistent DHCP/static IPv4 configuration kept separate from tester state. */
#include "network_config.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "lwip/def.h"
#include "nvs.h"

#define NETWORK_NVS_NAMESPACE "network"
#define NETWORK_NVS_CONFIG_KEY "config"

static const char *TAG = "network_config";
static network_config_t current_config;
static esp_netif_t *ethernet_netif;
static network_mode_t active_mode = NETWORK_MODE_DHCP;

static void set_error(char *error, size_t size, const char *message)
{
    if (error != NULL && size > 0) {
        snprintf(error, size, "%s", message);
    }
}

static void set_defaults(network_config_t *config)
{
    memset(config, 0, sizeof(*config));
    config->schema_version = NETWORK_CONFIG_SCHEMA_VERSION;
    config->mode = NETWORK_MODE_DHCP;
}

/* Reject addresses that can never identify a normal IPv4 unicast endpoint. */
static bool safe_unicast(esp_ip4_addr_t address)
{
    uint32_t host = lwip_ntohl(address.addr);
    uint8_t first = (uint8_t)(host >> 24);
    return host != UINT32_MAX && first != 0 && first != 127 && first < 224;
}

bool network_config_validate(const network_config_t *config,
                             char *error, size_t error_size)
{
    if (config == NULL) {
        set_error(error, error_size, "network configuration is required");
        return false;
    }
    if (config->schema_version != NETWORK_CONFIG_SCHEMA_VERSION) {
        set_error(error, error_size, "network schema version is invalid");
        return false;
    }
    if (config->mode == NETWORK_MODE_DHCP) {
        return true;
    }
    if (config->mode != NETWORK_MODE_STATIC) {
        set_error(error, error_size, "mode must be dhcp or static");
        return false;
    }

    uint32_t address = lwip_ntohl(config->ipv4.ip.addr);
    uint32_t gateway = lwip_ntohl(config->ipv4.gw.addr);
    uint32_t mask = lwip_ntohl(config->ipv4.netmask.addr);
    uint32_t inverse_mask = ~mask;
    if (!safe_unicast(config->ipv4.ip)) {
        set_error(error, error_size, "ipv4.address must be a usable unicast address");
        return false;
    }
    /* /1 through /30 are contiguous and leave usable host addresses. */
    if (mask == 0 || inverse_mask < 3 ||
        (inverse_mask & (inverse_mask + 1U)) != 0) {
        set_error(error, error_size,
                  "ipv4.netmask must be contiguous with a prefix length from 1 to 30");
        return false;
    }

    uint32_t network = address & mask;
    uint32_t broadcast = network | inverse_mask;
    if (address == network || address == broadcast) {
        set_error(error, error_size,
                  "ipv4.address cannot be the subnet network or broadcast address");
        return false;
    }
    if (!safe_unicast(config->ipv4.gw)) {
        set_error(error, error_size, "ipv4.gateway must be a usable unicast address");
        return false;
    }
    if ((gateway & mask) != network) {
        set_error(error, error_size, "ipv4.gateway must be in the address subnet");
        return false;
    }
    if (gateway == network || gateway == broadcast || gateway == address) {
        set_error(error, error_size,
                  "ipv4.gateway must be a distinct usable host in the address subnet");
        return false;
    }
    if (!safe_unicast(config->dns)) {
        set_error(error, error_size, "dns must be a usable unicast IPv4 address");
        return false;
    }
    return true;
}

esp_err_t network_config_init(void)
{
    set_defaults(&current_config);
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NETWORK_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    network_config_t stored;
    size_t size = 0;
    err = nvs_get_blob(handle, NETWORK_NVS_CONFIG_KEY, NULL, &size);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        nvs_close(handle);
        return ESP_OK;
    }
    if (err != ESP_OK) {
        nvs_close(handle);
        return err;
    }
    if (size != sizeof(stored)) {
        nvs_close(handle);
        ESP_LOGW(TAG, "ignoring network configuration with unexpected size");
        return ESP_OK;
    }
    err = nvs_get_blob(handle, NETWORK_NVS_CONFIG_KEY, &stored, &size);
    nvs_close(handle);
    if (err != ESP_OK) {
        return err;
    }

    char validation_error[160];
    if (size == sizeof(stored) &&
        network_config_validate(&stored, validation_error, sizeof(validation_error))) {
        current_config = stored;
    } else {
        ESP_LOGW(TAG, "ignoring invalid saved network configuration");
    }
    return ESP_OK;
}

esp_err_t network_config_save(const network_config_t *config)
{
    char validation_error[160];
    if (!network_config_validate(config, validation_error, sizeof(validation_error))) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NETWORK_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, NETWORK_NVS_CONFIG_KEY, config, sizeof(*config));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err == ESP_OK) {
        current_config = *config;
    }
    return err;
}

esp_err_t network_config_apply(esp_netif_t *netif)
{
    if (netif == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    ethernet_netif = netif;
    active_mode = current_config.mode;
    if (current_config.mode == NETWORK_MODE_DHCP) {
        ESP_LOGI(TAG, "using DHCP IPv4 mode");
        return ESP_OK;
    }

    esp_err_t err = esp_netif_dhcpc_stop(netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        return err;
    }
    err = esp_netif_set_ip_info(netif, &current_config.ipv4);
    if (err != ESP_OK) {
        return err;
    }
    esp_netif_dns_info_t dns = {0};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4 = current_config.dns;
    err = esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "using static IPv4 mode");
    }
    return err;
}

esp_err_t network_config_get_runtime(esp_netif_ip_info_t *ipv4,
                                     esp_ip4_addr_t *dns_address)
{
    if (ethernet_netif == NULL || ipv4 == NULL || dns_address == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = esp_netif_get_ip_info(ethernet_netif, ipv4);
    if (err != ESP_OK) {
        return err;
    }
    esp_netif_dns_info_t dns = {0};
    err = esp_netif_get_dns_info(ethernet_netif, ESP_NETIF_DNS_MAIN, &dns);
    if (err != ESP_OK) {
        return err;
    }
    if (dns.ip.type != ESP_IPADDR_TYPE_V4) {
        return ESP_ERR_INVALID_STATE;
    }
    *dns_address = dns.ip.u_addr.ip4;
    return ESP_OK;
}

network_mode_t network_config_mode(void)
{
    return active_mode;
}
