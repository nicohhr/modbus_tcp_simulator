#include <stdint.h>
#include <stdio.h>

#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ota_server.h"
#include "management_api.h"

#define OTA_RECEIVE_BUFFER_SIZE 1024
#define OTA_MAX_CONSECUTIVE_TIMEOUTS 3
#define OTA_RESTART_DELAY_MS 500
#define OTA_SERVER_STACK_SIZE 8192

static const char *TAG = "ota_server";
static httpd_handle_t server = NULL;

static esp_err_t send_text_response(httpd_req_t *req, const char *status, const char *message)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, message);
}

static esp_err_t health_handler(httpd_req_t *req)
{
    const esp_app_desc_t *app_description = esp_app_get_description();
    const esp_partition_t *running_partition = esp_ota_get_running_partition();
    char response[192];

    int response_length = snprintf(
        response,
        sizeof(response),
        "{\"status\":\"ok\",\"version\":\"%s\",\"partition\":\"%s\"}\n",
        app_description->version,
        running_partition != NULL ? running_partition->label : "unknown"
    );

    if (response_length < 0 || (size_t)response_length >= sizeof(response)) {
        return send_text_response(req, "500 Internal Server Error", "Could not create health response\n");
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, response, response_length);
}

static esp_err_t ota_handler(httpd_req_t *req)
{
    size_t image_size = req->content_len;
    if (image_size == 0) {
        return send_text_response(req, "400 Bad Request", "Firmware body is empty\n");
    }

    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        return send_text_response(req, "500 Internal Server Error", "No inactive OTA partition found\n");
    }

    if (image_size > update_partition->size) {
        return send_text_response(req, "413 Payload Too Large", "Firmware does not fit in the OTA partition\n");
    }

    ESP_LOGI(
        TAG,
        "Receiving %u bytes into partition %s at 0x%08lx",
        (unsigned int)image_size,
        update_partition->label,
        (unsigned long)update_partition->address
    );

    esp_ota_handle_t ota_handle = 0;
    esp_err_t err = esp_ota_begin(update_partition, image_size, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        return send_text_response(req, "500 Internal Server Error", "Could not begin OTA update\n");
    }

    uint8_t buffer[OTA_RECEIVE_BUFFER_SIZE];
    size_t remaining = image_size;
    unsigned int consecutive_timeouts = 0;

    while (remaining > 0) {
        size_t requested = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
        int received = httpd_req_recv(req, (char *)buffer, requested);

        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            consecutive_timeouts++;
            if (consecutive_timeouts <= OTA_MAX_CONSECUTIVE_TIMEOUTS) {
                continue;
            }

            ESP_LOGE(TAG, "OTA upload timed out");
            esp_ota_abort(ota_handle);
            send_text_response(req, "408 Request Timeout", "Firmware upload timed out\n");
            return ESP_FAIL;
        }

        if (received <= 0) {
            ESP_LOGE(TAG, "OTA connection closed with %u bytes remaining", (unsigned int)remaining);
            esp_ota_abort(ota_handle);
            send_text_response(req, "400 Bad Request", "Firmware upload was interrupted\n");
            return ESP_FAIL;
        }

        consecutive_timeouts = 0;
        err = esp_ota_write(ota_handle, buffer, (size_t)received);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            esp_ota_abort(ota_handle);
            return send_text_response(req, "400 Bad Request", "Firmware image could not be written\n");
        }

        remaining -= (size_t)received;
    }

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Firmware validation failed: %s", esp_err_to_name(err));
        return send_text_response(req, "400 Bad Request", "Firmware image validation failed\n");
    }

    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not select boot partition: %s", esp_err_to_name(err));
        return send_text_response(req, "500 Internal Server Error", "Could not select the new firmware\n");
    }

    ESP_LOGI(TAG, "OTA succeeded; restarting into %s", update_partition->label);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"accepted\",\"restarting\":true}\n");
    vTaskDelay(pdMS_TO_TICKS(OTA_RESTART_DELAY_MS));
    esp_restart();

    return ESP_OK;
}

esp_err_t ota_server_start(void)
{
    if (server != NULL) {
        return ESP_OK;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = OTA_SERVER_PORT;
    config.stack_size = OTA_SERVER_STACK_SIZE;
    config.max_uri_handlers = 12;
    config.max_open_sockets = 3;
    config.lru_purge_enable = true;

    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        server = NULL;
        return err;
    }

    const httpd_uri_t health_uri = {
        .uri = "/health",
        .method = HTTP_GET,
        .handler = health_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t ota_uri = {
        .uri = "/ota",
        .method = HTTP_POST,
        .handler = ota_handler,
        .user_ctx = NULL,
    };

    err = httpd_register_uri_handler(server, &health_uri);
    if (err == ESP_OK) {
        err = httpd_register_uri_handler(server, &ota_uri);
    }
    if (err == ESP_OK) {
        err = management_api_register(server);
    }

    if (err != ESP_OK) {
        httpd_stop(server);
        server = NULL;
        return err;
    }

    ESP_LOGI(TAG, "OTA server listening on port %d", OTA_SERVER_PORT);
    return ESP_OK;
}
