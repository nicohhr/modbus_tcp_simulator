#pragma once

#include <stdbool.h>

#include "esp_err.h"

esp_err_t modbus_client_start(void);
void modbus_client_set_network_ready(bool ready);
