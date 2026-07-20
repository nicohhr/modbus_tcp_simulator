#pragma once

/* Cross-module control and status interface for the Modbus socket tasks. */

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* Create generator/listener tasks. The listener waits for network readiness. */
esp_err_t modbus_server_start(void);
/* Called by Ethernet/IP callbacks to open or tear down network-facing sockets. */
void modbus_server_set_network_ready(bool ready);
/* Wake the socket owner so it closes clients and rebinds using current config. */
void modbus_server_reconfigure(void);

/* Small runtime snapshot returned by GET /api/v1/status. */
typedef struct {
    bool network_ready;
    bool listening;
    uint16_t port;
    uint8_t active_clients;
} modbus_server_status_t;

/* Copy a lock-protected status snapshot into caller-owned storage. */
void modbus_server_get_status(modbus_server_status_t *status);
