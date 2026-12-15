/*
 * I2C link to grblHAL — the bridge is an I2C device, grblHAL is the host.
 *
 * Module -> grblHAL: bytes are queued here and KPSTR is pulled low. grblHAL
 *   reads 32-byte frames: [hdr][31 data], hdr bits 0-4 = COUNT, bit 5 = SEQ
 *   (toggled for every new frame), bit 6 = HALT (mirrors the HALT_host pin,
 *   informational), bit 7 = MORE data waiting. Realtime bytes go ahead
 *   of line data. At start-up KPSTR is asserted once with nothing queued
 *   (an empty frame, COUNT 0) to announce the device to grblHAL.
 * grblHAL -> module: grblHAL writes [COUNT][data...], COUNT 1-31.
 *   A single byte [0] (COUNT 0) is a repeat request, sent by grblHAL after a
 *   failed read: the next read returns the last frame again (same SEQ).
 *
 * Must match the grblHAL I2C stream plugin; see the wire-protocol spec.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define I2C_LINK_FRAME_SIZE   32
#define I2C_LINK_MAX_DATA     31
#define I2C_LINK_HDR_COUNT    0x1F
#define I2C_LINK_HDR_SEQ      0x20
#define I2C_LINK_HDR_HALT     0x40
#define I2C_LINK_HDR_MORE     0x80

/* Install the I2C slave on the board's SDA/SCL, configure KPSTR, start tasks. */
void     i2c_link_init(void);

/* Queue bytes for grblHAL to read. Realtime bytes jump the queue. */
void     i2c_link_send(const uint8_t *data, size_t len);

bool     i2c_link_self_check(void);
void     i2c_link_reset_stats(void);

uint8_t  i2c_link_addr(void);
int      i2c_link_sda_gpio(void);
int      i2c_link_scl_gpio(void);
int      i2c_link_kpstr_gpio(void);
bool     i2c_link_kpstr_asserted(void);
size_t   i2c_link_pending(void);        /* bytes waiting for grblHAL to read */
uint32_t i2c_link_frames_read(void);    /* frames grblHAL has read */
uint32_t i2c_link_frames_written(void); /* frames grblHAL has written */
uint32_t i2c_link_drops(void);          /* bytes dropped: queue full */
uint32_t i2c_link_bad_frames(void);     /* malformed writes from grblHAL */
uint32_t i2c_link_read_timeouts(void);  /* times grblHAL did not read within 250 ms */
uint32_t i2c_link_timeout_lost(void);   /* line bytes dropped by those timeouts */

#ifdef __cplusplus
}
#endif
