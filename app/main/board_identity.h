#pragma once

/* Persistent user label kept separate from immutable MAC identity and tester state. */

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#define BOARD_IDENTITY_MAX_BYTES 63
#define BOARD_IDENTITY_STORAGE_SIZE (BOARD_IDENTITY_MAX_BYTES + 1)

/* Restore the identity from its dedicated NVS namespace; missing means empty. */
esp_err_t board_identity_init(void);
/* Validate the documented empty-or-label ASCII contract. */
bool board_identity_validate(const char *identity, char *error, size_t error_size);
/* Copy the current NUL-terminated identity into fixed-size caller storage. */
void board_identity_get(char identity[BOARD_IDENTITY_STORAGE_SIZE]);
/* Persist and publish a complete validated replacement identity. */
esp_err_t board_identity_set(const char *identity);
