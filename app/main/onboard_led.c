#include "onboard_led.h"

#include "led_strip.h"

static led_strip_handle_t strip;
static bool led_is_on;

esp_err_t onboard_led_init(void)
{
    if (strip != NULL) {
        return ESP_OK;
    }

    const led_strip_config_t strip_config = {
        .strip_gpio_num = ONBOARD_LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .flags.invert_out = false,
    };
    const led_strip_rmt_config_t rmt_config = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
        .mem_block_symbols = 64,
        .flags.with_dma = false,
    };
    esp_err_t err = led_strip_new_rmt_device(&strip_config, &rmt_config, &strip);
    if (err != ESP_OK) {
        strip = NULL;
        return err;
    }

    err = led_strip_clear(strip);
    if (err != ESP_OK) {
        led_strip_del(strip);
        strip = NULL;
        return err;
    }
    led_is_on = false;
    return ESP_OK;
}

esp_err_t onboard_led_set(bool on)
{
    if (strip == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err;
    if (on) {
        err = led_strip_set_pixel(strip, 0, ONBOARD_LED_ON_RED,
                                  ONBOARD_LED_ON_GREEN, ONBOARD_LED_ON_BLUE);
        if (err == ESP_OK) {
            err = led_strip_refresh(strip);
        }
    } else {
        err = led_strip_clear(strip);
    }
    if (err == ESP_OK) {
        led_is_on = on;
    }
    return err;
}

bool onboard_led_get(void)
{
    return led_is_on;
}
