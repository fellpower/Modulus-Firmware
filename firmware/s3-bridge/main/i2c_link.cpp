/*
 * I2C link to grblHAL — implementation. See i2c_link.h for the frame format.
 *
 * Module -> grblHAL (host reads):
 *   i2c_link_send() -> realtime / line stream buffers -> KPSTR low
 *   grblHAL addresses us for a read -> driver stretches SCL and calls
 *   on_request (ISR) -> tx task builds one 32-byte frame -> i2c_slave_write()
 *   releases the stretch -> KPSTR released once both buffers are empty.
 *
 * grblHAL -> module (host writes):
 *   on_receive (ISR, one call per write transaction) -> frame queue ->
 *   rx task strips COUNT, coalesces, -> ESP-NOW to Tab5 + USB console tap.
 */
#include "i2c_link.h"
#include "host_link.h"
#include "espnow_link.h"
#include "bridge_board.h"
#include "bridge_config.h"
#include "halt_gpio.h"
#include "sdkconfig.h"

#if !CONFIG_S3_BRIDGE_HOST_I2C
#error "i2c_link.cpp is only built for the I2C host link"
#endif

#include <atomic>
#include <cstring>

#include <driver/gpio.h>
#include <driver/i2c_slave.h>
#include <esp_attr.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/stream_buffer.h>
#include <freertos/task.h>

#ifndef CONFIG_S3_BRIDGE_I2C_ADDR
#define CONFIG_S3_BRIDGE_I2C_ADDR 0x4A
#endif

static const char *TAG = "i2c_link";

static constexpr size_t   kLineBufSize   = 2048;  /* line data waiting for grblHAL */
static constexpr size_t   kRtBufSize     = 64;    /* realtime bytes waiting */
static constexpr size_t   kRxQueueDepth  = 32;    /* write frames from grblHAL */
static constexpr size_t   kCoalesceMax   = 512;   /* grblHAL -> Tab5 batch size */
static constexpr uint32_t kSlaveWriteMs  = 10;
static constexpr uint32_t kReadTimeoutMs = 250;   /* KPSTR held this long unread: give up */
static constexpr uint32_t kRestrobeUs    = 100;   /* KPSTR released this long before re-assert */

typedef struct {
    uint8_t len;
    uint8_t data[I2C_LINK_FRAME_SIZE];
} rx_frame_t;

static i2c_slave_dev_handle_t s_dev = nullptr;
static StreamBufferHandle_t   s_line = nullptr;
static StreamBufferHandle_t   s_rt = nullptr;
static SemaphoreHandle_t      s_lock = nullptr;   /* guards both buffers + KPSTR */
static QueueHandle_t          s_rx_q = nullptr;
static TaskHandle_t           s_tx_task = nullptr;

static int s_sda = -1;
static int s_scl = -1;
static int s_kpstr = -1;
static std::atomic<bool> s_kpstr_low{false};

static std::atomic<uint32_t> s_frames_read{0};
static std::atomic<bool>     s_repeat{false};    /* grblHAL asked for the last frame again */
static uint8_t               s_last_frame[I2C_LINK_FRAME_SIZE];
static bool                  s_have_last = false;
static uint8_t               s_seq = 0;
static std::atomic<uint32_t> s_frames_written{0};
static std::atomic<uint32_t> s_drops{0};
static std::atomic<uint32_t> s_bad_frames{0};
static std::atomic<uint32_t> s_rx_q_drops{0};
static std::atomic<uint32_t> s_kpstr_since{0};    /* tick of the last assert or read */
static std::atomic<uint32_t> s_read_timeouts{0};
static std::atomic<uint32_t> s_timeout_lost{0};   /* line bytes dropped by read timeouts */

/* ── KPSTR ───────────────────────────────────────────────────────────────── */

/* Caller holds s_lock. */
static void kpstr_set_locked(bool assert)
{
    const bool was = s_kpstr_low.exchange(assert, std::memory_order_relaxed);
    if (assert && !was) s_kpstr_since.store(xTaskGetTickCount(), std::memory_order_relaxed);
    if (s_kpstr >= 0) gpio_set_level(static_cast<gpio_num_t>(s_kpstr), assert ? 0 : 1);
    if (was != assert) host_link_note_waiting(assert);
}

/* Caller holds s_lock. */
static size_t pending_locked(void)
{
    return xStreamBufferBytesAvailable(s_rt) + xStreamBufferBytesAvailable(s_line);
}

/* ── Module -> grblHAL ──────────────────────────────────────────────────── */

void i2c_link_send(const uint8_t *data, size_t len)
{
    if (!data || len == 0 || !s_lock) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t i = 0;
    while (i < len) {
        if (host_link_is_realtime(data[i])) {
            if (xStreamBufferSend(s_rt, &data[i], 1, 0) != 1) {
                s_drops.fetch_add(1, std::memory_order_relaxed);
            }
            i++;
            continue;
        }
        size_t run = 1;
        while (i + run < len && !host_link_is_realtime(data[i + run])) run++;
        const size_t sent = xStreamBufferSend(s_line, &data[i], run, 0);
        if (sent < run) s_drops.fetch_add(static_cast<uint32_t>(run - sent), std::memory_order_relaxed);
        i += run;
    }
    if (pending_locked() > 0 && !s_kpstr_low.load(std::memory_order_relaxed)) {
        /* KPSTR going low from idle: grblHAL is not reading now, so this is a
         * safe point to drop anything an aborted read left in the TX FIFO. */
        if (s_dev) (void)i2c_slave_reset_tx_fifo(s_dev);
        kpstr_set_locked(true);
    }
    xSemaphoreGive(s_lock);
}

static IRAM_ATTR bool on_request(i2c_slave_dev_handle_t, const i2c_slave_request_event_data_t *, void *)
{
    BaseType_t woken = pdFALSE;
    if (s_tx_task) vTaskNotifyGiveFromISR(s_tx_task, &woken);
    return woken == pdTRUE;
}

static void tx_task(void *)
{
    uint8_t frame[I2C_LINK_FRAME_SIZE];

    for (;;) {
        /* grblHAL is stretched while we are here, so keep this path short. */
        if (ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 0) continue;

        s_kpstr_since.store(xTaskGetTickCount(), std::memory_order_relaxed);  /* grblHAL is reading */

        size_t n = 0;
        bool more = false;

        if (s_repeat.exchange(false) && s_have_last) {
            /* grblHAL's last read failed: send that frame again, same SEQ and data,
             * MORE updated. grblHAL discards it if it did get it after all. */
            memcpy(frame, s_last_frame, sizeof(frame));
            xSemaphoreTake(s_lock, portMAX_DELAY);
            more = pending_locked() > 0;
            if (!more) kpstr_set_locked(false);
            xSemaphoreGive(s_lock);
            frame[0] = static_cast<uint8_t>((frame[0] & ~I2C_LINK_HDR_MORE) | (more ? I2C_LINK_HDR_MORE : 0));
            uint32_t written = 0;
            if (i2c_slave_write(s_dev, frame, sizeof(frame), &written, kSlaveWriteMs) != ESP_OK ||
                written != sizeof(frame)) {
                ESP_LOGW(TAG, "slave write %u/%u", (unsigned)written, (unsigned)sizeof(frame));
            }
            s_frames_read.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        memset(frame, 0, sizeof(frame));

        xSemaphoreTake(s_lock, portMAX_DELAY);
        n = xStreamBufferReceive(s_rt, frame + 1, I2C_LINK_MAX_DATA, 0);
        if (n < I2C_LINK_MAX_DATA) {
            n += xStreamBufferReceive(s_line, frame + 1 + n, I2C_LINK_MAX_DATA - n, 0);
        }
        more = pending_locked() > 0;
        if (!more) kpstr_set_locked(false);
        xSemaphoreGive(s_lock);

        frame[0] = static_cast<uint8_t>(n & I2C_LINK_HDR_COUNT);
        if (more) frame[0] |= I2C_LINK_HDR_MORE;
        if (halt_gpio_is_asserted()) frame[0] |= I2C_LINK_HDR_HALT;
        s_seq ^= I2C_LINK_HDR_SEQ;
        frame[0] |= s_seq;
        memcpy(s_last_frame, frame, sizeof(frame));
        s_have_last = true;

        /* No i2c_slave_reset_tx_fifo() here: it also resets the controller FSM,
         * which breaks the read grblHAL is stretched in. grblHAL always reads
         * whole frames (its probe included), so nothing is left behind. */
        uint32_t written = 0;
        if (i2c_slave_write(s_dev, frame, sizeof(frame), &written, kSlaveWriteMs) != ESP_OK ||
            written != sizeof(frame)) {
            ESP_LOGW(TAG, "slave write %u/%u", (unsigned)written, (unsigned)sizeof(frame));
        }

        s_frames_read.fetch_add(1, std::memory_order_relaxed);
        host_link_note_to_host(n);
    }
}

/* KPSTR held for kReadTimeoutMs without grblHAL reading: drop the waiting
 * line data and release KPSTR, so a stuck or missed strobe does not hold the
 * link forever. Realtime bytes (feed hold, reset, overrides) are kept and
 * KPSTR is pulsed for a fresh edge. Called from rx_task, which wakes at least
 * every 20 ms. */
static void check_read_timeout(void)
{
    if (!s_kpstr_low.load(std::memory_order_relaxed)) return;
    const TickType_t now = xTaskGetTickCount();
    if (now - s_kpstr_since.load(std::memory_order_relaxed) < pdMS_TO_TICKS(kReadTimeoutMs)) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_kpstr_low.load(std::memory_order_relaxed) ||
        xTaskGetTickCount() - s_kpstr_since.load(std::memory_order_relaxed) < pdMS_TO_TICKS(kReadTimeoutMs)) {
        xSemaphoreGive(s_lock);                     /* read meanwhile */
        return;
    }
    const size_t lost = xStreamBufferBytesAvailable(s_line);
    (void)xStreamBufferReset(s_line);
    const size_t rt = xStreamBufferBytesAvailable(s_rt);
    kpstr_set_locked(false);
    if (rt > 0) {
        esp_rom_delay_us(kRestrobeUs);
        if (s_dev) (void)i2c_slave_reset_tx_fifo(s_dev);
        kpstr_set_locked(true);                     /* fresh edge, restarts the timer */
    }
    xSemaphoreGive(s_lock);

    s_read_timeouts.fetch_add(1, std::memory_order_relaxed);
    s_timeout_lost.fetch_add(static_cast<uint32_t>(lost), std::memory_order_relaxed);
    ESP_LOGW(TAG, "grblHAL did not read for %lu ms: dropped %u bytes%s", (unsigned long)kReadTimeoutMs,
             (unsigned)lost, rt ? ", realtime bytes kept, KPSTR re-asserted" : "");
}

/* ── grblHAL -> module ──────────────────────────────────────────────────── */

static IRAM_ATTR bool on_receive(i2c_slave_dev_handle_t, const i2c_slave_rx_done_event_data_t *evt, void *)
{
    if (evt->length == 1 && evt->buffer[0] == 0) {   /* repeat request, see i2c_link.h */
        s_repeat.store(true, std::memory_order_relaxed);
        return false;
    }

    rx_frame_t f;
    const uint32_t len = evt->length > I2C_LINK_FRAME_SIZE ? I2C_LINK_FRAME_SIZE : evt->length;
    f.len = static_cast<uint8_t>(len);
    for (uint32_t i = 0; i < len; i++) f.data[i] = evt->buffer[i];

    BaseType_t woken = pdFALSE;
    if (xQueueSendFromISR(s_rx_q, &f, &woken) != pdTRUE) {
        s_rx_q_drops.fetch_add(1, std::memory_order_relaxed);
    }
    return woken == pdTRUE;
}

static void rx_task(void *)
{
    rx_frame_t f;
    uint8_t batch[kCoalesceMax];
    size_t have = 0;

    for (;;) {
        espnow_flush_pending_ack();
        check_read_timeout();
        const TickType_t wait = have ? pdMS_TO_TICKS(host_link_batch_ms()) : pdMS_TO_TICKS(20);
        if (xQueueReceive(s_rx_q, &f, wait ? wait : 1) == pdTRUE) {
            const uint8_t count = f.len ? f.data[0] : 0;
            if (f.len < 2 || count == 0 || count > I2C_LINK_MAX_DATA || count + 1u > f.len) {
                s_bad_frames.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            s_frames_written.fetch_add(1, std::memory_order_relaxed);
            host_link_note_from_host(f.data + 1, count);

            if (have + count > sizeof(batch)) {
                (void)espnow_queue_to_tab5(batch, have);
                have = 0;
            }
            memcpy(batch + have, f.data + 1, count);
            have += count;
            continue;
        }
        /* Idle for batch_ms: hand what we have to ESP-NOW. */
        if (have) {
            (void)espnow_queue_to_tab5(batch, have);
            have = 0;
        }
    }
}

/* ── Init / accessors ───────────────────────────────────────────────────── */

void i2c_link_init(void)
{
    const bridge_board_t *b = bridge_board_get();
    s_sda = b->i2c_sda;
    s_scl = b->i2c_scl;
    s_kpstr = b->kpstr;

    s_lock = xSemaphoreCreateMutex();
    s_line = xStreamBufferCreate(kLineBufSize, 1);
    s_rt = xStreamBufferCreate(kRtBufSize, 1);
    s_rx_q = xQueueCreate(kRxQueueDepth, sizeof(rx_frame_t));
    if (!s_lock || !s_line || !s_rt || !s_rx_q) {
        ESP_LOGE(TAG, "out of memory");
        return;
    }

    if (s_sda < 0 || s_scl < 0 || s_kpstr < 0) {
        ESP_LOGE(TAG, "board %s has no I2C/KPSTR pins; I2C link disabled", b->id);
        return;
    }

    /* KPSTR: open-drain, released (high via host pull-up) until data waits. */
    gpio_config_t io = {};
    io.mode = GPIO_MODE_OUTPUT_OD;
    io.pin_bit_mask = 1ULL << s_kpstr;
    gpio_config(&io);
    gpio_set_level(static_cast<gpio_num_t>(s_kpstr), 1);

    xTaskCreatePinnedToCore(tx_task, "i2c_tx", 3072, nullptr, 9, &s_tx_task, 1);
    /* i2c_rx: 512 B batch + frame + espnow_queue_to_tab5 (1.5 KB packet) +
     * console tap / ESP-NOW ACK send. 4 KB overflowed under a running job. */
    xTaskCreatePinnedToCore(rx_task, "i2c_rx", 8192, nullptr, 8, nullptr, 1);

    i2c_slave_config_t cfg = {};
    cfg.i2c_port = -1;
    cfg.sda_io_num = static_cast<gpio_num_t>(s_sda);
    cfg.scl_io_num = static_cast<gpio_num_t>(s_scl);
    cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    cfg.send_buf_depth = 256;
    cfg.receive_buf_depth = 256;
    cfg.slave_addr = CONFIG_S3_BRIDGE_I2C_ADDR;
    cfg.addr_bit_len = I2C_ADDR_BIT_LEN_7;
    cfg.flags.enable_internal_pullup = 1; /* weak; host board provides the real pull-ups */

    esp_err_t err = i2c_new_slave_device(&cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_slave_device: %s", esp_err_to_name(err));
        s_dev = nullptr;
        return;
    }
    i2c_slave_event_callbacks_t cbs = {};
    cbs.on_request = on_request;
    cbs.on_receive = on_receive;
    err = i2c_slave_register_event_callbacks(s_dev, &cbs, nullptr);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register callbacks: %s", esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "I2C device 0x%02X SDA=GPIO%d SCL=GPIO%d KPSTR=GPIO%d",
             CONFIG_S3_BRIDGE_I2C_ADDR, s_sda, s_scl, s_kpstr);

    /* Announce: assert KPSTR once with nothing queued, so grblHAL reads an
     * empty frame (COUNT 0). grblHAL only writes to the I2C stream while it
     * considers the device connected, and that is set by a successful
     * transfer: without this, after a module reset grblHAL stays silent
     * until the pendant sends something. tx_task releases KPSTR again. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_kpstr_low.load(std::memory_order_relaxed)) {
        (void)i2c_slave_reset_tx_fifo(s_dev);
        kpstr_set_locked(true);
    }
    xSemaphoreGive(s_lock);
}

bool i2c_link_self_check(void)
{
    return s_dev != nullptr && s_tx_task != nullptr;
}

void i2c_link_reset_stats(void)
{
    s_frames_read.store(0, std::memory_order_relaxed);
    s_frames_written.store(0, std::memory_order_relaxed);
    s_drops.store(0, std::memory_order_relaxed);
    s_bad_frames.store(0, std::memory_order_relaxed);
    s_rx_q_drops.store(0, std::memory_order_relaxed);
    s_read_timeouts.store(0, std::memory_order_relaxed);
    s_timeout_lost.store(0, std::memory_order_relaxed);
}

uint8_t  i2c_link_addr(void)           { return CONFIG_S3_BRIDGE_I2C_ADDR; }
int      i2c_link_sda_gpio(void)       { return s_sda; }
int      i2c_link_scl_gpio(void)       { return s_scl; }
int      i2c_link_kpstr_gpio(void)     { return s_kpstr; }
bool     i2c_link_kpstr_asserted(void) { return s_kpstr_low.load(std::memory_order_relaxed); }
uint32_t i2c_link_frames_read(void)    { return s_frames_read.load(std::memory_order_relaxed); }
uint32_t i2c_link_frames_written(void) { return s_frames_written.load(std::memory_order_relaxed); }
uint32_t i2c_link_drops(void)          { return s_drops.load(std::memory_order_relaxed); }
uint32_t i2c_link_read_timeouts(void) { return s_read_timeouts.load(std::memory_order_relaxed); }
uint32_t i2c_link_timeout_lost(void)  { return s_timeout_lost.load(std::memory_order_relaxed); }
uint32_t i2c_link_bad_frames(void)
{
    return s_bad_frames.load(std::memory_order_relaxed) + s_rx_q_drops.load(std::memory_order_relaxed);
}

size_t i2c_link_pending(void)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const size_t n = pending_locked();
    xSemaphoreGive(s_lock);
    return n;
}
