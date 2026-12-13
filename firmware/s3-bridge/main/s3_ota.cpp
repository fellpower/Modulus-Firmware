#include "s3_ota.h"
#include "s3_ota_protocol.h"
#include "bridge_board.h"
#include "host_link.h"
#include "sdkconfig.h"

#include <cstdio>
#include <cstring>

#include <esp_app_desc.h>
#include <esp_app_format.h>
#include <esp_crc.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

static const char *TAG = "s3_ota";

typedef struct {
    uint8_t mac[6];
    uint16_t len;
    uint8_t bytes[MOD_S3_OTA_HEADER_SIZE + MOD_S3_OTA_DATA_MAX];
} ota_queue_item_t;

static QueueHandle_t s_queue;
static s3_ota_send_fn s_send;
static esp_ota_handle_t s_handle;
static const esp_partition_t *s_partition;
static uint32_t s_session;
static uint32_t s_expected_seq;
static uint32_t s_image_size;
static uint32_t s_written;
static uint32_t s_last_payload_crc;
static uint16_t s_last_payload_len;
static bool s_active;

#if !CONFIG_S3_BRIDGE_HOST_I2C
/* Tab5 UART-link configuration (UART host link builds only). */
static bool baud_valid(uint32_t baud)
{
    return baud == 115200 || baud == 230400 || baud == 460800 || baud == 921600;
}

static bool pin_reserved(int gpio)
{
    if (gpio == 0 || gpio == 19 || gpio == 20 || (gpio >= 26 && gpio <= 37) ||
        gpio == 45 || gpio == 46) return true;
    const bridge_board_t *board = bridge_board_get();
    return board && (gpio == board->led_tx || gpio == board->led_rx ||
                     gpio == board->halt || gpio == board->rgb_gpio);
}

static bool uart_config_valid(const mod_s3_uart_config_t *cfg)
{
    if (!cfg || cfg->tx_gpio == cfg->rx_gpio || !baud_valid(cfg->baud)) return false;
    if (!GPIO_IS_VALID_OUTPUT_GPIO(cfg->tx_gpio) || !GPIO_IS_VALID_GPIO(cfg->rx_gpio)) return false;
    return !pin_reserved(cfg->tx_gpio) && !pin_reserved(cfg->rx_gpio);
}

static_assert(GPIO_NUM_MAX <= 64, "S3 GPIO mask must cover every GPIO number");

static mod_s3_board_profile_id_t board_profile_id(void)
{
    const bridge_board_t *board = bridge_board_get();
    if (!board || !board->id) return MOD_S3_BOARD_UNKNOWN;
    if (strcmp(board->id, "mini1") == 0) return MOD_S3_BOARD_MINI1;
    if (strcmp(board->id, "ws-s3-zero") == 0) return MOD_S3_BOARD_WS_S3_ZERO;
    if (strcmp(board->id, "s3-supermini") == 0) return MOD_S3_BOARD_S3_SUPERMINI;
    if (strcmp(board->id, "qtpy-s3") == 0) return MOD_S3_BOARD_QTPY_S3;
    if (strcmp(board->id, "feather-s3") == 0) return MOD_S3_BOARD_FEATHER_S3;
    if (strcmp(board->id, "feather-s3-np") == 0) return MOD_S3_BOARD_FEATHER_S3_NP;
    if (strcmp(board->id, "xiao") == 0) return MOD_S3_BOARD_XIAO;
    if (strcmp(board->id, "xiao-plus") == 0) return MOD_S3_BOARD_XIAO_PLUS;
    if (strcmp(board->id, "um-feathers3") == 0) return MOD_S3_BOARD_UM_FEATHERS3;
    if (strcmp(board->id, "um-tinys3") == 0) return MOD_S3_BOARD_UM_TINYS3;
    if (strcmp(board->id, "s3-devkitm1") == 0) return MOD_S3_BOARD_S3_DEVKITM1;
    return MOD_S3_BOARD_UNKNOWN;
}

static void uart_gpio_masks(uint64_t *tx_mask, uint64_t *rx_mask)
{
    uint64_t tx = 0;
    uint64_t rx = 0;
    for (int gpio = 0; gpio < GPIO_NUM_MAX; ++gpio) {
        if (pin_reserved(gpio)) continue;
        const uint64_t bit = UINT64_C(1) << gpio;
        if (GPIO_IS_VALID_OUTPUT_GPIO(gpio)) tx |= bit;
        if (GPIO_IS_VALID_GPIO(gpio)) rx |= bit;
    }
    if (tx_mask) *tx_mask = tx;
    if (rx_mask) *rx_mask = rx;
}
#endif

static void reset_session(bool abort_flash)
{
    if (abort_flash && s_active) (void)esp_ota_abort(s_handle);
    s_handle = 0;
    s_partition = nullptr;
    s_session = 0;
    s_expected_seq = 0;
    s_image_size = 0;
    s_written = 0;
    s_last_payload_crc = 0;
    s_last_payload_len = 0;
    s_active = false;
}

static void send_reply(const uint8_t mac[6], const mod_s3_ota_packet_t *request,
                       mod_s3_ota_status_t status, mod_s3_uart_test_result_t test_result)
{
    if (!s_send || !request) return;
    mod_s3_ota_packet_t packet = {};
    packet.magic = MOD_S3_OTA_MAGIC;
    packet.version = MOD_S3_OTA_VERSION;
    packet.type = MOD_S3_OTA_REPLY;
    packet.session = request->session;
    packet.sequence = request->sequence;
    packet.value = s_written;
    mod_s3_ota_reply_t reply = {};
    reply.command = request->type;
    reply.status = status;
    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc) snprintf(reply.app_version, sizeof(reply.app_version), "%s", desc->version);
    reply.uart_test_result = test_result;   /* host link test, either link */
    packet.payload_len = offsetof(mod_s3_ota_reply_t, board_profile_id);
#if CONFIG_S3_BRIDGE_HOST_I2C
    /* No UART config on the I2C link: the Tab5 hides its UART settings. */
    reply.capabilities = MOD_S3_CAP_UART_TEST;
    reply.uart_tx_gpio = -1;
    reply.uart_rx_gpio = -1;
#else
    reply.capabilities = MOD_S3_CAP_UART_CONFIG | MOD_S3_CAP_UART_TEST;
    reply.uart_tx_gpio = (int8_t)uart_link_tx_gpio();
    reply.uart_rx_gpio = (int8_t)uart_link_rx_gpio();
    reply.uart_baud = uart_link_baud();
    if (request->type == MOD_S3_CTRL_GET_UART || request->type == MOD_S3_CTRL_SET_UART) {
        uint64_t tx_mask = 0;
        uint64_t rx_mask = 0;
        reply.board_profile_id = (uint8_t)board_profile_id();
        uart_gpio_masks(&tx_mask, &rx_mask);
        reply.uart_tx_gpio_mask = tx_mask;
        reply.uart_rx_gpio_mask = rx_mask;
        packet.payload_len = sizeof(reply);
    }
#endif
    memcpy(packet.payload, &reply, sizeof(reply));
    (void)s_send(mac, reinterpret_cast<const uint8_t *>(&packet),
                 MOD_S3_OTA_HEADER_SIZE + packet.payload_len);
}

static mod_s3_ota_status_t begin_update(const mod_s3_ota_packet_t *packet)
{
    if (s_active) reset_session(true);
    if (packet->value == 0) return MOD_S3_OTA_BAD_IMAGE;
    s_partition = esp_ota_get_next_update_partition(nullptr);
    if (!s_partition || packet->value > s_partition->size) return MOD_S3_OTA_BAD_IMAGE;
    const esp_err_t err = esp_ota_begin(s_partition, packet->value, &s_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin: %s", esp_err_to_name(err));
        reset_session(false);
        return MOD_S3_OTA_FLASH_ERROR;
    }
    s_active = true;
    s_session = packet->session;
    s_image_size = packet->value;
    s_expected_seq = 0;
    s_written = 0;
    ESP_LOGW(TAG, "OTA session %lu started (%lu bytes -> %s)",
             (unsigned long)s_session, (unsigned long)s_image_size, s_partition->label);
    return MOD_S3_OTA_OK;
}

static mod_s3_ota_status_t write_data(const mod_s3_ota_packet_t *packet)
{
    if (!s_active || packet->session != s_session)
        return MOD_S3_OTA_BAD_STATE;
    if (packet->payload_len == 0 || packet->payload_len > MOD_S3_OTA_DATA_MAX)
        return MOD_S3_OTA_BAD_PACKET;
    const uint32_t crc = esp_crc32_le(UINT32_MAX, packet->payload, packet->payload_len);
    if (crc != packet->payload_crc) return MOD_S3_OTA_BAD_PACKET;
    /* The host retries when an ESP-NOW reply is lost. Acknowledge the exact
     * previous block again without writing it twice. */
    if (s_expected_seq > 0 && packet->sequence == s_expected_seq - 1 &&
        packet->payload_len == s_last_payload_len && packet->payload_crc == s_last_payload_crc)
        return MOD_S3_OTA_OK;
    if (packet->sequence != s_expected_seq) return MOD_S3_OTA_BAD_STATE;
    if (s_written + packet->payload_len > s_image_size) return MOD_S3_OTA_BAD_PACKET;
    if (s_written == 0) {
        if (packet->payload_len < sizeof(esp_image_header_t)) return MOD_S3_OTA_BAD_IMAGE;
        const esp_image_header_t *header = reinterpret_cast<const esp_image_header_t *>(packet->payload);
        if (header->magic != ESP_IMAGE_HEADER_MAGIC || header->chip_id != ESP_CHIP_ID_ESP32S3)
            return MOD_S3_OTA_BAD_IMAGE;
    }
    const esp_err_t err = esp_ota_write(s_handle, packet->payload, packet->payload_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_write: %s", esp_err_to_name(err));
        reset_session(true);
        return MOD_S3_OTA_FLASH_ERROR;
    }
    s_written += packet->payload_len;
    s_last_payload_crc = packet->payload_crc;
    s_last_payload_len = packet->payload_len;
    s_expected_seq++;
    return MOD_S3_OTA_OK;
}

static mod_s3_ota_status_t finish_update(const mod_s3_ota_packet_t *packet)
{
    if (!s_active || packet->session != s_session || s_written != s_image_size)
        return MOD_S3_OTA_BAD_STATE;
    esp_err_t err = esp_ota_end(s_handle); /* validates the complete ESP image */
    s_active = false;
    if (err == ESP_OK) err = esp_ota_set_boot_partition(s_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA validation/activation: %s", esp_err_to_name(err));
        reset_session(false);
        return MOD_S3_OTA_BAD_IMAGE;
    }
    ESP_LOGW(TAG, "OTA image verified; restart command required to boot %s", s_partition->label);
    return MOD_S3_OTA_OK;
}

static void reboot_task(void *)
{
    vTaskDelay(pdMS_TO_TICKS(350));
    esp_restart();
}

static void ota_worker(void *)
{
    ota_queue_item_t item;
    for (;;) {
        if (xQueueReceive(s_queue, &item, portMAX_DELAY) != pdTRUE) continue;
        const mod_s3_ota_packet_t *packet = reinterpret_cast<const mod_s3_ota_packet_t *>(item.bytes);
        mod_s3_ota_status_t status = MOD_S3_OTA_OK;
        mod_s3_uart_test_result_t test_result = MOD_S3_UART_TEST_NOT_RUN;
        switch (packet->type) {
        case MOD_S3_OTA_PROBE:
            break;
        case MOD_S3_OTA_BEGIN:
            status = begin_update(packet);
            break;
        case MOD_S3_OTA_DATA:
            status = write_data(packet);
            break;
        case MOD_S3_OTA_END:
            status = finish_update(packet);
            break;
        case MOD_S3_OTA_ABORT:
            reset_session(true);
            break;
        case MOD_S3_OTA_REBOOT:
            send_reply(item.mac, packet, MOD_S3_OTA_OK, MOD_S3_UART_TEST_NOT_RUN);
            xTaskCreate(reboot_task, "s3_reboot", 2048, nullptr, 4, nullptr);
            continue;
#if CONFIG_S3_BRIDGE_HOST_I2C
        case MOD_S3_CTRL_GET_UART:
        case MOD_S3_CTRL_SET_UART:
            status = MOD_S3_OTA_BAD_PACKET;   /* no UART link in this build */
            break;
#else
        case MOD_S3_CTRL_GET_UART:
            break;
        case MOD_S3_CTRL_SET_UART: {
            if (packet->payload_len != sizeof(mod_s3_uart_config_t)) {
                status = MOD_S3_OTA_BAD_PACKET;
                break;
            }
            mod_s3_uart_config_t cfg = {};
            memcpy(&cfg, packet->payload, sizeof(cfg));
            if (!uart_config_valid(&cfg)) {
                status = MOD_S3_OTA_BAD_CONFIG;
                break;
            }
            if (!uart_link_reinit(cfg.baud, cfg.tx_gpio, cfg.rx_gpio))
                status = MOD_S3_OTA_NVS_ERROR;
            break;
        }
#endif
        case MOD_S3_CTRL_TEST_UART:   /* tests whichever host link is built in */
            test_result = static_cast<mod_s3_uart_test_result_t>(host_link_test_grbl(1500));
            break;
        default:
            status = MOD_S3_OTA_BAD_PACKET;
            break;
        }
        send_reply(item.mac, packet, status, test_result);
    }
}

void s3_ota_init(s3_ota_send_fn send_fn)
{
    s_send = send_fn;
    s_queue = xQueueCreate(4, sizeof(ota_queue_item_t));
    ESP_ERROR_CHECK(s_queue ? ESP_OK : ESP_ERR_NO_MEM);
    xTaskCreatePinnedToCore(ota_worker, "s3_ota", 6144, nullptr, 8, nullptr, 1);
    ESP_LOGI(TAG, "OTA receiver ready");
}

bool s3_ota_try_handle(const uint8_t src_mac[6], const uint8_t *data, size_t len)
{
    if (!src_mac || !data || len < MOD_S3_OTA_HEADER_SIZE || !s_queue) return false;
    const mod_s3_ota_packet_t *packet = reinterpret_cast<const mod_s3_ota_packet_t *>(data);
    if (packet->magic != MOD_S3_OTA_MAGIC) return false;
    if (packet->version != MOD_S3_OTA_VERSION || packet->payload_len > MOD_S3_OTA_DATA_MAX ||
        len != MOD_S3_OTA_HEADER_SIZE + packet->payload_len) {
        return true; /* OTA magic: consume malformed control traffic, never forward to grblHAL. */
    }
    ota_queue_item_t item = {};
    memcpy(item.mac, src_mac, 6);
    item.len = static_cast<uint16_t>(len);
    memcpy(item.bytes, data, len);
    if (xQueueSend(s_queue, &item, 0) != pdTRUE) {
        ESP_LOGW(TAG, "OTA queue full");
    }
    return true;
}
