#pragma once

#include <stdbool.h>

#include "esp_err.h"

esp_err_t modbus_server_start(void);
void modbus_server_set_network_ready(bool ready);
