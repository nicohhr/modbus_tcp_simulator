#pragma once

/*
 * Canonical in-memory configuration and measurement-state interface.
 *
 * HTTP JSON is parsed into tester_config_t, validated here, persisted to NVS,
 * and then consumed by the generator and Modbus server through snapshots.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define TESTER_CONFIG_SCHEMA_VERSION 1
#define TESTER_ENGINEERING_UNIT_MAX 16
#define TESTER_CUSTOM_UNIT_MAX 32

typedef enum {
    TESTER_ENCODING_UINT16 = 0,
    TESTER_ENCODING_INT16,
    TESTER_ENCODING_FLOAT32,
} tester_encoding_t;

/* Byte order applies within each 16-bit Modbus register. */
typedef enum {
    TESTER_BYTE_ORDER_BIG = 0,
    TESTER_BYTE_ORDER_LITTLE,
} tester_byte_order_t;

/* Word order applies to the two registers of a float32 value. */
typedef enum {
    TESTER_WORD_ORDER_HIGH_FIRST = 0,
    TESTER_WORD_ORDER_LOW_FIRST,
} tester_word_order_t;

/* Automatic modes advance periodically; constant/manual hold an explicit value. */
typedef enum {
    TESTER_GENERATOR_RAMP = 0,
    TESTER_GENERATOR_CONSTANT,
    TESTER_GENERATOR_MANUAL,
    /* Appended to preserve persisted numeric values of all existing modes. */
    TESTER_GENERATOR_SINUSOIDAL,
} tester_generator_mode_t;

/* POST /reset can affect configuration, value, or both. */
typedef enum {
    TESTER_RESET_CONFIG = 0,
    TESTER_RESET_VALUE,
    TESTER_RESET_ALL,
} tester_reset_scope_t;

/*
 * Fixed-size representation persisted as an NVS blob.
 * schema_version and blob size let new firmware reject incompatible state.
 */
typedef struct {
    uint32_t schema_version;
    uint16_t modbus_port;
    uint8_t unit_id;
    uint8_t function_code;
    uint16_t register_address;
    uint16_t register_count;
    char engineering_unit[TESTER_ENGINEERING_UNIT_MAX];
    char custom_unit_label[TESTER_CUSTOM_UNIT_MAX];
    double minimum;
    double maximum;
    tester_encoding_t encoding;
    double scale;
    double offset;
    tester_byte_order_t byte_order;
    tester_word_order_t word_order;
    tester_generator_mode_t generator_mode;
    double step;
    uint32_t period_ms;
} tester_config_t;

/* Initialize the mutex, restore valid NVS state, and persist safe defaults. */
esp_err_t tester_config_init(void);
/* Populate the committed uint16 tenths-degC factory profile. */
void tester_config_defaults(tester_config_t *config);
/* Validate all scalar and cross-field constraints without changing state. */
bool tester_config_validate(const tester_config_t *config, char *error, size_t error_size);
/* Snapshot only configuration/revision; NULL output pointers are allowed. */
void tester_config_get(tester_config_t *config, uint32_t *revision);
/* Atomically snapshot config and value so an FC04 response cannot mix states. */
void tester_state_get(tester_config_t *config, double *value, uint32_t *revision);
/* Persist and publish a complete validated replacement configuration. */
esp_err_t tester_config_apply(const tester_config_t *config);
/* Persist the requested factory/value reset operation. */
esp_err_t tester_config_reset(tester_reset_scope_t scope);
/* Read the current engineering value. */
double tester_value_get(void);
/* Validate, encode-normalize, and persist an explicit held value. */
esp_err_t tester_value_set(double value, bool require_settable_mode,
                           char *error, size_t error_size);
/* Perform one runtime-only automatic-generator tick. */
void tester_generator_advance(void);
/* Encode an engineering value into 2 or 4 FC04 payload bytes. */
size_t tester_encode_value(const tester_config_t *config, double value,
                           uint8_t output[4]);

/* Stable enum spellings used by both JSON responses and logs. */
const char *tester_encoding_name(tester_encoding_t encoding);
const char *tester_byte_order_name(tester_byte_order_t order);
const char *tester_word_order_name(tester_word_order_t order);
const char *tester_generator_mode_name(tester_generator_mode_t mode);
/* String storage includes the terminating NUL byte. */
