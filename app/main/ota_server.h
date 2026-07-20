#pragma once

#include "esp_err.h"

#define OTA_SERVER_PORT 8080

esp_err_t ota_server_start(void);
