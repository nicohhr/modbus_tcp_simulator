#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t modbus_server_start(void);
void modbus_server_set_network_ready(bool ready);
void modbus_server_reconfigure(void);

typedef struct {
    bool network_ready;
    bool listening;
    uint16_t port;
    uint8_t active_clients;
} modbus_server_status_t;

void modbus_server_get_status(modbus_server_status_t *status);
