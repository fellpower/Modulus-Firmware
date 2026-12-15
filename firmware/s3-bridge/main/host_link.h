/*
 * Host link — the bridge's connection to the grblHAL controller.
 *
 * Selected at build time (Kconfig "Link to the grblHAL controller"); only
 * the selected link is compiled in:
 *   I2C  : i2c_link.cpp, I2C device + KPSTR strobe (grblHAL I2C stream).
 *          Expatria mini1 module default.
 *   UART : uart_link.cpp, full-duplex serial (TX/RX), other boards.
 *
 * host_link.cpp holds everything that does not depend on the link: the
 * batch / activity-LED settings, traffic counters, the `?` probe used by
 * `ping` and the Tab5 link test, and MPG activation. The ESP-NOW worker and
 * the USB shell only talk to grblHAL through this header.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "sdkconfig.h"
#if CONFIG_S3_BRIDGE_HOST_I2C
#include "i2c_link.h"
#else
#include "uart_link.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* grblHAL realtime commands: single bytes acted on immediately on receipt. */
static inline bool host_link_is_realtime(uint8_t c)
{
    return c == '?' || c == '!' || c == '~' || c == 0x18 || c >= 0x80;
}

/* Queue bytes for grblHAL over the active link. */
static inline void host_link_send(const uint8_t *data, size_t len)
{
#if CONFIG_S3_BRIDGE_HOST_I2C
    i2c_link_send(data, len);
#else
    uart_link_send(data, len);
#endif
}

static inline const char *host_link_name(void)
{
#if CONFIG_S3_BRIDGE_HOST_I2C
    return "I2C";
#else
    return "UART";
#endif
}

/* Load saved settings, set up the activity LEDs and start the active link. */
void     host_link_init(void);
bool     host_link_self_check(void);
/* Re-apply board pins (activity LEDs; UART pins on the UART link) after `board <id>`. */
void     host_link_apply_board(void);
void     host_link_reset_stats(void);

/* Send 0x8B to grblHAL: toggles MPG mode (switches only while Idle). */
void     host_link_mpg_toggle(void);

/* Values match mod_s3_uart_test_result_t in bridge_protocol.h (Tab5 wire). */
typedef enum {
    HOST_LINK_TEST_NOT_RUN = 0,
    HOST_LINK_TEST_GRBL_OK,
    HOST_LINK_TEST_DATA_UNRECOGNIZED,
    HOST_LINK_TEST_NO_RESPONSE,
    HOST_LINK_TEST_TX_ERROR,
    HOST_LINK_TEST_BUSY,
} host_link_test_result_t;

/* Send one `?` status query to grblHAL and classify the reply. */
host_link_test_result_t host_link_test_grbl(uint32_t timeout_ms);

/* Runtime tunables (persisted in NVS). batch_ms is the idle time after the
 * last byte from grblHAL before a batch is handed to ESP-NOW. */
uint32_t host_link_batch_ms(void);
void     host_link_set_batch_ms(uint32_t ms);
bool     host_link_led_enabled(void);
void     host_link_set_led_enabled(bool on);
/* Light both activity LEDs for `ms` (boot lamp test, shell `led test`). */
void     host_link_led_test(uint32_t ms);

uint32_t host_link_bytes_to_host(void);    /* bytes delivered to grblHAL */
uint32_t host_link_bytes_from_host(void);  /* bytes received from grblHAL */

/* Called by the link implementations only. */
void     host_link_note_to_host(size_t len);
void     host_link_note_from_host(const uint8_t *data, size_t len);
/* Data is waiting for grblHAL to collect it (I2C: KPSTR asserted). */
void     host_link_note_waiting(bool waiting);

/* Copy of everything grblHAL sends, for the USB shell `grbl` pass-through.
 * Implemented in main.cpp; a no-op unless pass-through is active. */
void     host_link_console_tap(const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
