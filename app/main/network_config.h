#pragma once

/* Persistent Ethernet IPv4 mode and static-address configuration. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_netif.h"

#define NETWORK_CONFIG_SCHEMA_VERSION 1

typedef enum {
    NETWORK_MODE_DHCP = 0,
    NETWORK_MODE_STATIC,
} network_mode_t;

typedef struct {
    uint32_t schema_version;
    network_mode_t mode;
    esp_netif_ip_info_t ipv4;
    esp_ip4_addr_t dns;
} network_config_t;

/* Restore a valid saved blob, falling back to DHCP without touching tester NVS. */
esp_err_t network_config_init(void);
/* Validate static address safety and cross-field subnet constraints. */
bool network_config_validate(const network_config_t *config,
                             char *error, size_t error_size);
/* Commit one complete blob, then publish it as the next-boot configuration. */
esp_err_t network_config_save(const network_config_t *config);
/* Apply the saved mode to an attached Ethernet netif before esp_eth_start. */
esp_err_t network_config_apply(esp_netif_t *netif);
/* Snapshot live IP/DNS values from the managed Ethernet netif. */
esp_err_t network_config_get_runtime(esp_netif_ip_info_t *ipv4,
                                     esp_ip4_addr_t *dns);
/* Read the active saved mode for Ethernet event lifecycle decisions. */
network_mode_t network_config_mode(void);
