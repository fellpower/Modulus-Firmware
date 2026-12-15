/*
 * ESP32-S3 ESP-NOW ↔ grblHAL bridge
 * ─────────────────────────────────────────────────────────────────────────
 * Pin maps live in bridge_board.cpp. USB shell `board` lists profiles;
 * `board <id>` saves pinout (ESP32-S3 image only).
 *
 *   Tab5 (ESP-NOW) ──► S3 ──► host link ──► grblHAL
 *   grblHAL ──► host link ──► S3 ──► Tab5
 *
 * The host link is I2C (mini1 module) or UART, chosen in Kconfig; see
 * host_link.h. Link-specific settings live in i2c_link.cpp / uart_link.cpp.
 */
#pragma once

#define ESPNOW_DEFAULT_CHANNEL   1
#define ESPNOW_MAX_PAYLOAD       1470
#define ESPNOW_QUEUE_DEPTH       24      /* Tab5 → grblHAL (keep commands) */
#define ESPNOW_OUTBOUND_DEPTH    16      /* grblHAL → Tab5 (drop oldest if full) */
#define ESPNOW_TX_LOCK_MS        200
#define ESPNOW_TX_WAIT_MS        200

/* Host link (either type) */
#define HOST_BATCH_MS_DEFAULT    2       /* idle time before a grblHAL batch goes to ESP-NOW */
#define LED_PULSE_US             80000
#define LED_BOOT_TEST_MS         500     /* both activity LEDs on at boot */

#define NVS_NAMESPACE            "s3uart"   /* historical name; kept so saved settings survive */
#define NVS_KEY_CHANNEL          "espnow_ch"
#define NVS_KEY_TAB5_MAC         "tab5_mac"
#define NVS_KEY_BATCH_MS         "batch_ms"
#define NVS_KEY_LED_EN           "led_en"
#define NVS_KEY_BOARD            "board"
#define NVS_KEY_BOARD_MAX        24
