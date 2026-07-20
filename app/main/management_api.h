#pragma once

/* Public registration hook for the versioned JSON management routes. */

#include "esp_err.h"
#include "esp_http_server.h"

/* Register all /api/v1 handlers and the machine-readable 404 handler. */
esp_err_t management_api_register(httpd_handle_t server);
