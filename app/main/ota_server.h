#pragma once

/* Shared unauthenticated HTTP service used by health, OTA, and management. */

#include "esp_err.h"

/* Fixed management/OTA port; tester config rejects it as a Modbus port. */
#define OTA_SERVER_PORT 8080

/* Idempotently start the HTTP server and register every route. */
esp_err_t ota_server_start(void);
