/*
 * Versioned JSON management API mounted on the existing HTTP/OTA server.
 *
 * Handlers follow the same pipeline: bound/read body -> strict JSON parse ->
 * semantic validation -> persistent state mutation -> stable JSON response.
 * This module never owns Modbus sockets; it notifies the dedicated socket task
 * after a configuration change.
 */
#include "management_api.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "board_identity.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif_ip_addr.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "modbus_server.h"
#include "network_config.h"
#include "onboard_led.h"
#include "tester_config.h"

/* Bound heap use and reject unexpectedly large management requests. */
#define API_BODY_MAX 4096
#define API_VERSION "v1"
#define API_DEVICE_TYPE "modbus-tcp-tester"
#define NETWORK_RESTART_DELAY_MS 1500

/* Send already serialized JSON, primarily as the allocation-failure fallback. */
static esp_err_t send_json_text(httpd_req_t *req, const char *status,
                                const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

/* Serialize and consume a cJSON tree, then release its serialized buffer. */
static esp_err_t send_json(httpd_req_t *req, const char *status, cJSON *root)
{
    char *serialized = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (serialized == NULL) {
        return send_json_text(req, "500 Internal Server Error",
                              "{\"error\":{\"code\":\"internal_error\",\"message\":\"could not serialize response\"}}\n");
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, serialized, HTTPD_RESP_USE_STRLEN);
    cJSON_free(serialized);
    return err;
}

/* Build the stable machine-readable {error:{code,message}} envelope. */
static esp_err_t send_error(httpd_req_t *req, const char *status,
                            const char *code, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *error = cJSON_AddObjectToObject(root, "error");
    cJSON_AddStringToObject(error, "code", code);
    cJSON_AddStringToObject(error, "message", message);
    return send_json(req, status, root);
}

/*
 * Receive exactly Content-Length bytes, NUL-terminate them, and require one
 * complete JSON object with no trailing content. On failure this helper sends
 * the HTTP error itself and returns ESP_FAIL so handlers do not send twice.
 */
static esp_err_t read_json_body(httpd_req_t *req, bool allow_empty,
                                cJSON **root)
{
    *root = NULL;
    if (req->content_len == 0) {
        if (allow_empty) {
            return ESP_OK;
        }
        send_error(req, "400 Bad Request", "malformed_json", "JSON request body is required");
        return ESP_FAIL;
    }
    if (req->content_len > API_BODY_MAX) {
        send_error(req, "413 Payload Too Large", "body_too_large",
                   "JSON request body exceeds 4096 bytes");
        return ESP_FAIL;
    }

    /* One extra byte lets cJSON use its NUL-terminated parsing API safely. */
    char *body = malloc(req->content_len + 1);
    if (body == NULL) {
        send_error(req, "500 Internal Server Error", "internal_error",
                   "could not allocate request buffer");
        return ESP_FAIL;
    }
    size_t received_total = 0;
    /* HTTPD may return a body in several chunks; timeout is retryable. */
    while (received_total < req->content_len) {
        int received = httpd_req_recv(req, body + received_total,
                                      req->content_len - received_total);
        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (received <= 0) {
            free(body);
            send_error(req, "400 Bad Request", "incomplete_body",
                       "request body ended before content length");
            return ESP_FAIL;
        }
        received_total += (size_t)received;
    }
    body[received_total] = '\0';

    const char *parse_end = NULL;
    *root = cJSON_ParseWithOpts(body, &parse_end, true);
    bool complete = *root != NULL && parse_end == body + received_total;
    free(body);
    if (!complete || !cJSON_IsObject(*root)) {
        cJSON_Delete(*root);
        *root = NULL;
        send_error(req, "400 Bad Request", "malformed_json",
                   "body must be one valid JSON object");
        return ESP_FAIL;
    }
    return ESP_OK;
}

/*
 * Enforce full-replacement schema shape, including duplicate rejection. cJSON
 * preserves duplicate object members, so a simple key lookup is insufficient.
 */
static bool exact_fields(const cJSON *object, const char *const *names,
                         size_t name_count, const char *context,
                         char *error, size_t error_size)
{
    size_t seen_count = 0;
    for (const cJSON *item = object->child; item != NULL; item = item->next) {
        bool known = false;
        for (size_t index = 0; index < name_count; index++) {
            if (strcmp(item->string, names[index]) == 0) {
                known = true;
                for (const cJSON *previous = object->child;
                     previous != item; previous = previous->next) {
                    if (strcmp(previous->string, item->string) == 0) {
                        snprintf(error, error_size, "%s.%s is duplicated",
                                 context, item->string);
                        return false;
                    }
                }
                break;
            }
        }
        if (!known) {
            snprintf(error, error_size, "%s contains unknown field %s",
                     context, item->string);
            return false;
        }
        seen_count++;
    }
    if (seen_count != name_count) {
        snprintf(error, error_size, "%s must contain every documented field", context);
        return false;
    }
    return true;
}

/* Convert the compact C structure to the documented nested JSON resource. */
static cJSON *config_json(const tester_config_t *config)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "schema_version", config->schema_version);

    cJSON *modbus = cJSON_AddObjectToObject(root, "modbus");
    cJSON_AddNumberToObject(modbus, "port", config->modbus_port);
    cJSON_AddNumberToObject(modbus, "unit_id", config->unit_id);
    cJSON_AddStringToObject(modbus, "table", "input_registers");
    cJSON_AddNumberToObject(modbus, "function_code", config->function_code);
    cJSON_AddNumberToObject(modbus, "register_address", config->register_address);
    cJSON_AddNumberToObject(modbus, "register_count", config->register_count);

    cJSON *measurement = cJSON_AddObjectToObject(root, "measurement");
    cJSON_AddStringToObject(measurement, "engineering_unit", config->engineering_unit);
    cJSON_AddStringToObject(measurement, "custom_unit_label", config->custom_unit_label);
    cJSON_AddNumberToObject(measurement, "minimum", config->minimum);
    cJSON_AddNumberToObject(measurement, "maximum", config->maximum);
    cJSON *encoding = cJSON_AddObjectToObject(measurement, "encoding");
    cJSON_AddStringToObject(encoding, "type", tester_encoding_name(config->encoding));
    cJSON_AddNumberToObject(encoding, "scale", config->scale);
    cJSON_AddNumberToObject(encoding, "offset", config->offset);
    cJSON_AddStringToObject(encoding, "byte_order",
                            tester_byte_order_name(config->byte_order));
    cJSON_AddStringToObject(encoding, "word_order",
                            tester_word_order_name(config->word_order));

    cJSON *generator = cJSON_AddObjectToObject(root, "generator");
    cJSON_AddStringToObject(generator, "mode",
                            tester_generator_mode_name(config->generator_mode));
    cJSON_AddNumberToObject(generator, "step", config->step);
    cJSON_AddNumberToObject(generator, "period_ms", config->period_ms);
    return root;
}

static void ipv4_string(esp_ip4_addr_t address, char output[16])
{
    snprintf(output, 16, IPSTR, IP2STR(&address));
}

static bool parse_ipv4_string(const char *text, esp_ip4_addr_t *address)
{
    char canonical[16];
    if (esp_netif_str_to_ip4(text, address) != ESP_OK) {
        return false;
    }
    ipv4_string(*address, canonical);
    return strcmp(text, canonical) == 0;
}

/* Add the common network mode and IPv4 state fields to one JSON object. */
static void add_network_fields(cJSON *root, network_mode_t mode,
                               const esp_netif_ip_info_t *ipv4,
                               esp_ip4_addr_t dns)
{
    char text[16];
    cJSON_AddStringToObject(root, "mode",
                            mode == NETWORK_MODE_STATIC ? "static" : "dhcp");
    cJSON *ip = cJSON_AddObjectToObject(root, "ipv4");
    ipv4_string(ipv4->ip, text);
    cJSON_AddStringToObject(ip, "address", text);
    ipv4_string(ipv4->gw, text);
    cJSON_AddStringToObject(ip, "gateway", text);
    ipv4_string(ipv4->netmask, text);
    cJSON_AddStringToObject(ip, "netmask", text);
    ipv4_string(dns, text);
    cJSON_AddStringToObject(root, "dns", text);
}

/* Extract one finite JSON number; NaN/Infinity are never valid API values. */
static bool number_field(const cJSON *object, const char *name, double *value,
                         char *error, size_t error_size)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble)) {
        snprintf(error, error_size, "%s must be a finite number", name);
        return false;
    }
    *value = item->valuedouble;
    return true;
}

/* Validate as double before narrowing, preventing uint8/uint16 wraparound. */
static bool integer_field(const cJSON *object, const char *name,
                          unsigned int minimum, unsigned int maximum,
                          unsigned int *value, char *error, size_t error_size)
{
    double number;
    if (!number_field(object, name, &number, error, error_size)) {
        return false;
    }
    if (floor(number) != number || number < minimum || number > maximum) {
        snprintf(error, error_size, "%s must be an integer between %u and %u",
                 name, minimum, maximum);
        return false;
    }
    *value = (unsigned int)number;
    return true;
}

/* Copy a bounded JSON string into fixed storage, including its terminator. */
static bool string_field(const cJSON *object, const char *name,
                         char *destination, size_t destination_size,
                         char *error, size_t error_size)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsString(item) || item->valuestring == NULL ||
        strlen(item->valuestring) >= destination_size) {
        snprintf(error, error_size, "%s must be a string shorter than %u bytes",
                 name, (unsigned int)destination_size);
        return false;
    }
    snprintf(destination, destination_size, "%s", item->valuestring);
    return true;
}

/* Validate fields that are fixed by v1, such as table=input_registers. */
static bool exact_string(const cJSON *object, const char *name,
                         const char *expected, char *error, size_t error_size)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsString(item) || strcmp(item->valuestring, expected) != 0) {
        snprintf(error, error_size, "%s must be \"%s\"", name, expected);
        return false;
    }
    return true;
}

/* Translate public JSON spelling into the internal encoding enum. */
static bool parse_encoding_name(const char *name, tester_encoding_t *encoding)
{
    if (strcmp(name, "uint16") == 0) {
        *encoding = TESTER_ENCODING_UINT16;
    } else if (strcmp(name, "int16") == 0) {
        *encoding = TESTER_ENCODING_INT16;
    } else if (strcmp(name, "float32") == 0) {
        *encoding = TESTER_ENCODING_FLOAT32;
    } else {
        return false;
    }
    return true;
}

/*
 * Parse a strict full configuration into fixed C storage. Shape/type/bounds
 * are checked here; tester_config_validate performs cross-field semantics.
 */
static bool parse_config(const cJSON *root, tester_config_t *config,
                         char *error, size_t error_size)
{
    /* Each list is the complete allowed/required set for that object level. */
    static const char *const root_fields[] = {
        "schema_version", "modbus", "measurement", "generator",
    };
    static const char *const modbus_fields[] = {
        "port", "unit_id", "table", "function_code", "register_address", "register_count",
    };
    static const char *const measurement_fields[] = {
        "engineering_unit", "custom_unit_label", "minimum", "maximum", "encoding",
    };
    static const char *const encoding_fields[] = {
        "type", "scale", "offset", "byte_order", "word_order",
    };
    static const char *const generator_fields[] = {"mode", "step", "period_ms"};

    if (!exact_fields(root, root_fields, sizeof(root_fields) / sizeof(root_fields[0]),
                      "config", error, error_size)) {
        return false;
    }
    /* Zero-fill guarantees unused string bytes and enum defaults are defined. */
    memset(config, 0, sizeof(*config));
    unsigned int integer;
    if (!integer_field(root, "schema_version", 1, 1, &integer, error, error_size)) {
        return false;
    }
    config->schema_version = integer;

    const cJSON *modbus = cJSON_GetObjectItemCaseSensitive(root, "modbus");
    const cJSON *measurement = cJSON_GetObjectItemCaseSensitive(root, "measurement");
    const cJSON *generator = cJSON_GetObjectItemCaseSensitive(root, "generator");
    if (!cJSON_IsObject(modbus) || !cJSON_IsObject(measurement) ||
        !cJSON_IsObject(generator)) {
        snprintf(error, error_size, "modbus, measurement, and generator objects are required");
        return false;
    }
    if (!exact_fields(modbus, modbus_fields,
                      sizeof(modbus_fields) / sizeof(modbus_fields[0]),
                      "modbus", error, error_size) ||
        !exact_fields(measurement, measurement_fields,
                      sizeof(measurement_fields) / sizeof(measurement_fields[0]),
                      "measurement", error, error_size) ||
        !exact_fields(generator, generator_fields,
                      sizeof(generator_fields) / sizeof(generator_fields[0]),
                      "generator", error, error_size)) {
        return false;
    }
    if (!integer_field(modbus, "port", 1, 65535, &integer, error, error_size)) return false;
    config->modbus_port = (uint16_t)integer;
    if (!integer_field(modbus, "unit_id", 1, 247, &integer, error, error_size)) return false;
    config->unit_id = (uint8_t)integer;
    if (!exact_string(modbus, "table", "input_registers", error, error_size)) return false;
    if (!integer_field(modbus, "function_code", 4, 4, &integer, error, error_size)) return false;
    config->function_code = (uint8_t)integer;
    if (!integer_field(modbus, "register_address", 0, 65535, &integer, error, error_size)) return false;
    config->register_address = (uint16_t)integer;
    if (!integer_field(modbus, "register_count", 1, 2, &integer, error, error_size)) return false;
    config->register_count = (uint16_t)integer;

    if (!string_field(measurement, "engineering_unit", config->engineering_unit,
                      sizeof(config->engineering_unit), error, error_size) ||
        !string_field(measurement, "custom_unit_label", config->custom_unit_label,
                      sizeof(config->custom_unit_label), error, error_size) ||
        !number_field(measurement, "minimum", &config->minimum, error, error_size) ||
        !number_field(measurement, "maximum", &config->maximum, error, error_size)) {
        return false;
    }
    const cJSON *encoding = cJSON_GetObjectItemCaseSensitive(measurement, "encoding");
    if (!cJSON_IsObject(encoding)) {
        snprintf(error, error_size, "measurement.encoding object is required");
        return false;
    }
    if (!exact_fields(encoding, encoding_fields,
                      sizeof(encoding_fields) / sizeof(encoding_fields[0]),
                      "measurement.encoding", error, error_size)) {
        return false;
    }
    char name[24];
    if (!string_field(encoding, "type", name, sizeof(name), error, error_size) ||
        !parse_encoding_name(name, &config->encoding)) {
        snprintf(error, error_size, "encoding type must be uint16, int16, or float32");
        return false;
    }
    if (!number_field(encoding, "scale", &config->scale, error, error_size) ||
        !number_field(encoding, "offset", &config->offset, error, error_size) ||
        !string_field(encoding, "byte_order", name, sizeof(name), error, error_size)) {
        return false;
    }
    if (strcmp(name, "big") == 0) config->byte_order = TESTER_BYTE_ORDER_BIG;
    else if (strcmp(name, "little") == 0) config->byte_order = TESTER_BYTE_ORDER_LITTLE;
    else {
        snprintf(error, error_size, "byte_order must be big or little");
        return false;
    }
    if (!string_field(encoding, "word_order", name, sizeof(name), error, error_size)) return false;
    if (strcmp(name, "high_first") == 0) config->word_order = TESTER_WORD_ORDER_HIGH_FIRST;
    else if (strcmp(name, "low_first") == 0) config->word_order = TESTER_WORD_ORDER_LOW_FIRST;
    else {
        snprintf(error, error_size, "word_order must be high_first or low_first");
        return false;
    }

    if (!string_field(generator, "mode", name, sizeof(name), error, error_size)) return false;
    if (strcmp(name, "ramp") == 0) config->generator_mode = TESTER_GENERATOR_RAMP;
    else if (strcmp(name, "constant") == 0) config->generator_mode = TESTER_GENERATOR_CONSTANT;
    else if (strcmp(name, "manual") == 0) config->generator_mode = TESTER_GENERATOR_MANUAL;
    else if (strcmp(name, "sinusoidal") == 0) config->generator_mode = TESTER_GENERATOR_SINUSOIDAL;
    else {
        snprintf(error, error_size,
                 "generator mode must be ramp, constant, manual, or sinusoidal");
        return false;
    }
    if (!number_field(generator, "step", &config->step, error, error_size) ||
        !integer_field(generator, "period_ms", 100, 3600000,
                       &integer, error, error_size)) {
        return false;
    }
    config->period_ms = integer;
    /* Central validation covers scaling, width, address span, units, and mode. */
    return tester_config_validate(config, error, error_size);
}

/* Snapshot config/value together and build the live-value JSON response. */
static cJSON *value_json(void)
{
    tester_config_t config;
    double value;
    tester_state_get(&config, &value, NULL);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "value", value);
    cJSON_AddStringToObject(root, "engineering_unit", config.engineering_unit);
    cJSON_AddStringToObject(root, "custom_unit_label", config.custom_unit_label);
    cJSON_AddStringToObject(root, "mode", tester_generator_mode_name(config.generator_mode));
    return root;
}

/* Build the user-settable identity resource from a synchronized snapshot. */
static cJSON *identity_json(void)
{
    char identity[BOARD_IDENTITY_STORAGE_SIZE];
    board_identity_get(identity);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "identity", identity);
    return root;
}

/* Board recognition endpoint used by concurrent CIDR discovery. */
static esp_err_t info_handler(httpd_req_t *req)
{
    const esp_app_desc_t *description = esp_app_get_description();
    /* Ethernet MAC is stable and unique enough to identify boards in the lab. */
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_ETH);
    char board_id[18];
    snprintf(board_id, sizeof(board_id), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "device_type", API_DEVICE_TYPE);
    cJSON_AddStringToObject(root, "api_version", API_VERSION);
    cJSON_AddStringToObject(root, "firmware_version", description->version);
    cJSON_AddStringToObject(root, "board_id", board_id);
    char identity[BOARD_IDENTITY_STORAGE_SIZE];
    board_identity_get(identity);
    cJSON_AddStringToObject(root, "identity", identity);
    cJSON_AddStringToObject(root, "management_security", "unauthenticated_plaintext");
    cJSON *capabilities = cJSON_AddObjectToObject(root, "capabilities");
    cJSON_AddBoolToObject(capabilities, "fc01_read_coils", true);
    cJSON_AddBoolToObject(capabilities, "fc04_input_registers", true);
    cJSON_AddBoolToObject(capabilities, "fc05_write_single_coil", true);
    cJSON_AddBoolToObject(capabilities, "persistent_config", true);
    cJSON_AddBoolToObject(capabilities, "persistent_identity", true);
    cJSON_AddBoolToObject(capabilities, "persistent_network_config", true);
    cJSON *led = cJSON_AddObjectToObject(capabilities, "onboard_led");
    cJSON_AddNumberToObject(led, "coil_address", ONBOARD_LED_COIL_ADDRESS);
    cJSON_AddNumberToObject(led, "gpio", ONBOARD_LED_GPIO);
    cJSON_AddStringToObject(led, "on_color", "white");
    cJSON *rgb = cJSON_AddArrayToObject(led, "rgb");
    cJSON_AddItemToArray(rgb, cJSON_CreateNumber(ONBOARD_LED_ON_RED));
    cJSON_AddItemToArray(rgb, cJSON_CreateNumber(ONBOARD_LED_ON_GREEN));
    cJSON_AddItemToArray(rgb, cJSON_CreateNumber(ONBOARD_LED_ON_BLUE));
    cJSON *encodings = cJSON_AddArrayToObject(capabilities, "encodings");
    cJSON_AddItemToArray(encodings, cJSON_CreateString("uint16"));
    cJSON_AddItemToArray(encodings, cJSON_CreateString("int16"));
    cJSON_AddItemToArray(encodings, cJSON_CreateString("float32"));
    return send_json(req, "200 OK", root);
}

/* Return the user label independently of immutable board_id and tester config. */
static esp_err_t identity_get_handler(httpd_req_t *req)
{
    return send_json(req, "200 OK", identity_json());
}

/* Strictly validate and persist a complete identity resource replacement. */
static esp_err_t identity_put_handler(httpd_req_t *req)
{
    cJSON *root;
    if (read_json_body(req, false, &root) != ESP_OK) return ESP_OK;
    static const char *const identity_fields[] = {"identity"};
    char validation_error[160];
    bool valid = exact_fields(root, identity_fields, 1, "identity request",
                              validation_error, sizeof(validation_error));
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "identity");
    if (valid && !cJSON_IsString(item)) {
        snprintf(validation_error, sizeof(validation_error), "identity must be a string");
        valid = false;
    }
    if (valid) {
        valid = board_identity_validate(item->valuestring, validation_error,
                                        sizeof(validation_error));
    }
    if (!valid) {
        cJSON_Delete(root);
        return send_error(req, "422 Unprocessable Content", "invalid_identity",
                          validation_error);
    }
    esp_err_t err = board_identity_set(item->valuestring);
    cJSON_Delete(root);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "persistence_failed",
                          "identity could not be saved to NVS");
    }
    return send_json(req, "200 OK", identity_json());
}

/* Return the complete active persistent configuration resource. */
static esp_err_t config_get_handler(httpd_req_t *req)
{
    tester_config_t config;
    tester_config_get(&config, NULL);
    return send_json(req, "200 OK", config_json(&config));
}

/* Validate, persist, publish, and trigger safe Modbus close/rebind. */
static esp_err_t config_put_handler(httpd_req_t *req)
{
    cJSON *root;
    if (read_json_body(req, false, &root) != ESP_OK) return ESP_OK;
    tester_config_t config;
    char validation_error[192];
    bool valid = parse_config(root, &config, validation_error, sizeof(validation_error));
    cJSON_Delete(root);
    if (!valid) {
        return send_error(req, "422 Unprocessable Content", "invalid_config", validation_error);
    }
    esp_err_t err = tester_config_apply(&config);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "persistence_failed",
                          "configuration could not be saved to NVS");
    }
    /* Notification returns quickly; the socket-owner task performs rebind. */
    modbus_server_reconfigure();
    return send_json(req, "200 OK", config_json(&config));
}

/* Return saved mode together with the currently active address and DNS state. */
static esp_err_t network_get_handler(httpd_req_t *req)
{
    esp_netif_ip_info_t ipv4;
    esp_ip4_addr_t dns;
    esp_err_t err = network_config_get_runtime(&ipv4, &dns);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "internal_error",
                          "current Ethernet IPv4 state is unavailable");
    }
    cJSON *root = cJSON_CreateObject();
    add_network_fields(root, network_config_mode(), &ipv4, dns);
    return send_json(req, "200 OK", root);
}

/* Parse strict mode-specific network replacement bodies. */
static bool parse_network_config(const cJSON *root, network_config_t *config,
                                 char *error, size_t error_size)
{
    const cJSON *mode = cJSON_GetObjectItemCaseSensitive(root, "mode");
    if (!cJSON_IsString(mode)) {
        snprintf(error, error_size, "mode must be dhcp or static");
        return false;
    }
    memset(config, 0, sizeof(*config));
    config->schema_version = NETWORK_CONFIG_SCHEMA_VERSION;
    if (strcmp(mode->valuestring, "dhcp") == 0) {
        static const char *const fields[] = {"mode"};
        if (!exact_fields(root, fields, 1, "network request", error, error_size)) {
            return false;
        }
        config->mode = NETWORK_MODE_DHCP;
        return true;
    }
    if (strcmp(mode->valuestring, "static") != 0) {
        snprintf(error, error_size, "mode must be dhcp or static");
        return false;
    }

    static const char *const fields[] = {"mode", "ipv4", "dns"};
    static const char *const ipv4_fields[] = {"address", "gateway", "netmask"};
    if (!exact_fields(root, fields, 3, "network request", error, error_size)) {
        return false;
    }
    const cJSON *ipv4 = cJSON_GetObjectItemCaseSensitive(root, "ipv4");
    if (!cJSON_IsObject(ipv4) ||
        !exact_fields(ipv4, ipv4_fields, 3, "network request.ipv4",
                      error, error_size)) {
        if (!cJSON_IsObject(ipv4)) {
            snprintf(error, error_size, "ipv4 must be an object");
        }
        return false;
    }

    char address[16];
    char gateway[16];
    char netmask[16];
    char dns[16];
    if (!string_field(ipv4, "address", address, sizeof(address), error, error_size) ||
        !string_field(ipv4, "gateway", gateway, sizeof(gateway), error, error_size) ||
        !string_field(ipv4, "netmask", netmask, sizeof(netmask), error, error_size) ||
        !string_field(root, "dns", dns, sizeof(dns), error, error_size)) {
        return false;
    }
    if (!parse_ipv4_string(address, &config->ipv4.ip) ||
        !parse_ipv4_string(gateway, &config->ipv4.gw) ||
        !parse_ipv4_string(netmask, &config->ipv4.netmask) ||
        !parse_ipv4_string(dns, &config->dns)) {
        snprintf(error, error_size,
                 "address, gateway, netmask, and dns must be dotted-decimal IPv4 strings");
        return false;
    }
    config->mode = NETWORK_MODE_STATIC;
    return network_config_validate(config, error, error_size);
}

static void network_restart_callback(void *argument)
{
    (void)argument;
    esp_restart();
}

/* Persist next-boot mode, answer fully, then start a delayed restart timer. */
static esp_err_t network_put_handler(httpd_req_t *req)
{
    cJSON *body;
    if (read_json_body(req, false, &body) != ESP_OK) return ESP_OK;
    network_config_t config;
    char validation_error[192];
    bool valid = parse_network_config(body, &config, validation_error,
                                      sizeof(validation_error));
    cJSON_Delete(body);
    if (!valid) {
        return send_error(req, "422 Unprocessable Content", "invalid_network",
                          validation_error);
    }

    esp_timer_handle_t restart_timer;
    const esp_timer_create_args_t timer_args = {
        .callback = network_restart_callback,
        .name = "network_restart",
    };
    if (esp_timer_create(&timer_args, &restart_timer) != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "internal_error",
                          "could not schedule network restart");
    }
    esp_err_t err = network_config_save(&config);
    if (err != ESP_OK) {
        esp_timer_delete(restart_timer);
        return send_error(req, "500 Internal Server Error", "persistence_failed",
                          "network configuration could not be saved to NVS");
    }

    cJSON *response = cJSON_CreateObject();
    cJSON_AddStringToObject(response, "mode",
                            config.mode == NETWORK_MODE_STATIC ? "static" : "dhcp");
    if (config.mode == NETWORK_MODE_STATIC) {
        char text[16];
        cJSON *ipv4 = cJSON_AddObjectToObject(response, "ipv4");
        ipv4_string(config.ipv4.ip, text);
        cJSON_AddStringToObject(ipv4, "address", text);
        ipv4_string(config.ipv4.gw, text);
        cJSON_AddStringToObject(ipv4, "gateway", text);
        ipv4_string(config.ipv4.netmask, text);
        cJSON_AddStringToObject(ipv4, "netmask", text);
        ipv4_string(config.dns, text);
        cJSON_AddStringToObject(response, "dns", text);
    }
    cJSON *restart = cJSON_AddObjectToObject(response, "restart");
    cJSON_AddBoolToObject(restart, "scheduled", true);
    cJSON_AddNumberToObject(restart, "delay_ms", NETWORK_RESTART_DELAY_MS);
    if (config.mode == NETWORK_MODE_STATIC) {
        char address[16];
        char reconnect[80];
        ipv4_string(config.ipv4.ip, address);
        snprintf(reconnect, sizeof(reconnect), "http://%s:8080", address);
        cJSON_AddStringToObject(restart, "reconnect", reconnect);
    } else {
        cJSON_AddStringToObject(
            restart, "reconnect",
            "Discover the DHCP-assigned address, then reconnect on port 8080.");
    }

    err = send_json(req, "200 OK", response);
    if (err != ESP_OK) {
        esp_timer_delete(restart_timer);
        return err;
    }
    err = esp_timer_start_once(restart_timer,
                               (uint64_t)NETWORK_RESTART_DELAY_MS * 1000U);
    if (err != ESP_OK) {
        ESP_LOGE("management_api", "could not start network restart timer: %s",
                 esp_err_to_name(err));
        esp_timer_delete(restart_timer);
    }
    return ESP_OK;
}

/* Return current engineering value, unit, and active generator mode. */
static esp_err_t value_get_handler(httpd_req_t *req)
{
    return send_json(req, "200 OK", value_json());
}

/* Set one representable held value; ramp mode is rejected by state validation. */
static esp_err_t value_put_handler(httpd_req_t *req)
{
    cJSON *root;
    if (read_json_body(req, false, &root) != ESP_OK) return ESP_OK;
    double value;
    char validation_error[160];
    static const char *const value_fields[] = {"value"};
    bool valid = exact_fields(root, value_fields, 1, "value request",
                              validation_error, sizeof(validation_error)) &&
                 number_field(root, "value", &value, validation_error,
                              sizeof(validation_error));
    cJSON_Delete(root);
    if (!valid) {
        return send_error(req, "422 Unprocessable Content", "invalid_value", validation_error);
    }
    esp_err_t err = tester_value_set(value, true, validation_error,
                                     sizeof(validation_error));
    if (err == ESP_ERR_INVALID_ARG || err == ESP_ERR_INVALID_STATE) {
        return send_error(req, "422 Unprocessable Content", "invalid_value", validation_error);
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "persistence_failed",
                          "value could not be saved to NVS");
    }
    return send_json(req, "200 OK", value_json());
}

/*
 * Apply scoped state reset. An empty body means "all"; this resets tester state
 * and deliberately does not reboot the MCU or erase OTA partitions.
 */
static esp_err_t reset_handler(httpd_req_t *req)
{
    cJSON *root;
    if (read_json_body(req, true, &root) != ESP_OK) return ESP_OK;
    tester_reset_scope_t scope = TESTER_RESET_ALL;
    const char *scope_name = "all";
    if (root != NULL) {
        static const char *const reset_fields[] = {"scope"};
        char validation_error[96];
        if (!exact_fields(root, reset_fields, 1, "reset request",
                          validation_error, sizeof(validation_error))) {
            cJSON_Delete(root);
            return send_error(req, "422 Unprocessable Content", "invalid_reset",
                              validation_error);
        }
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "scope");
        if (!cJSON_IsString(item)) {
            cJSON_Delete(root);
            return send_error(req, "422 Unprocessable Content", "invalid_reset",
                              "scope must be config, value, or all");
        }
        if (strcmp(item->valuestring, "config") == 0) {
            scope = TESTER_RESET_CONFIG;
            scope_name = "config";
        } else if (strcmp(item->valuestring, "value") == 0) {
            scope = TESTER_RESET_VALUE;
            scope_name = "value";
        } else if (strcmp(item->valuestring, "all") == 0) {
            scope = TESTER_RESET_ALL;
            scope_name = "all";
        } else {
            cJSON_Delete(root);
            return send_error(req, "422 Unprocessable Content", "invalid_reset",
                              "scope must be config, value, or all");
        }
        cJSON_Delete(root);
    }
    esp_err_t err = tester_config_reset(scope);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "persistence_failed",
                          "reset state could not be saved to NVS");
    }
    /* Config reset may change the port/contract; value-only reset cannot. */
    if (scope != TESTER_RESET_VALUE) modbus_server_reconfigure();
    cJSON *response = cJSON_CreateObject();
    cJSON_AddStringToObject(response, "status", "reset");
    cJSON_AddStringToObject(response, "scope", scope_name);
    return send_json(req, "200 OK", response);
}

/* Combine persistent-state and socket-task snapshots into operational status. */
static esp_err_t status_handler(httpd_req_t *req)
{
    tester_config_t config;
    uint32_t revision;
    tester_config_get(&config, &revision);
    modbus_server_status_t modbus_status;
    modbus_server_get_status(&modbus_status);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "status", "ok");
    cJSON_AddNumberToObject(root, "uptime_ms", (double)(esp_timer_get_time() / 1000));
    cJSON_AddNumberToObject(root, "free_heap_bytes", esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "config_revision", revision);
    cJSON_AddBoolToObject(root, "network_ready", modbus_status.network_ready);
    cJSON *modbus = cJSON_AddObjectToObject(root, "modbus");
    cJSON_AddBoolToObject(modbus, "listening", modbus_status.listening);
    cJSON_AddNumberToObject(modbus, "port", config.modbus_port);
    cJSON_AddNumberToObject(modbus, "active_clients", modbus_status.active_clients);
    return send_json(req, "200 OK", root);
}

/* Keep unknown routes machine-readable instead of HTTPD's default text body. */
static esp_err_t not_found_handler(httpd_req_t *req, httpd_err_code_t error)
{
    (void)error;
    return send_error(req, "404 Not Found", "not_found", "unknown management route");
}

/* Register all 11 management operations on the shared port-8080 HTTP server. */
esp_err_t management_api_register(httpd_handle_t server)
{
    static const httpd_uri_t routes[] = {
        {.uri = "/api/v1/info", .method = HTTP_GET, .handler = info_handler},
        {.uri = "/api/v1/identity", .method = HTTP_GET, .handler = identity_get_handler},
        {.uri = "/api/v1/identity", .method = HTTP_PUT, .handler = identity_put_handler},
        {.uri = "/api/v1/config", .method = HTTP_GET, .handler = config_get_handler},
        {.uri = "/api/v1/config", .method = HTTP_PUT, .handler = config_put_handler},
        {.uri = "/api/v1/network", .method = HTTP_GET, .handler = network_get_handler},
        {.uri = "/api/v1/network", .method = HTTP_PUT, .handler = network_put_handler},
        {.uri = "/api/v1/value", .method = HTTP_GET, .handler = value_get_handler},
        {.uri = "/api/v1/value", .method = HTTP_PUT, .handler = value_put_handler},
        {.uri = "/api/v1/reset", .method = HTTP_POST, .handler = reset_handler},
        {.uri = "/api/v1/status", .method = HTTP_GET, .handler = status_handler},
    };
    /* Stop immediately if any route fails so ota_server_start can tear down. */
    for (size_t index = 0; index < sizeof(routes) / sizeof(routes[0]); index++) {
        esp_err_t err = httpd_register_uri_handler(server, &routes[index]);
        if (err != ESP_OK) return err;
    }
    return httpd_register_err_handler(server, HTTPD_404_NOT_FOUND,
                                      not_found_handler);
}
