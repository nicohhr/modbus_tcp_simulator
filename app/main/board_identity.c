/* Dedicated persistent user identity, independent of tester config/reset state. */
#include "board_identity.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#define IDENTITY_NVS_NAMESPACE "board_identity"
#define IDENTITY_NVS_KEY "identity"

static SemaphoreHandle_t identity_mutex;
static char current_identity[BOARD_IDENTITY_STORAGE_SIZE];

static void set_error(char *error, size_t size, const char *message)
{
    if (error != NULL && size > 0) {
        snprintf(error, size, "%s", message);
    }
}

bool board_identity_validate(const char *identity, char *error, size_t error_size)
{
    if (identity == NULL) {
        set_error(error, error_size, "identity must be a string");
        return false;
    }
    size_t length = strlen(identity);
    if (length > BOARD_IDENTITY_MAX_BYTES) {
        set_error(error, error_size, "identity must be at most 63 bytes");
        return false;
    }
    if (length == 0) {
        return true;
    }
    if (identity[0] == ' ' || identity[length - 1] == ' ') {
        set_error(error, error_size, "identity must not begin or end with a space");
        return false;
    }
    for (size_t index = 0; index < length; index++) {
        unsigned char character = (unsigned char)identity[index];
        bool alphanumeric = (character >= 'A' && character <= 'Z') ||
                            (character >= 'a' && character <= 'z') ||
                            (character >= '0' && character <= '9');
        if (!alphanumeric && character != ' ' && character != '.' &&
            character != '_' && character != '-') {
            set_error(error, error_size,
                      "identity may contain only ASCII letters, digits, spaces, '.', '_', and '-'");
            return false;
        }
    }
    return true;
}

esp_err_t board_identity_init(void)
{
    if (identity_mutex != NULL) {
        return ESP_OK;
    }
    identity_mutex = xSemaphoreCreateMutex();
    if (identity_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    current_identity[0] = '\0';

    nvs_handle_t handle;
    esp_err_t err = nvs_open(IDENTITY_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    size_t required_size = 0;
    err = nvs_get_str(handle, IDENTITY_NVS_KEY, NULL, &required_size);
    if (err == ESP_OK && required_size <= sizeof(current_identity)) {
        char stored[BOARD_IDENTITY_STORAGE_SIZE];
        err = nvs_get_str(handle, IDENTITY_NVS_KEY, stored, &required_size);
        if (err == ESP_OK && board_identity_validate(stored, NULL, 0)) {
            snprintf(current_identity, sizeof(current_identity), "%s", stored);
        }
    }
    nvs_close(handle);
    return err == ESP_ERR_NVS_NOT_FOUND || err == ESP_ERR_NVS_INVALID_LENGTH
               ? ESP_OK
               : err;
}

void board_identity_get(char identity[BOARD_IDENTITY_STORAGE_SIZE])
{
    xSemaphoreTake(identity_mutex, portMAX_DELAY);
    memcpy(identity, current_identity, sizeof(current_identity));
    xSemaphoreGive(identity_mutex);
}

esp_err_t board_identity_set(const char *identity)
{
    if (!board_identity_validate(identity, NULL, 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(identity_mutex, portMAX_DELAY);
    nvs_handle_t handle;
    esp_err_t err = nvs_open(IDENTITY_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_str(handle, IDENTITY_NVS_KEY, identity);
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (err == ESP_OK) {
        snprintf(current_identity, sizeof(current_identity), "%s", identity);
    }
    xSemaphoreGive(identity_mutex);
    return err;
}
