/*
 * Persistent tester configuration and current engineering-value state.
 *
 * This module is the single source of truth shared by HTTP, the generator, and
 * FC04. All public reads take snapshots under state_mutex. Mutations validate
 * first, update config/value together, persist both NVS blobs, and roll back RAM
 * if persistence fails. Automatic-generator ticks intentionally do not write flash.
 */
#include "tester_config.h"

#include <ctype.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "nvs.h"
#include "sdkconfig.h"

#define TESTER_NVS_NAMESPACE "tester"
#define TESTER_NVS_CONFIG_KEY "config"
#define TESTER_NVS_VALUE_KEY "value"
#define TESTER_MODBUS_FUNCTION_CODE 4
#define TESTER_MIN_PERIOD_MS 100
#define TESTER_MAX_PERIOD_MS 3600000
#define TESTER_HTTP_PORT 8080
#define TESTER_TWO_PI 6.28318530717958647692

/* Protects the config/value/revision tuple from cross-task mixed snapshots. */
static SemaphoreHandle_t state_mutex;
static tester_config_t current_config;
static double current_value;
static uint32_t current_revision;
static int64_t sinusoidal_cycle_start_us;

/* Copy a stable validation reason when the caller supplied an error buffer. */
static void set_error(char *error, size_t size, const char *message)
{
    if (error != NULL && size > 0) {
        snprintf(error, size, "%s", message);
    }
}

/* Validate the closed standard-unit list and restricted custom-label alphabet. */
static bool valid_unit_name(const tester_config_t *config)
{
    static const char *const names[] = {
        "degC", "degF", "percent", "bar", "psi", "volt", "ampere", "custom",
    };
    bool found = false;
    for (size_t index = 0; index < sizeof(names) / sizeof(names[0]); index++) {
        if (strcmp(config->engineering_unit, names[index]) == 0) {
            found = true;
            break;
        }
    }
    if (!found) {
        return false;
    }
    if (strcmp(config->engineering_unit, "custom") != 0) {
        return config->custom_unit_label[0] == '\0';
    }
    if (config->custom_unit_label[0] == '\0') {
        return false;
    }
    for (const char *cursor = config->custom_unit_label; *cursor != '\0'; cursor++) {
        unsigned char character = (unsigned char)*cursor;
        if (!isalnum(character) && strchr(" _%./-", character) == NULL) {
            return false;
        }
    }
    return true;
}

/* Confirm that both engineering endpoints map inside the selected raw type. */
static bool raw_range_is_valid(const tester_config_t *config)
{
    double raw_min = (config->minimum - config->offset) / config->scale;
    double raw_max = (config->maximum - config->offset) / config->scale;
    if (!isfinite(raw_min) || !isfinite(raw_max)) {
        return false;
    }
    switch (config->encoding) {
    case TESTER_ENCODING_UINT16:
        return raw_min >= 0.0 && raw_max <= UINT16_MAX;
    case TESTER_ENCODING_INT16:
        return raw_min >= INT16_MIN && raw_max <= INT16_MAX;
    case TESTER_ENCODING_FLOAT32:
        return fabs(raw_min) <= FLT_MAX && fabs(raw_max) <= FLT_MAX;
    default:
        return false;
    }
}

/*
 * Decimal JSON such as 0.1 is not exact in binary double. This tolerance accepts
 * harmless representation noise while still rejecting actual fractional raw values.
 */
static bool nearly_integral(double value)
{
    return fabs(value - round(value)) <= 1e-7 * fmax(1.0, fabs(value));
}

/* Build the legacy-compatible factory profile: FC04 uint16 tenths of degC. */
void tester_config_defaults(tester_config_t *config)
{
    memset(config, 0, sizeof(*config));
    config->schema_version = TESTER_CONFIG_SCHEMA_VERSION;
    config->modbus_port = CONFIG_MODBUS_TCP_PORT;
    config->unit_id = CONFIG_MODBUS_UNIT_ID;
    config->function_code = TESTER_MODBUS_FUNCTION_CODE;
    config->register_address = CONFIG_MODBUS_INPUT_REGISTER_ADDRESS;
    config->register_count = 1;
    snprintf(config->engineering_unit, sizeof(config->engineering_unit), "degC");
    config->minimum = 0.0;
    config->maximum = 120.0;
    config->encoding = TESTER_ENCODING_UINT16;
    config->scale = 0.1;
    config->offset = 0.0;
    config->byte_order = TESTER_BYTE_ORDER_BIG;
    config->word_order = TESTER_WORD_ORDER_HIGH_FIRST;
    config->generator_mode = TESTER_GENERATOR_RAMP;
    config->step = 0.1;
    config->period_ms = 1000;
}

/*
 * Validate the complete resource in dependency order. Later checks safely use
 * assumptions established earlier (finite numbers, positive scale, valid enums).
 */
bool tester_config_validate(const tester_config_t *config, char *error, size_t error_size)
{
    if (config == NULL) {
        set_error(error, error_size, "configuration is required");
        return false;
    }
    if (memchr(config->engineering_unit, '\0', sizeof(config->engineering_unit)) == NULL ||
        memchr(config->custom_unit_label, '\0', sizeof(config->custom_unit_label)) == NULL) {
        set_error(error, error_size, "measurement unit strings are not terminated");
        return false;
    }
    if (config->schema_version != TESTER_CONFIG_SCHEMA_VERSION) {
        set_error(error, error_size, "schema_version must be 1");
        return false;
    }
    if (config->modbus_port == 0) {
        set_error(error, error_size, "modbus.port must be between 1 and 65535");
        return false;
    }
    if (config->modbus_port == TESTER_HTTP_PORT) {
        set_error(error, error_size, "modbus.port conflicts with HTTP management port 8080");
        return false;
    }
    if (config->unit_id < 1 || config->unit_id > 247) {
        set_error(error, error_size, "modbus.unit_id must be between 1 and 247");
        return false;
    }
    if (config->function_code != TESTER_MODBUS_FUNCTION_CODE) {
        set_error(error, error_size, "modbus.function_code must be 4");
        return false;
    }
    /* Register width is derived from encoding, never an independent choice. */
    uint16_t expected_count = config->encoding == TESTER_ENCODING_FLOAT32 ? 2 : 1;
    if (config->register_count != expected_count) {
        set_error(error, error_size,
                  config->encoding == TESTER_ENCODING_FLOAT32
                      ? "float32 requires modbus.register_count 2"
                      : "16-bit encodings require modbus.register_count 1");
        return false;
    }
    if ((uint32_t)config->register_address + config->register_count > 65536U) {
        set_error(error, error_size, "configured register range exceeds address 65535");
        return false;
    }
    if (!valid_unit_name(config)) {
        set_error(error, error_size,
                  "measurement engineering unit or custom label is invalid");
        return false;
    }
    if (!isfinite(config->minimum) || !isfinite(config->maximum) ||
        config->minimum >= config->maximum) {
        set_error(error, error_size, "measurement minimum must be less than maximum");
        return false;
    }
    if (!isfinite(config->scale) || config->scale <= 0.0 || !isfinite(config->offset)) {
        set_error(error, error_size, "encoding scale must be positive and offset finite");
        return false;
    }
    if (config->byte_order != TESTER_BYTE_ORDER_BIG &&
        config->byte_order != TESTER_BYTE_ORDER_LITTLE) {
        set_error(error, error_size, "encoding byte_order is invalid");
        return false;
    }
    if (config->word_order != TESTER_WORD_ORDER_HIGH_FIRST &&
        config->word_order != TESTER_WORD_ORDER_LOW_FIRST) {
        set_error(error, error_size, "encoding word_order is invalid");
        return false;
    }
    /* Integer profiles must map range endpoints and the retained step field exactly. */
    if (config->encoding != TESTER_ENCODING_FLOAT32 &&
        config->word_order != TESTER_WORD_ORDER_HIGH_FIRST) {
        set_error(error, error_size, "16-bit encodings require word_order high_first");
        return false;
    }
    if (!raw_range_is_valid(config)) {
        set_error(error, error_size, "measurement range does not fit the encoding and scaling");
        return false;
    }
    if (config->encoding != TESTER_ENCODING_FLOAT32 &&
        (!nearly_integral((config->minimum - config->offset) / config->scale) ||
         !nearly_integral((config->maximum - config->offset) / config->scale) ||
         !nearly_integral(config->step / config->scale))) {
        set_error(error, error_size,
                  "integer encoding range endpoints and step must align to scale");
        return false;
    }
    if (config->generator_mode < TESTER_GENERATOR_RAMP ||
        config->generator_mode > TESTER_GENERATOR_SINUSOIDAL) {
        set_error(error, error_size, "generator mode is invalid");
        return false;
    }
    if (!isfinite(config->step) || config->step <= 0.0 ||
        config->step > config->maximum - config->minimum) {
        set_error(error, error_size, "generator step must be positive and no larger than the range");
        return false;
    }
    if (config->period_ms < TESTER_MIN_PERIOD_MS || config->period_ms > TESTER_MAX_PERIOD_MS) {
        set_error(error, error_size, "generator period_ms must be between 100 and 3600000");
        return false;
    }
    return true;
}

/*
 * Persist the current tuple while state_mutex is held by the caller. NVS commit
 * makes the config/value update durable as one management operation.
 */
static esp_err_t persist_locked(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(TESTER_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, TESTER_NVS_CONFIG_KEY,
                       &current_config, sizeof(current_config));
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, TESTER_NVS_VALUE_KEY,
                           &current_value, sizeof(current_value));
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

/* Round through the actual raw representation and return the decoded value. */
static double quantize_value(const tester_config_t *config, double value)
{
    if (config->encoding == TESTER_ENCODING_FLOAT32) {
        float raw = (float)((value - config->offset) / config->scale);
        return (double)raw * config->scale + config->offset;
    }
    long long raw = llround((value - config->offset) / config->scale);
    return (double)raw * config->scale + config->offset;
}

/*
 * Initialize once, load only a correctly sized/schema-valid NVS blob, validate
 * the stored value against it, and write back a known-good state.
 */
esp_err_t tester_config_init(void)
{
    if (state_mutex != NULL) {
        return ESP_OK;
    }
    state_mutex = xSemaphoreCreateMutex();
    if (state_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    tester_config_defaults(&current_config);
    current_value = current_config.minimum;
    current_revision = 1;
    sinusoidal_cycle_start_us = esp_timer_get_time();

    nvs_handle_t handle;
    esp_err_t err = nvs_open(TESTER_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_OK) {
        tester_config_t stored_config;
        double stored_value;
        size_t config_size = sizeof(stored_config);
        size_t value_size = sizeof(stored_value);
        esp_err_t config_err = nvs_get_blob(handle, TESTER_NVS_CONFIG_KEY,
                                            &stored_config, &config_size);
        esp_err_t value_err = nvs_get_blob(handle, TESTER_NVS_VALUE_KEY,
                                           &stored_value, &value_size);
        char validation_error[128];
        /* Corrupt, stale-schema, or unsafe state is ignored in favor of defaults. */
        if (config_err == ESP_OK && config_size == sizeof(stored_config) &&
            tester_config_validate(&stored_config, validation_error,
                                   sizeof(validation_error))) {
            current_config = stored_config;
            if (value_err == ESP_OK && value_size == sizeof(stored_value) &&
                isfinite(stored_value) && stored_value >= current_config.minimum &&
                stored_value <= current_config.maximum) {
                current_value = quantize_value(&current_config, stored_value);
            } else {
                current_value = current_config.minimum;
            }
        }
        nvs_close(handle);
    }

    /* A sinusoidal generator always begins a fresh cycle at its minimum after boot. */
    if (current_config.generator_mode == TESTER_GENERATOR_SINUSOIDAL) {
        current_value = current_config.minimum;
        sinusoidal_cycle_start_us = esp_timer_get_time();
    }

    xSemaphoreTake(state_mutex, portMAX_DELAY);
    err = persist_locked();
    xSemaphoreGive(state_mutex);
    return err;
}

/* Convenience wrapper for callers that do not need the value. */
void tester_config_get(tester_config_t *config, uint32_t *revision)
{
    tester_state_get(config, NULL, revision);
}

/* Update the elapsed-time waveform while the caller owns state_mutex. */
static void update_sinusoidal_locked(void)
{
    if (current_config.generator_mode != TESTER_GENERATOR_SINUSOIDAL) {
        return;
    }
    int64_t elapsed_us = esp_timer_get_time() - sinusoidal_cycle_start_us;
    double period_us = (double)current_config.period_ms * 1000.0;
    double phase = fmod((double)elapsed_us, period_us) / period_us;
    double normalized = 0.5 - 0.5 * cos(TESTER_TWO_PI * phase);
    double value = current_config.minimum +
                   (current_config.maximum - current_config.minimum) * normalized;
    current_value = quantize_value(&current_config, value);
    if (current_value < current_config.minimum) current_value = current_config.minimum;
    if (current_value > current_config.maximum) current_value = current_config.maximum;
}

/* Atomically copy any requested subset of the shared state tuple. */
void tester_state_get(tester_config_t *config, double *value, uint32_t *revision)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    if (value != NULL) {
        update_sinusoidal_locked();
    }
    if (config != NULL) {
        *config = current_config;
    }
    if (revision != NULL) {
        *revision = current_revision;
    }
    if (value != NULL) {
        *value = current_value;
    }
    xSemaphoreGive(state_mutex);
}

/* Replace the whole config, normalize/repair the value, persist, then publish revision. */
esp_err_t tester_config_apply(const tester_config_t *config)
{
    char validation_error[128];
    if (!tester_config_validate(config, validation_error, sizeof(validation_error))) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    tester_config_t old_config = current_config;
    double old_value = current_value;
    int64_t old_cycle_start_us = sinusoidal_cycle_start_us;
    current_config = *config;
    /* Sinusoidal configuration starts a deterministic minimum-to-minimum cycle. */
    if (current_config.generator_mode == TESTER_GENERATOR_SINUSOIDAL) {
        current_value = current_config.minimum;
        sinusoidal_cycle_start_us = esp_timer_get_time();
    } else if (current_value < current_config.minimum ||
               current_value > current_config.maximum) {
        /* A previous value outside the new range deterministically becomes minimum. */
        current_value = current_config.minimum;
    }
    current_value = quantize_value(&current_config, current_value);
    esp_err_t err = persist_locked();
    if (err == ESP_OK) {
        current_revision++;
    } else {
        current_config = old_config;
        current_value = old_value;
        sinusoidal_cycle_start_us = old_cycle_start_us;
    }
    xSemaphoreGive(state_mutex);
    return err;
}

/* Apply the documented scoped reset and persist the resulting safe tuple. */
esp_err_t tester_config_reset(tester_reset_scope_t scope)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    tester_config_t old_config = current_config;
    double old_value = current_value;
    int64_t old_cycle_start_us = sinusoidal_cycle_start_us;
    if (scope == TESTER_RESET_CONFIG || scope == TESTER_RESET_ALL) {
        tester_config_defaults(&current_config);
    }
    if (scope == TESTER_RESET_VALUE || scope == TESTER_RESET_ALL ||
        current_value < current_config.minimum || current_value > current_config.maximum) {
        current_value = current_config.minimum;
        sinusoidal_cycle_start_us = esp_timer_get_time();
    }
    current_value = quantize_value(&current_config, current_value);
    esp_err_t err = persist_locked();
    if (err == ESP_OK) {
        current_revision++;
    } else {
        current_config = old_config;
        current_value = old_value;
        sinusoidal_cycle_start_us = old_cycle_start_us;
    }
    xSemaphoreGive(state_mutex);
    return err;
}

/* Read just the current engineering value using the common snapshot path. */
double tester_value_get(void)
{
    double value;
    tester_state_get(NULL, &value, NULL);
    return value;
}

/*
 * Validate an explicit engineering value. HTTP passes require_settable_mode so
 * automatic modes cannot be overwritten; internal callers may opt out when appropriate.
 */
esp_err_t tester_value_set(double value, bool require_settable_mode,
                           char *error, size_t error_size)
{
    if (!isfinite(value)) {
        set_error(error, error_size, "value must be a finite number");
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    if (require_settable_mode &&
        current_config.generator_mode != TESTER_GENERATOR_CONSTANT &&
        current_config.generator_mode != TESTER_GENERATOR_MANUAL) {
        xSemaphoreGive(state_mutex);
        set_error(error, error_size, "value can only be set in constant or manual mode");
        return ESP_ERR_INVALID_STATE;
    }
    if (value < current_config.minimum || value > current_config.maximum) {
        xSemaphoreGive(state_mutex);
        set_error(error, error_size, "value is outside the configured measurement range");
        return ESP_ERR_INVALID_ARG;
    }
    /* Round-trip through raw form so GET and FC04 expose the same real value. */
    double quantized = quantize_value(&current_config, value);
    double tolerance = fmax(1e-9, current_config.scale * 1e-6);
    if (current_config.encoding != TESTER_ENCODING_FLOAT32 &&
        fabs(quantized - value) > tolerance) {
        xSemaphoreGive(state_mutex);
        set_error(error, error_size, "value is not representable with the configured scale");
        return ESP_ERR_INVALID_ARG;
    }
    double old_value = current_value;
    current_value = quantized;
    esp_err_t err = persist_locked();
    if (err != ESP_OK) {
        current_value = old_value;
    }
    xSemaphoreGive(state_mutex);
    return err;
}

/* Advance automatic state in RAM only; constant and manual deliberately hold. */
void tester_generator_advance(void)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    if (current_config.generator_mode == TESTER_GENERATOR_RAMP) {
        double next = current_value + current_config.step;
        current_value = next > current_config.maximum
                            ? current_config.minimum
                            : quantize_value(&current_config, next);
    } else if (current_config.generator_mode == TESTER_GENERATOR_SINUSOIDAL) {
        update_sinusoidal_locked();
    }
    xSemaphoreGive(state_mutex);
}

/* Serialize one 16-bit register using the configured within-register byte order. */
static void write_word(uint8_t *output, uint16_t value, tester_byte_order_t order)
{
    if (order == TESTER_BYTE_ORDER_BIG) {
        output[0] = (uint8_t)(value >> 8);
        output[1] = (uint8_t)value;
    } else {
        output[0] = (uint8_t)value;
        output[1] = (uint8_t)(value >> 8);
    }
}

/* Convert engineering value to raw register payload bytes for an FC04 response. */
size_t tester_encode_value(const tester_config_t *config, double value,
                           uint8_t output[4])
{
    double raw = (value - config->offset) / config->scale;
    if (config->encoding == TESTER_ENCODING_UINT16) {
        write_word(output, (uint16_t)llround(raw), config->byte_order);
        return 2;
    }
    if (config->encoding == TESTER_ENCODING_INT16) {
        int16_t signed_value = (int16_t)llround(raw);
        write_word(output, (uint16_t)signed_value, config->byte_order);
        return 2;
    }

    /* Explicit float cast enforces IEEE-754 binary32 precision before packing. */
    float float_value = (float)raw;
    uint32_t bits;
    memcpy(&bits, &float_value, sizeof(bits));
    uint16_t high = (uint16_t)(bits >> 16);
    uint16_t low = (uint16_t)bits;
    /* Byte order is applied inside words; word order decides register placement. */
    if (config->word_order == TESTER_WORD_ORDER_HIGH_FIRST) {
        write_word(output, high, config->byte_order);
        write_word(output + 2, low, config->byte_order);
    } else {
        write_word(output, low, config->byte_order);
        write_word(output + 2, high, config->byte_order);
    }
    return 4;
}

/* Safe stable spelling; "unknown" protects logs from invalid enum indexing. */
const char *tester_encoding_name(tester_encoding_t encoding)
{
    static const char *const names[] = {"uint16", "int16", "float32"};
    return encoding >= TESTER_ENCODING_UINT16 && encoding <= TESTER_ENCODING_FLOAT32
               ? names[encoding]
               : "unknown";
}

/* Convert byte-order enum to its JSON contract spelling. */
const char *tester_byte_order_name(tester_byte_order_t order)
{
    return order == TESTER_BYTE_ORDER_LITTLE ? "little" : "big";
}

/* Convert word-order enum to its JSON contract spelling. */
const char *tester_word_order_name(tester_word_order_t order)
{
    return order == TESTER_WORD_ORDER_LOW_FIRST ? "low_first" : "high_first";
}

/* Convert generator mode enum to its JSON contract spelling. */
const char *tester_generator_mode_name(tester_generator_mode_t mode)
{
    static const char *const names[] = {"ramp", "constant", "manual", "sinusoidal"};
    return mode >= TESTER_GENERATOR_RAMP && mode <= TESTER_GENERATOR_SINUSOIDAL
               ? names[mode]
               : "unknown";
}
