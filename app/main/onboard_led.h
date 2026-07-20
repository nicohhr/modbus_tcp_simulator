#pragma once

#include <stdbool.h>

#include "esp_err.h"

#define ONBOARD_LED_GPIO 21
#define ONBOARD_LED_COIL_ADDRESS 0
#define ONBOARD_LED_ON_RED 32
#define ONBOARD_LED_ON_GREEN 32
#define ONBOARD_LED_ON_BLUE 32

/* Initialize the Waveshare ESP32-S3-ETH WS2812 and explicitly turn it off. */
esp_err_t onboard_led_init(void);
/* Set the single onboard pixel to modest white or off. */
esp_err_t onboard_led_set(bool on);
/* Return the last state successfully sent to the LED. */
bool onboard_led_get(void);
