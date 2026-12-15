/*
 * Host link — link-neutral parts (see host_link.h).
 *
 * The UART and I2C links call host_link_note_to_host() when bytes have gone
 * to grblHAL and host_link_note_from_host() when bytes arrive from it, so
 * counters, activity LEDs, the `?` probe and the console tap behave the same
 * on either link.
 */
#include "host_link.h"
#include "bridge_board.h"
#include "bridge_config.h"
#include "bridge_nvs.h"
#include "espnow_link.h"

#include <atomic>

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static const char *TAG = "host_link";

static std::atomic<uint32_t> s_batch_ms{HOST_BATCH_MS_DEFAULT};
static std::atomic<bool>     s_led_en{true};

static std::atomic<uint32_t> s_bytes_to_host{0};
static std::atomic<uint32_t> s_bytes_from_host{0};

static std::atomic<bool>     s_probe_active{false};
static std::atomic<bool>     s_probe_any_data{false};
static std::atomic<bool>     s_probe_open{false};
static std::atomic<bool>     s_probe_valid{false};

/* ── Settings ───────────────────────────────────────────────────────────── */

static void load_settings(void)
{
    bridge_nvs_t nvs = bridge_nvs_open(NVS_READONLY);
    if (!nvs.ok) return;

    uint32_t batch = 0;
    if (nvs_get_u32(nvs.h, NVS_KEY_BATCH_MS, &batch) == ESP_OK && batch >= 1 && batch <= 20) {
        s_batch_ms.store(batch, std::memory_order_relaxed);
    }
    uint8_t led = 1;
    if (nvs_get_u8(nvs.h, NVS_KEY_LED_EN, &led) == ESP_OK) {
        s_led_en.store(led != 0, std::memory_order_relaxed);
    }
    bridge_nvs_close(&nvs);
}

static bool save_settings(void)
{
    bridge_nvs_t nvs = bridge_nvs_open(NVS_READWRITE);
    if (!nvs.ok) return false;
    esp_err_t err = nvs_set_u32(nvs.h, NVS_KEY_BATCH_MS, s_batch_ms.load(std::memory_order_relaxed));
    if (err == ESP_OK) {
        err = nvs_set_u8(nvs.h, NVS_KEY_LED_EN, s_led_en.load(std::memory_order_relaxed) ? 1 : 0);
    }
    if (err == ESP_OK) err = nvs_commit(nvs.h);
    bridge_nvs_close(&nvs);
    if (err != ESP_OK) ESP_LOGW(TAG, "save_settings: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

uint32_t host_link_batch_ms(void)
{
    return s_batch_ms.load(std::memory_order_relaxed);
}

void host_link_set_batch_ms(uint32_t ms)
{
    if (ms < 1) ms = 1;
    if (ms > 20) ms = 20;
    s_batch_ms.store(ms, std::memory_order_relaxed);
    save_settings();
}

/* ── Activity LEDs ──────────────────────────────────────────────────────
 * TX LED (mini1: LED_R, IO45): pulses on data to grblHAL, and stays lit
 *   while data is waiting for grblHAL to collect it (I2C: KPSTR asserted).
 * RX LED (mini1: LED_G, IO46): pulses on data from grblHAL.
 * Both light for LED_BOOT_TEST_MS at boot so a dead LED is obvious.
 * mini1 LEDs are active high (IO -> LED -> 1k -> GND). IO45/IO46 are
 * strapping pins; the LED pulls them low at reset, which is their default. */

static esp_timer_handle_t s_led_tx_timer = nullptr;
static esp_timer_handle_t s_led_rx_timer = nullptr;
static int s_led_tx = -1;
static int s_led_rx = -1;
static int s_led_on = 1;
static std::atomic<bool> s_tx_hold{false};

static void led_set(int pin, bool lit)
{
    if (pin < 0) return;
    gpio_set_level(static_cast<gpio_num_t>(pin), lit ? s_led_on : !s_led_on);
}

/* Resting state after a pulse: TX stays lit while data is waiting. */
static bool led_rest_lit(int pin)
{
    return pin == s_led_tx && s_led_en.load(std::memory_order_relaxed) &&
           s_tx_hold.load(std::memory_order_relaxed);
}

static void led_off_cb(void *arg)
{
    const int pin = static_cast<int>(reinterpret_cast<intptr_t>(arg));
    led_set(pin, led_rest_lit(pin));
}

static void led_pulse(int pin, esp_timer_handle_t timer)
{
    if (pin < 0 || !timer || !s_led_en.load(std::memory_order_relaxed)) return;
    led_set(pin, true);
    esp_timer_stop(timer);
    esp_timer_start_once(timer, LED_PULSE_US);
}

static void activity_led_release(void)
{
    if (s_led_tx_timer) {
        esp_timer_stop(s_led_tx_timer);
        esp_timer_delete(s_led_tx_timer);
        s_led_tx_timer = nullptr;
    }
    if (s_led_rx_timer) {
        esp_timer_stop(s_led_rx_timer);
        esp_timer_delete(s_led_rx_timer);
        s_led_rx_timer = nullptr;
    }
    if (s_led_tx >= 0) gpio_reset_pin(static_cast<gpio_num_t>(s_led_tx));
    if (s_led_rx >= 0 && s_led_rx != s_led_tx) gpio_reset_pin(static_cast<gpio_num_t>(s_led_rx));
    s_led_tx = -1;
    s_led_rx = -1;
}

static void activity_led_init(void)
{
    const bridge_board_t *b = bridge_board_get();
    activity_led_release();
    s_led_tx = b->led_tx;
    s_led_rx = b->led_rx;
    s_led_on = b->led_on;

    if (s_led_tx < 0 && s_led_rx < 0) {
        ESP_LOGI(TAG, "Activity LEDs: none on this board");
        return;
    }
    if (s_led_tx < 0) s_led_tx = s_led_rx;
    if (s_led_rx < 0) s_led_rx = s_led_tx;

    gpio_config_t io = {};
    io.intr_type    = GPIO_INTR_DISABLE;
    io.mode         = GPIO_MODE_OUTPUT;
    io.pin_bit_mask = (1ULL << s_led_tx) | (1ULL << s_led_rx);
    io.pull_up_en   = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    if (gpio_config(&io) != ESP_OK) {
        ESP_LOGE(TAG, "Activity LEDs: gpio_config failed for GPIO%d/%d", s_led_tx, s_led_rx);
    }
    led_set(s_led_tx, false);
    led_set(s_led_rx, false);

    esp_timer_create_args_t args = {};
    args.callback = led_off_cb;
    args.arg      = reinterpret_cast<void *>(static_cast<intptr_t>(s_led_tx));
    args.name     = "led_tx_off";
    if (esp_timer_create(&args, &s_led_tx_timer) != ESP_OK) s_led_tx_timer = nullptr;
    args.arg      = reinterpret_cast<void *>(static_cast<intptr_t>(s_led_rx));
    args.name     = "led_rx_off";
    if (esp_timer_create(&args, &s_led_rx_timer) != ESP_OK) s_led_rx_timer = nullptr;

    ESP_LOGI(TAG, "Activity LEDs: TX=GPIO%d RX=GPIO%d active-%s", s_led_tx, s_led_rx,
             s_led_on ? "high" : "low");
}

void host_link_led_test(uint32_t ms)
{
    if (s_led_tx < 0 && s_led_rx < 0) return;
    led_set(s_led_tx, true);
    led_set(s_led_rx, true);
    vTaskDelay(pdMS_TO_TICKS(ms));
    led_set(s_led_tx, led_rest_lit(s_led_tx));
    led_set(s_led_rx, false);
}

void host_link_note_waiting(bool waiting)
{
    s_tx_hold.store(waiting, std::memory_order_relaxed);
    if (!s_led_en.load(std::memory_order_relaxed)) return;
    /* Leave a running pulse alone; its timer applies the resting state. */
    if (s_led_tx_timer && esp_timer_is_active(s_led_tx_timer)) return;
    led_set(s_led_tx, waiting);
}

bool host_link_led_enabled(void)
{
    return s_led_en.load(std::memory_order_relaxed);
}

void host_link_set_led_enabled(bool on)
{
    s_led_en.store(on, std::memory_order_relaxed);
    led_set(s_led_tx, led_rest_lit(s_led_tx));
    led_set(s_led_rx, false);
    save_settings();
}

/* ── Traffic ────────────────────────────────────────────────────────────── */

void host_link_note_to_host(size_t len)
{
    if (len == 0) return;
    s_bytes_to_host.fetch_add(static_cast<uint32_t>(len), std::memory_order_relaxed);
    led_pulse(s_led_tx, s_led_tx_timer);
}

void host_link_note_from_host(const uint8_t *data, size_t len)
{
    if (!data || len == 0) return;
    s_bytes_from_host.fetch_add(static_cast<uint32_t>(len), std::memory_order_relaxed);
    if (s_probe_active.load(std::memory_order_acquire)) {
        s_probe_any_data.store(true, std::memory_order_release);
        bool open = s_probe_open.load(std::memory_order_relaxed);
        for (size_t i = 0; i < len; ++i) {
            if (data[i] == '<') open = true;
            else if (open && data[i] == '>') s_probe_valid.store(true, std::memory_order_release);
        }
        s_probe_open.store(open, std::memory_order_relaxed);
    }
    led_pulse(s_led_rx, s_led_rx_timer);
    host_link_console_tap(data, len);
}

uint32_t host_link_bytes_to_host(void)   { return s_bytes_to_host.load(std::memory_order_relaxed); }
uint32_t host_link_bytes_from_host(void) { return s_bytes_from_host.load(std::memory_order_relaxed); }

/* Bytes the active link failed to queue for grblHAL. */
static uint32_t send_failures(void)
{
#if CONFIG_S3_BRIDGE_HOST_I2C
    return i2c_link_drops();
#else
    return uart_link_tx_fails();
#endif
}

host_link_test_result_t host_link_test_grbl(uint32_t timeout_ms)
{
    if (!host_link_self_check()) return HOST_LINK_TEST_NOT_RUN;
    bool expected = false;
    if (!s_probe_active.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return HOST_LINK_TEST_BUSY;
    s_probe_any_data.store(false, std::memory_order_relaxed);
    s_probe_open.store(false, std::memory_order_relaxed);
    s_probe_valid.store(false, std::memory_order_relaxed);

    const uint32_t failures_before = send_failures();
    static const uint8_t status_query = '?';
    host_link_send(&status_query, 1);
    if (send_failures() != failures_before) {
        s_probe_active.store(false, std::memory_order_release);
        return HOST_LINK_TEST_TX_ERROR;
    }
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (esp_timer_get_time() < deadline && !s_probe_valid.load(std::memory_order_acquire))
        vTaskDelay(pdMS_TO_TICKS(20));
    const bool valid = s_probe_valid.load(std::memory_order_acquire);
    const bool any_data = s_probe_any_data.load(std::memory_order_acquire);
    s_probe_active.store(false, std::memory_order_release);
    if (valid) return HOST_LINK_TEST_GRBL_OK;
    if (any_data) return HOST_LINK_TEST_DATA_UNRECOGNIZED;
    return HOST_LINK_TEST_NO_RESPONSE;
}

void host_link_mpg_toggle(void)
{
    static const uint8_t mpg_toggle = 0x8B;
    host_link_send(&mpg_toggle, 1);
    ESP_LOGI(TAG, "Sent 0x8B - MPG mode activation request");
}

/* ── Lifecycle ──────────────────────────────────────────────────────────── */

void host_link_init(void)
{
    load_settings();
    activity_led_init();
    host_link_led_test(LED_BOOT_TEST_MS);
#if CONFIG_S3_BRIDGE_HOST_I2C
    i2c_link_init();
#else
    uart_link_init();
#endif
    espnow_start_inbound_worker();   /* Tab5 -> grblHAL */
    /*
     * 0x8B (MPG mode toggle) is NOT sent here. The Tab5 owns the MPG mode
     * lifecycle and sends it when it connects; the bridge is a relay.
     */
    ESP_LOGI(TAG, "%s link to grblHAL, batch %lu ms", host_link_name(),
             static_cast<unsigned long>(s_batch_ms.load(std::memory_order_relaxed)));
}

bool host_link_self_check(void)
{
#if CONFIG_S3_BRIDGE_HOST_I2C
    return i2c_link_self_check();
#else
    return uart_link_self_check();
#endif
}

void host_link_apply_board(void)
{
    activity_led_init();
#if !CONFIG_S3_BRIDGE_HOST_I2C
    uart_link_apply_board();
#endif
}

void host_link_reset_stats(void)
{
    s_bytes_to_host.store(0, std::memory_order_relaxed);
    s_bytes_from_host.store(0, std::memory_order_relaxed);
#if CONFIG_S3_BRIDGE_HOST_I2C
    i2c_link_reset_stats();
#else
    uart_link_reset_stats();
#endif
}
