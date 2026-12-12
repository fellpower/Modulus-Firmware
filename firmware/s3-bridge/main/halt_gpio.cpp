#include "halt_gpio.h"
#include "bridge_board.h"
#include "sdkconfig.h"

#include <atomic>

#include <driver/gpio.h>
#include <esp_log.h>

static const char *TAG = "halt_gpio";
static std::atomic<bool> s_asserted{false};
static int s_pin = -1;

/*
 * HALT_host is active LOW. It is left as an input while released, so the
 * host's pull-up holds it high and the pin is never driven at boot: setting
 * it up as an output first drove the reset default (low) for a moment, which
 * grblHAL saw as a HALT. Only asserting turns the output on.
 */
static void release_pin(int pin)
{
    gpio_config_t io = {};
    io.pin_bit_mask = (1ULL << pin);
    io.mode         = GPIO_MODE_INPUT;
    io.pull_up_en   = GPIO_PULLUP_ENABLE;   /* weak; the host provides the real pull-up */
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type    = GPIO_INTR_DISABLE;
    gpio_config(&io);
}

static void assert_pin(int pin)
{
    /* Level first, then the driver, so the pin goes straight from released to low. */
    gpio_set_level(static_cast<gpio_num_t>(pin), 0);
    gpio_set_direction(static_cast<gpio_num_t>(pin), GPIO_MODE_OUTPUT);
}

static void apply(int pin, bool assert)
{
    if (pin < 0) return;
    if (assert) assert_pin(pin);
    else release_pin(pin);
}

void halt_gpio_init(void)
{
    halt_gpio_rebind(bridge_board_get()->halt);
}

void halt_gpio_rebind(int pin)
{
    if (s_pin >= 0 && s_pin != pin) {
        gpio_reset_pin(static_cast<gpio_num_t>(s_pin));
    }
    s_pin = pin;
    apply(s_pin, s_asserted.load());
    ESP_LOGI(TAG, "HALT_host on GPIO%d (active LOW, input while released)", s_pin);
}

void halt_gpio_set(bool assert)
{
#if CONFIG_S3_BRIDGE_HOST_I2C
    /* I2C link: stop is sent as a grblHAL realtime character from the
     * pendant, so HALT_host stays released. Asserting it when the pendant
     * drops out may be added later. */
    (void)assert;
    return;
#endif
    s_asserted.store(assert, std::memory_order_relaxed);
    apply(s_pin, assert);
}

bool halt_gpio_is_asserted(void)
{
    return s_asserted.load(std::memory_order_relaxed);
}

int halt_gpio_pin(void)
{
    return s_pin;
}
