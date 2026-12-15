#pragma once

#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *id;
    const char *vendor;
    const char *name;
    int uart_tx;  /* UART link to grblHAL, -1 if not used */
    int uart_rx;
    int led_tx;
    int led_rx;
    int led_on; /* 1 = active high */
    int halt;
    int rgb_gpio; /* onboard WS2812, -1 if absent */
    int i2c_sda;  /* I2C link to grblHAL, -1 if not wired */
    int i2c_scl;
    int kpstr;    /* KPSTR strobe to grblHAL (open-drain, active low) */
} bridge_board_t;

void bridge_board_init(void);
const bridge_board_t *bridge_board_get(void);
#if !CONFIG_S3_BRIDGE_HOST_I2C
int bridge_board_set(const char *id); /* 0 ok, -1 unknown */
void bridge_board_print_list(void);
#endif

#ifdef __cplusplus
}
#endif
