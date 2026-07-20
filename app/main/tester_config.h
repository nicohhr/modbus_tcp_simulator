#pragma once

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

typedef enum {
    TESTER_BYTE_ORDER_BIG = 0,
    TESTER_BYTE_ORDER_LITTLE,
} tester_byte_order_t;

typedef enum {
    TESTER_WORD_ORDER_HIGH_FIRST = 0,
    TESTER_WORD_ORDER_LOW_FIRST,
} tester_word_order_t;

typedef enum {
    TESTER_GENERATOR_RAMP = 0,
    TESTER_GENERATOR_CONSTANT,
    TESTER_GENERATOR_MANUAL,
} tester_generator_mode_t;

typedef enum {
    TESTER_RESET_CONFIG = 0,
    TESTER_RESET_VALUE,
    TESTER_RESET_ALL,
} tester_reset_scope_t;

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

esp_err_t tester_config_init(void);
void tester_config_defaults(tester_config_t *config);
bool tester_config_validate(const tester_config_t *config, char *error, size_t error_size);
void tester_config_get(tester_config_t *config, uint32_t *revision);
void tester_state_get(tester_config_t *config, double *value, uint32_t *revision);
esp_err_t tester_config_apply(const tester_config_t *config);
esp_err_t tester_config_reset(tester_reset_scope_t scope);
double tester_value_get(void);
esp_err_t tester_value_set(double value, bool require_settable_mode,
                           char *error, size_t error_size);
void tester_generator_advance(void);
size_t tester_encode_value(const tester_config_t *config, double value,
                           uint8_t output[4]);

const char *tester_encoding_name(tester_encoding_t encoding);
const char *tester_byte_order_name(tester_byte_order_t order);
const char *tester_word_order_name(tester_word_order_t order);
const char *tester_generator_mode_name(tester_generator_mode_t mode);
