/*
 * UART link to grblHAL (see uart_link.h).
 *
 * TX path (Tab5 -> grblHAL):
 *   espnow on_recv -> inbound queue -> inbound_worker -> host_link_send() -> uart_link_send()
 *
 * RX path (grblHAL -> Tab5):
 *   UART ISR -> ring + event queue -> uart_rx_task (coalesce) -> outbound q -> ESP-NOW
 *
 * Coalesce: UART_DATA / idle timeout, then extra idle read up to UART_RX_BATCH_MAX.
 */
#include "uart_link.h"
#include "espnow_link.h"
#include "bridge_config.h"
#include "bridge_board.h"
#include "bridge_nvs.h"
#include "host_link.h"
#include "sdkconfig.h"

#include <atomic>
#include <cstdint>

#include <driver/uart.h>
#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

static const char* TAG = "uart";

#define UART_PORT_NUM            UART_NUM_1
#define UART_DEFAULT_BAUD        115200
#define UART_RTS_GPIO            (-1)
#define UART_CTS_GPIO            (-1)
#define UART_RX_BUF_SIZE         (16384)
#define UART_TX_BUF_SIZE         (4096)
#define UART_RX_BATCH_MAX        1470
#define UART_TX_WAIT_MS          100
#define UART_EVT_QUEUE_LEN       20

/* NVS keys (namespace NVS_NAMESPACE) */
#define NVS_KEY_BAUD             "uart_baud"
#define NVS_KEY_TX_GPIO          "uart_tx"
#define NVS_KEY_RX_GPIO          "uart_rx"

#if CONFIG_S3_BRIDGE_HOST_I2C
#error "uart_link.cpp is only built for the UART host link"
#endif

/* Pause must cover event wait (batch_ms) + idle coalesce (batch_ms). */
static constexpr uint32_t kReinitPauseMs = 80;

static uint32_t              s_baud     = UART_DEFAULT_BAUD;
static int                   s_tx_gpio  = 8;
static int                   s_rx_gpio  = 9;
static std::atomic<bool>     s_rx_paused{false};

static std::atomic<uint32_t> s_uart_tx_fails{0};
static std::atomic<uint32_t> s_rx_overruns{0};

static QueueHandle_t s_uart_evt = nullptr;

static bool save_config();

static void load_config()
{
    s_tx_gpio = bridge_board_get()->uart_tx;
    s_rx_gpio = bridge_board_get()->uart_rx;

    bridge_nvs_t nvs = bridge_nvs_open(NVS_READONLY);
    if (!nvs.ok) return;
    nvs_handle_t h = nvs.h;

    uint32_t baud = 0;
    if (nvs_get_u32(h, NVS_KEY_BAUD, &baud) == ESP_OK && baud > 0)
        s_baud = baud;

    bool migrated = false;
    char bid[NVS_KEY_BOARD_MAX] = {};
    size_t blen = sizeof(bid);
    const bool have_board = nvs_get_str(h, NVS_KEY_BOARD, bid, &blen) == ESP_OK;
    int32_t gpio = 0;
    const int def_tx = s_tx_gpio;
    const int def_rx = s_rx_gpio;
    if (nvs_get_i32(h, NVS_KEY_TX_GPIO, &gpio) == ESP_OK && gpio >= 0) {
        if (have_board && gpio == 17) { s_tx_gpio = def_tx; migrated = true; }
        else s_tx_gpio = static_cast<int>(gpio);
    }
    if (nvs_get_i32(h, NVS_KEY_RX_GPIO, &gpio) == ESP_OK && gpio >= 0) {
        if (have_board && gpio == 18) { s_rx_gpio = def_rx; migrated = true; }
        else s_rx_gpio = static_cast<int>(gpio);
    }

    bridge_nvs_close(&nvs);
    if (migrated) {
        ESP_LOGI(TAG, "Migrated UART GPIOs from WROOM defaults (17/18)");
        save_config();
    }
}

static bool save_config()
{
    bridge_nvs_t nvs = bridge_nvs_open(NVS_READWRITE);
    if (!nvs.ok) return false;
    esp_err_t err = nvs_set_u32(nvs.h, NVS_KEY_BAUD, s_baud);
    if (err == ESP_OK) err = nvs_set_i32(nvs.h, NVS_KEY_TX_GPIO, static_cast<int32_t>(s_tx_gpio));
    if (err == ESP_OK) err = nvs_set_i32(nvs.h, NVS_KEY_RX_GPIO, static_cast<int32_t>(s_rx_gpio));
    if (err == ESP_OK) err = nvs_commit(nvs.h);
    bridge_nvs_close(&nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "save_config: %s", esp_err_to_name(err));
    }
    return err == ESP_OK;
}

static void uart_install(uint32_t baud, int tx, int rx)
{
    s_uart_evt = nullptr;
    uart_driver_delete(UART_PORT_NUM);

    uart_config_t cfg = {};
    cfg.baud_rate = static_cast<int>(baud);
    cfg.data_bits = UART_DATA_8_BITS;
    cfg.parity = UART_PARITY_DISABLE;
    cfg.stop_bits = UART_STOP_BITS_1;
    cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    cfg.rx_flow_ctrl_thresh = 0;
    /* XTAL clock (40 MHz crystal) is decoupled from the APB bus.
     * UART_SCLK_DEFAULT (APB) can shift during WiFi TX bursts and
     * cause framing errors at 921600 baud. XTAL is rock-solid. */
    cfg.source_clk = UART_SCLK_XTAL;

    ESP_ERROR_CHECK(uart_param_config(UART_PORT_NUM, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(UART_PORT_NUM, tx, rx,
                                 UART_RTS_GPIO, UART_CTS_GPIO));
    ESP_ERROR_CHECK(uart_driver_install(UART_PORT_NUM,
                                        UART_RX_BUF_SIZE,
                                        UART_TX_BUF_SIZE,
                                        UART_EVT_QUEUE_LEN, &s_uart_evt, 0));

    ESP_LOGI(TAG, "UART%d  %lu baud  TX=GPIO%d  RX=GPIO%d",
             UART_PORT_NUM, static_cast<unsigned long>(baud), tx, rx);
}

static int uart_drain_rx(uint8_t* buf, int have, int cap)
{
    while (have < cap) {
        int got = uart_read_bytes(UART_PORT_NUM, buf + have,
                                  static_cast<uint32_t>(cap - have), 0);
        if (got <= 0) break;
        have += got;
    }
    return have;
}

static int uart_coalesce(uint8_t* buf, int cap, uint32_t idle_ms)
{
    int have = uart_drain_rx(buf, 0, cap);
    if (have <= 0) return 0;
    TickType_t idle = pdMS_TO_TICKS(idle_ms);
    if (idle < 1) idle = 1;
    while (have < cap) {
        int got = uart_read_bytes(UART_PORT_NUM, buf + have,
                                  static_cast<uint32_t>(cap - have), idle);
        if (got <= 0) break;
        have += got;
    }
    return have;
}

static void uart_rx_task(void* arg)
{
    (void)arg;
    uint8_t buf[UART_RX_BATCH_MAX];

    while (true) {
        while (s_rx_paused.load(std::memory_order_acquire)) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }

        espnow_flush_pending_ack();

        QueueHandle_t q = s_uart_evt;
        if (!q) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        const uint32_t batch_ms = host_link_batch_ms();
        uart_event_t ev = {};
        const BaseType_t got_ev = xQueueReceive(q, &ev, pdMS_TO_TICKS(batch_ms));

        if (s_rx_paused.load(std::memory_order_acquire)) {
            continue;
        }

        if (got_ev == pdTRUE) {
            if (ev.type == UART_FIFO_OVF || ev.type == UART_BUFFER_FULL) {
                s_rx_overruns.fetch_add(1, std::memory_order_relaxed);
                uart_flush_input(UART_PORT_NUM);
                xQueueReset(q);
                continue;
            }
            if (ev.type != UART_DATA) {
                continue;
            }
        } else {
            size_t avail = 0;
            if (uart_get_buffered_data_len(UART_PORT_NUM, &avail) != ESP_OK ||
                avail == 0) {
                continue;
            }
        }

        const int n = uart_coalesce(buf, static_cast<int>(sizeof(buf)), batch_ms);
        if (n <= 0) continue;

        host_link_note_from_host(buf, static_cast<size_t>(n));
        (void)espnow_queue_to_tab5(buf, static_cast<size_t>(n));

        /* A noisy/floating RX pin can keep UART_DATA ready continuously. This
         * task runs above the idle task, so yield for one tick after every
         * drained batch to keep the Core 1 watchdog fed under an RX storm. */
        vTaskDelay(1);
    }
}

void uart_link_send(const uint8_t* data, size_t len)
{
    if (len == 0 || !data) return;
    if (s_rx_paused.load(std::memory_order_acquire)) {
        s_uart_tx_fails.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    const int64_t deadline_us =
        esp_timer_get_time() + (int64_t)UART_TX_WAIT_MS * 1000;
    size_t off = 0;
    while (off < len) {
        if (s_rx_paused.load(std::memory_order_acquire)) {
            s_uart_tx_fails.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        size_t free_sz = 0;
        if (uart_get_tx_buffer_free_size(UART_PORT_NUM, &free_sz) != ESP_OK) {
            s_uart_tx_fails.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (free_sz == 0) {
            if (esp_timer_get_time() >= deadline_us) {
                s_uart_tx_fails.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            (void)uart_wait_tx_done(UART_PORT_NUM, pdMS_TO_TICKS(10));
            continue;
        }
        size_t chunk = len - off;
        if (chunk > free_sz) chunk = free_sz;
        const int n = uart_write_bytes(UART_PORT_NUM, data + off, chunk);
        if (n <= 0) {
            s_uart_tx_fails.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        off += static_cast<size_t>(n);
    }

    host_link_note_to_host(off);
}

bool uart_link_reinit(uint32_t baud, int tx_gpio, int rx_gpio)
{
    s_rx_paused.store(true, std::memory_order_release);
    vTaskDelay(pdMS_TO_TICKS(kReinitPauseMs));

    const uint32_t old_baud = s_baud;
    const int old_tx_gpio = s_tx_gpio;
    const int old_rx_gpio = s_rx_gpio;
    s_baud    = baud;
    s_tx_gpio = tx_gpio;
    s_rx_gpio = rx_gpio;
    if (!save_config()) {
        s_baud = old_baud;
        s_tx_gpio = old_tx_gpio;
        s_rx_gpio = old_rx_gpio;
        s_rx_paused.store(false, std::memory_order_release);
        return false;
    }
    uart_install(s_baud, s_tx_gpio, s_rx_gpio);

    s_rx_paused.store(false, std::memory_order_release);
    ESP_LOGI(TAG, "UART reconfigured: %lu baud TX=%d RX=%d",
             static_cast<unsigned long>(s_baud), s_tx_gpio, s_rx_gpio);
    return true;
}

void uart_link_init()
{
    load_config();
    uart_install(s_baud, s_tx_gpio, s_rx_gpio);

    /* RX task on Core 1 — UART drain stays off Wi-Fi core 0. Priority 8
     * beats ESP-NOW workers (6) so the 16 KB RX ring is emptied first. */
    /* uart_rx: 1470 B batch buffer + espnow_queue_to_tab5() (1.5 KB packet)
     * + ESP-NOW send path. 4 KB overflowed under heavy traffic. */
    xTaskCreatePinnedToCore(uart_rx_task, "uart_rx",
                            8192, NULL, 8, NULL, 1);
    ESP_LOGI(TAG, "UART%d ready %lu baud GPIO%d/%d",
             UART_PORT_NUM, static_cast<unsigned long>(s_baud), s_tx_gpio, s_rx_gpio);
}

int      uart_link_port()     { return UART_PORT_NUM; }
uint32_t uart_link_baud()     { return s_baud; }
int      uart_link_tx_gpio()  { return s_tx_gpio; }
int      uart_link_rx_gpio()  { return s_rx_gpio; }
uint32_t uart_link_tx_fails() { return s_uart_tx_fails.load(std::memory_order_relaxed); }
uint32_t uart_link_rx_overruns() { return s_rx_overruns.load(std::memory_order_relaxed); }

size_t uart_link_rx_buffered()
{
    size_t n = 0;
    if (uart_get_buffered_data_len(UART_PORT_NUM, &n) != ESP_OK) return 0;
    return n;
}

bool uart_link_self_check()
{
    if (!uart_is_driver_installed(UART_PORT_NUM)) return false;
    if (s_tx_gpio < 0 || s_rx_gpio < 0) return false;
    return true;
}

void uart_link_reset_stats()
{
    s_uart_tx_fails.store(0, std::memory_order_relaxed);
    s_rx_overruns.store(0, std::memory_order_relaxed);
}

void uart_link_apply_board(void)
{
    const bridge_board_t *b = bridge_board_get();
    uart_link_reinit(s_baud, b->uart_tx, b->uart_rx);
}
