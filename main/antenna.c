#include "antenna.h"

#include <stdint.h>

#include "driver/gpio.h"
#include "esp_log.h"

#include "settings.h"

static const char *TAG = "antenna";

#define PINS ((1ULL << ZBC_ANTENNA_POWER_GPIO) | (1ULL << ZBC_ANTENNA_SELECT_GPIO))

bool antenna_pin(int gpio)
{
    return settings_antenna() != ZBC_ANTENNA_NONE &&
           (gpio == ZBC_ANTENNA_POWER_GPIO || gpio == ZBC_ANTENNA_SELECT_GPIO);
}

void antenna_apply(void)
{
    /* Pins never driven are never touched: on another board they are somebody
     * else's, and this runs at every boot. */
    static bool   s_driven;
    const uint8_t a = settings_antenna();
    gpio_config_t io = { .pin_bit_mask = PINS, .mode = GPIO_MODE_DISABLE };
    if (a != ZBC_ANTENNA_NONE) {
        /* The levels first, so neither pin is ever driven the wrong way. */
        gpio_set_level(ZBC_ANTENNA_SELECT_GPIO, a == ZBC_ANTENNA_XIAO_EXTERNAL);
        gpio_set_level(ZBC_ANTENNA_POWER_GPIO, 0);
        io.mode = GPIO_MODE_OUTPUT;
    } else if (!s_driven) {
        return;
    }
    const esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "the antenna switch's pins: %s", esp_err_to_name(err));
        return;
    }
    s_driven = a != ZBC_ANTENNA_NONE;
}
