/*
 * ESP32-S3 ESP-NOW ↔ grblHAL bridge - app entry and USB Serial/JTAG shell.
 * The link to grblHAL (UART or I2C) is behind host_link.h; `help` lists commands.
 */
#include "bridge_config.h"
#include "bridge_board.h"
#include "espnow_link.h"
#include "host_link.h"
#include "halt_gpio.h"
#include "status_rgb.h"

#include <nvs_flash.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <esp_ota_ops.h>
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <esp_core_dump.h>
#include <driver/usb_serial_jtag.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cstdio>
#include <cstring>
#include <strings.h>
#include <cstdlib>
#include <cstdarg>
#include <atomic>
#include <esp_log.h>

static int shell_printf(const char* format, ...)
{
    char buf[768];
    va_list args;
    va_start(args, format);
    const int needed = vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);
    if (needed <= 0) return needed;
    const size_t count = static_cast<size_t>(needed) < sizeof(buf)
                             ? static_cast<size_t>(needed)
                             : sizeof(buf) - 1;
    return usb_serial_jtag_write_bytes(buf, count, pdMS_TO_TICKS(100));
}

#define printf shell_printf

/* `grbl` pass-through: USB console <-> grblHAL over the host link. */
static constexpr uint8_t kPassthroughExit = 0x1D;   /* Ctrl-] */
static std::atomic<bool> s_passthrough{false};

extern "C" void host_link_console_tap(const uint8_t* data, size_t len)
{
    if (!s_passthrough.load(std::memory_order_relaxed) || !data || len == 0) return;
    (void)usb_serial_jtag_write_bytes(data, len, pdMS_TO_TICKS(20));
}

#if CONFIG_S3_BRIDGE_HOST_I2C
static vprintf_like_t s_console_vprintf = nullptr;

/* ESP_LOG output: UART0 console as usual, plus the USB shell unless the
 * `grbl` pass-through owns it. Never blocks on USB (no host attached). */
static int log_vprintf(const char* fmt, va_list args)
{
    va_list copy;
    va_copy(copy, args);
    const int n = s_console_vprintf ? s_console_vprintf(fmt, args) : 0;
    if (!s_passthrough.load(std::memory_order_relaxed)) {
        char line[160];
        const int len = vsnprintf(line, sizeof(line), fmt, copy);
        if (len > 0) {
            size_t end = static_cast<size_t>(len) < sizeof(line) ? static_cast<size_t>(len)
                                                                   : sizeof(line) - 1;
            if (end > 0 && line[end - 1] == '\n') {
                (void)usb_serial_jtag_write_bytes(line, end - 1, 0);
                (void)usb_serial_jtag_write_bytes("\r\n", 2, 0);
            } else {
                (void)usb_serial_jtag_write_bytes(line, end, 0);
            }
        }
    }
    va_end(copy);
    return n;
}
#endif

static bool print_boot_self_check()
{
    bool espnow_ok = espnow_self_check();
    bool host_ok = host_link_self_check();
    bool all_ok = espnow_ok && host_ok;
    ESP_LOGI("main", "self-check ESP-NOW=%s %s=%s",
             espnow_ok ? "PASS" : "FAIL", host_link_name(), host_ok ? "PASS" : "FAIL");
    return all_ok;
}

static void print_link_health()
{
    const char* mac = espnow_tab5_mac_str();
    uint32_t fails = espnow_fail_count();
    uint32_t drops = espnow_inbound_drops();
    uint32_t pending = espnow_inbound_pending();
    uint32_t odrops = espnow_outbound_drops();
    uint32_t owait = espnow_outbound_pending();
#if CONFIG_S3_BRIDGE_HOST_I2C
    const uint32_t link_errs = i2c_link_drops() + i2c_link_bad_frames() + i2c_link_read_timeouts();
#else
    const uint32_t link_errs = uart_link_rx_overruns() + uart_link_tx_fails();
#endif
    const char* health = "OK";

    if (strcmp(mac, "not seen yet") == 0) {
        health = "WAIT - no Tab5 peer yet";
    } else if (fails > 100 || drops > 50 || link_errs > 0 ||
               pending > (ESPNOW_QUEUE_DEPTH / 2)) {
        health = link_errs > 0 ? "FAULT - grblHAL link errors (see below)"
                               : "FAULT - check channel / power / Tab5";
    } else if (fails > 0 || drops > 0 || odrops > 0 || pending > 8 || owait > 8) {
        health = "DEGRADED";
    }

    printf("  Link health      : %s\r\n", health);
    if (espnow_tx_count() > 0) {
        uint32_t pct = (fails * 100U) / (espnow_tx_count() + fails);
        printf("  ESP-NOW fail rate: %lu%% (%lu ok / %lu fail)\r\n",
               (unsigned long)pct,
               (unsigned long)espnow_tx_count(),
               (unsigned long)fails);
    }
    printf("  Inbound queue    : %lu waiting, %lu drops\r\n",
           (unsigned long)pending, (unsigned long)drops);
    printf("  Outbound queue   : %lu waiting, %lu drops (oldest)\r\n",
           (unsigned long)owait, (unsigned long)odrops);
#if CONFIG_S3_BRIDGE_HOST_I2C
    printf("  Waiting for host : %u bytes (KPSTR %s)\r\n", (unsigned)i2c_link_pending(),
           i2c_link_kpstr_asserted() ? "asserted" : "released");
    if (i2c_link_drops() > 0) {
        printf("  I2C queue drops  : %lu bytes (grblHAL not reading)\r\n",
               (unsigned long)i2c_link_drops());
    }
    if (i2c_link_bad_frames() > 0) {
        printf("  I2C bad frames   : %lu\r\n", (unsigned long)i2c_link_bad_frames());
    }
    if (i2c_link_read_timeouts() > 0) {
        printf("  Read timeouts    : %lu, %lu bytes lost (grblHAL did not read in 250 ms)\r\n",
               (unsigned long)i2c_link_read_timeouts(), (unsigned long)i2c_link_timeout_lost());
    }
#else
    printf("  UART RX buffered : %u bytes\r\n", (unsigned)uart_link_rx_buffered());
    if (uart_link_rx_overruns() > 0) {
        printf("  UART RX overrun  : %lu (FIFO/ring)\r\n",
               (unsigned long)uart_link_rx_overruns());
    }
    if (uart_link_tx_fails() > 0) {
        printf("  UART TX fails    : %lu\r\n", (unsigned long)uart_link_tx_fails());
    }
#endif
}

static void print_status()
{
    const bridge_board_t *b = bridge_board_get();
    printf("\r\n=== Modulus S3 bridge: ESP-NOW <-> %s <-> grblHAL ===\r\n", host_link_name());
    printf("  Board            : %s  [%s]  %s\r\n", b->id, b->vendor, b->name);
    print_link_health();
    printf("  ESP-NOW channel  : %d\r\n",    espnow_get_channel());
    printf("  Tab5 MAC         : %s\r\n",    espnow_tab5_mac_str());
    printf("  ESP-NOW RX pkts  : %lu\r\n",   (unsigned long)espnow_rx_count());
    printf("  ESP-NOW TX pkts  : %lu\r\n",   (unsigned long)espnow_tx_count());
    printf("  ESP-NOW TX fails : %lu\r\n",   (unsigned long)espnow_fail_count());
#if CONFIG_S3_BRIDGE_HOST_I2C
    printf("  Host link        : I2C device 0x%02X\r\n", i2c_link_addr());
    printf("  I2C SDA/SCL GPIO : %d / %d\r\n", i2c_link_sda_gpio(), i2c_link_scl_gpio());
    printf("  KPSTR            : GPIO%d\r\n", i2c_link_kpstr_gpio());
    printf("  Frames read/wrtn : %lu / %lu (by grblHAL)\r\n",
           (unsigned long)i2c_link_frames_read(), (unsigned long)i2c_link_frames_written());
    printf("  Drops / bad frms : %lu / %lu\r\n",
           (unsigned long)i2c_link_drops(), (unsigned long)i2c_link_bad_frames());
    printf("  Read timeouts    : %lu (%lu bytes lost)\r\n",
           (unsigned long)i2c_link_read_timeouts(), (unsigned long)i2c_link_timeout_lost());
#else
    printf("  Host link        : UART%d\r\n", uart_link_port());
    printf("  UART baud        : %lu\r\n",   (unsigned long)uart_link_baud());
    printf("  UART TX/RX GPIO  : %d / %d\r\n", uart_link_tx_gpio(), uart_link_rx_gpio());
#endif
    printf("  Batch trigger    : %lu ms (grblHAL -> Tab5 idle coalesce)\r\n",
           (unsigned long)host_link_batch_ms());
    if (b->led_tx < 0) {
        printf("  Activity LEDs    : n/a (no GPIO LED on this board)\r\n");
    } else {
        printf("  Activity LEDs    : %s\r\n",
               host_link_led_enabled() ? "on" : "off (type 'led on')");
        if (b->led_tx == b->led_rx) {
            printf("  Activity LED     : GPIO%d (%s)\r\n", b->led_tx,
                   b->led_on ? "active high" : "active low");
        } else {
            printf("  LED to grblHAL   : GPIO%d (lit while data waits)\r\n", b->led_tx);
            printf("  LED from grblHAL : GPIO%d\r\n", b->led_rx);
        }
    }
    printf("  HALT_host        : GPIO%d (%s)\r\n", halt_gpio_pin(),
           halt_gpio_is_asserted() ? "ASSERTED" : "released");
    printf("  Bytes -> grblHAL : %lu\r\n",   (unsigned long)host_link_bytes_to_host());
    printf("  Bytes <- grblHAL : %lu\r\n",   (unsigned long)host_link_bytes_from_host());
    printf("================================\r\n\r\n");
}

static void print_help()
{
    printf("\r\nCommands:\r\n");
    printf("  channel <1-13>               - ESP-NOW channel (live apply)\r\n");
#if !CONFIG_S3_BRIDGE_HOST_I2C
    printf("  baud <115200|230400|460800|921600>  - UART link baud rate\r\n");
    printf("  txgpio <n>                   - UART link TX GPIO (board default %d)\r\n",
           bridge_board_get()->uart_tx);
    printf("  rxgpio <n>                   - UART link RX GPIO (board default %d)\r\n",
           bridge_board_get()->uart_rx);
    printf("  board                        - list boards (grouped by vendor)\r\n");
    printf("  board <id>                   - set pinout (saved)\r\n");
#endif
    printf("  grbl                         - talk to grblHAL from this console ('exit' or Ctrl-] leaves)\r\n");
    printf("  ping                         - %s link test: send ? to grblHAL (not ESP-NOW)\r\n",
           host_link_name());
    printf("  mpg                          - send 0x8B: toggle grblHAL MPG mode\r\n");
    printf("  batchms <1-20>               - grblHAL->ESP-NOW idle coalesce (ms)\r\n");
    printf("  led on|off|test              - activity LEDs (test: both on for 2 s)\r\n");
    printf("  stats reset                  - clear traffic / fail counters\r\n");
    printf("  status                       - config, counters, link health\r\n");
    printf("  diag                         - copyable build/crash/link diagnostics\r\n");
    printf("  trace on|off                 - live 2 s ESP-NOW channel/link log\r\n");
    printf("  log                          - print saved ~2 min link history\r\n");
    printf("  log clear                    - clear saved link history\r\n");
    printf("  coredump clear               - erase saved crash image after collection\r\n");
    printf("  help                         - this list\r\n\r\n");
}

static void print_diag()
{
    const esp_app_desc_t *app = esp_app_get_description();
    uint8_t primary = 0;
    wifi_second_chan_t secondary = WIFI_SECOND_CHAN_NONE;
    (void)esp_wifi_get_channel(&primary, &secondary);
    printf("\r\n=== MODULUS S3 DIAGNOSTICS ===\r\n");
    printf("  App version       : %s\r\n", app ? app->version : "unknown");
    printf("  ELF SHA256        : ");
    if (app) for (unsigned i = 0; i < sizeof(app->app_elf_sha256); ++i) printf("%02x", app->app_elf_sha256[i]);
    printf("\r\n  Board             : %s\r\n", bridge_board_get()->id);
    printf("  Reset reason      : %d\r\n", (int)esp_reset_reason());
    size_t core_addr = 0;
    size_t core_size = 0;
    const esp_err_t core_rc = esp_core_dump_image_get(&core_addr, &core_size);
    if (core_rc == ESP_OK) {
        printf("  Saved coredump    : yes, address 0x%08x, %u bytes\r\n",
               (unsigned)core_addr, (unsigned)core_size);
    } else {
        printf("  Saved coredump    : no\r\n");
    }
    printf("  Uptime            : %llu ms\r\n", (unsigned long long)(esp_timer_get_time() / 1000));
    printf("  Heap free/min     : %u / %u bytes\r\n", (unsigned)esp_get_free_heap_size(),
           (unsigned)esp_get_minimum_free_heap_size());
    printf("  Radio channel     : %u\r\n", (unsigned)primary);
    printf("  Channel hunting   : %s\r\n", espnow_channel_hunting() ? "yes" : "no");
    printf("  Last link age     : %lu ms\r\n", (unsigned long)espnow_last_link_age_ms());
    printf("  Last RX/TX-ok age : %lu / %lu ms\r\n", (unsigned long)espnow_last_rx_age_ms(),
           (unsigned long)espnow_last_tx_ok_age_ms());
    printf("  Tab5 MAC          : %s\r\n", espnow_tab5_mac_str());
    printf("  RX/TX/fail        : %lu / %lu / %lu\r\n", (unsigned long)espnow_rx_count(),
           (unsigned long)espnow_tx_count(), (unsigned long)espnow_fail_count());
    printf("  All radio RX      : %lu (includes probes/control)\r\n",
           (unsigned long)espnow_air_rx_count());
    printf("  Queue in/out/drop : %lu / %lu / %lu+%lu\r\n",
           (unsigned long)espnow_inbound_pending(), (unsigned long)espnow_outbound_pending(),
           (unsigned long)espnow_inbound_drops(), (unsigned long)espnow_outbound_drops());
#if CONFIG_S3_BRIDGE_HOST_I2C
    printf("  Host link         : I2C 0x%02X SDA/SCL/KPSTR GPIO%d/%d/%d\r\n", i2c_link_addr(),
           i2c_link_sda_gpio(), i2c_link_scl_gpio(), i2c_link_kpstr_gpio());
    printf("  I2C frames r/w    : %lu / %lu, drops %lu, bad %lu\r\n",
           (unsigned long)i2c_link_frames_read(), (unsigned long)i2c_link_frames_written(),
           (unsigned long)i2c_link_drops(), (unsigned long)i2c_link_bad_frames());
#else
    printf("  Host link         : UART %lu baud TX/RX GPIO%d/GPIO%d\r\n",
           (unsigned long)uart_link_baud(), uart_link_tx_gpio(), uart_link_rx_gpio());
    printf("  UART overrun/fail : %lu / %lu\r\n", (unsigned long)uart_link_rx_overruns(),
           (unsigned long)uart_link_tx_fails());
#endif
    printf("  Host bytes to/from: %lu / %lu\r\n", (unsigned long)host_link_bytes_to_host(),
           (unsigned long)host_link_bytes_from_host());
    printf("=== END DIAGNOSTICS ===\r\n");
}

static void handle_command(const char* line)
{
    char cmd[32] = {};
    char arg[32] = {};
    sscanf(line, "%31s %31s", cmd, arg);

    if (strcmp(cmd, "status") == 0) {
        print_status();

    } else if (strcmp(cmd, "diag") == 0) {
        print_diag();

    } else if (strcmp(cmd, "coredump") == 0) {
        if (strcmp(arg, "clear") == 0) {
            const esp_err_t rc = esp_core_dump_image_erase();
            printf("  Saved coredump erase: %s\r\n", esp_err_to_name(rc));
        } else {
            printf("  Use: coredump clear\r\n");
            return;
        }

    } else if (strcmp(cmd, "help") == 0) {
        print_help();

    } else if (strcmp(cmd, "channel") == 0) {
        int ch = atoi(arg);
        if (ch < 1 || ch > 13) {
            printf("  Error: channel must be 1-13\r\n");
            return;
        }
        if (espnow_set_channel((uint8_t)ch)) {
            printf("  Channel set to %d; old link proof cleared, 5 s verify window\r\n", ch);
        } else {
            printf("  Error: failed to apply channel %d\r\n", ch);
        }

    } else if (strcmp(cmd, "trace") == 0) {
        if (strcmp(arg, "on") == 0) {
            espnow_trace_set(true);
            printf("  Live link trace on (one line every 2 s)\r\n");
        } else if (strcmp(arg, "off") == 0) {
            espnow_trace_set(false);
            printf("  Live link trace off\r\n");
        } else {
            printf("  Use: trace on|off (currently %s)\r\n",
                   espnow_trace_enabled() ? "on" : "off");
        }

    } else if (strcmp(cmd, "log") == 0) {
        if (strcmp(arg, "clear") == 0) {
            espnow_log_clear();
            printf("  Link history cleared\r\n");
        } else {
            espnow_log_print();
        }

#if !CONFIG_S3_BRIDGE_HOST_I2C
    } else if (strcmp(cmd, "baud") == 0 || strcmp(cmd, "txgpio") == 0 ||
               strcmp(cmd, "rxgpio") == 0) {
        uint32_t baud = uart_link_baud();
        int tx = uart_link_tx_gpio();
        int rx = uart_link_rx_gpio();
        if (strcmp(cmd, "baud") == 0) {
            baud = (uint32_t)atol(arg);
            if (baud != 115200 && baud != 230400 && baud != 460800 && baud != 921600) {
                printf("  Error: supported rates: 115200 / 230400 / 460800 / 921600\r\n");
                return;
            }
        } else {
            const int gpio = atoi(arg);
            if (gpio < 0 || gpio > 48) {
                printf("  Error: invalid GPIO number\r\n");
                return;
            }
            if (cmd[0] == 't') tx = gpio; else rx = gpio;
        }
        if (!uart_link_reinit(baud, tx, rx)) {
            printf("  Error: could not save UART settings\r\n");
            return;
        }
        printf("  UART link: %lu baud, TX=GPIO%d RX=GPIO%d\r\n", (unsigned long)baud, tx, rx);

    } else if (strcmp(cmd, "board") == 0) {
        if (arg[0] == '\0') {
            bridge_board_print_list();
        } else {
            int rc = bridge_board_set(arg);
            if (rc == -1) {
                printf("  Unknown id '%s' — type 'board' for the list\r\n", arg);
                return;
            }
        }

#endif
    } else if (strcmp(cmd, "ping") == 0) {
        /* Host link only - does not exercise Tab5 / ESP-NOW */
        const uint8_t probe = '?';
        const uint32_t before = host_link_bytes_from_host();
        host_link_send(&probe, 1);
        printf("  Sent '?' to grblHAL over %s (not the ESP-NOW path)...\r\n", host_link_name());
        vTaskDelay(pdMS_TO_TICKS(500));
        const uint32_t delta = host_link_bytes_from_host() - before;
        if (delta > 0) {
            printf("  grblHAL replied: %lu byte(s) received\r\n", (unsigned long)delta);
        } else {
#if CONFIG_S3_BRIDGE_HOST_I2C
            printf("  No response - check SDA=GPIO%d SCL=GPIO%d KPSTR=GPIO%d wiring, address 0x%02X and the grblHAL I2C stream plugin\r\n",
                   i2c_link_sda_gpio(), i2c_link_scl_gpio(), i2c_link_kpstr_gpio(), i2c_link_addr());
#else
            printf("  No response - check wiring (TX=GPIO%d -> grblHAL RX, RX=GPIO%d <- grblHAL TX) and baud (%lu)\r\n",
                   uart_link_tx_gpio(), uart_link_rx_gpio(), (unsigned long)uart_link_baud());
#endif
        }

    } else if (strcmp(cmd, "grbl") == 0) {
        printf("  grblHAL pass-through over %s. Lines are sent on Enter;\r\n", host_link_name());
        printf("  ? ! ~ and Ctrl-X go immediately. Type 'exit' (or Ctrl-]) to return here.\r\n");
        s_passthrough.store(true, std::memory_order_relaxed);
        return;   /* no "> " prompt while passing through */

    } else if (strcmp(cmd, "mpg") == 0) {
        host_link_mpg_toggle();
        printf("  Sent 0x8B - MPG mode toggle (grblHAL switches only while Idle)\r\n");

    } else if (strcmp(cmd, "batchms") == 0) {
        int ms = atoi(arg);
        if (ms < 1 || ms > 20) {
            printf("  Error: batchms must be 1-20\r\n");
            return;
        }
        host_link_set_batch_ms((uint32_t)ms);
        printf("  Batch trigger set to %d ms\r\n", ms);

    } else if (strcmp(cmd, "led") == 0) {
        if (strcmp(arg, "on") == 0) {
            host_link_set_led_enabled(true);
            printf("  Activity LEDs on\r\n");
        } else if (strcmp(arg, "off") == 0) {
            host_link_set_led_enabled(false);
            printf("  Activity LEDs off\r\n");
        } else if (strcmp(arg, "test") == 0) {
            printf("  Both activity LEDs on for 2 s\r\n");
            host_link_led_test(2000);
        } else {
            printf("  Error: use 'led on', 'led off' or 'led test'\r\n");
            return;
        }

    } else if (strcmp(cmd, "stats") == 0) {
        if (strcmp(arg, "reset") == 0) {
            espnow_reset_stats();
            host_link_reset_stats();
            printf("  Traffic / fail counters cleared\r\n");
        } else {
            printf("  Use: stats reset\r\n");
            return;
        }

    } else if (cmd[0] != '\0') {
        printf("  Unknown command '%s' - type 'help'\r\n", cmd);
    }
    printf("> ");
    fflush(stdout);
}

/* `exit` alone on a line (any case, surrounding spaces ignored). */
static bool is_exit_line(const uint8_t* line, int len)
{
    while (len > 0 && line[len - 1] == ' ') len--;
    int i = 0;
    while (i < len && line[i] == ' ') i++;
    return len - i == 4 && strncasecmp(reinterpret_cast<const char*>(line + i), "exit", 4) == 0;
}

static void shell_task(void* arg)
{
    char line[64];
    int  pos = 0;
    uint8_t gline[256];   /* grbl pass-through line (grblHAL max is 256) */
    int  gpos = 0;

    printf("\r\nModulus S3 bridge ready (%s, %s link to grblHAL). Type 'status' or 'help'.\r\n",
           bridge_board_get()->id, host_link_name());
    printf("> ");
    fflush(stdout);

    while (1) {
        uint8_t byte = 0;
        if (usb_serial_jtag_read_bytes(&byte, 1, pdMS_TO_TICKS(20)) != 1) continue;
        const int ch = byte;

        if (s_passthrough.load(std::memory_order_relaxed)) {
            if (ch == kPassthroughExit) {
                s_passthrough.store(false, std::memory_order_relaxed);
                gpos = 0;
                printf("\r\n[grbl pass-through off]\r\n> ");
            } else if (host_link_is_realtime(byte)) {
                host_link_send(&byte, 1);           /* realtime: send now */
            } else if (ch == '\r' || ch == '\n') {
                if (gpos == 0 && ch == '\n') continue; /* LF after CR */
                printf("\r\n");
                if (is_exit_line(gline, gpos)) {    /* grblHAL has no `exit` */
                    s_passthrough.store(false, std::memory_order_relaxed);
                    gpos = 0;
                    printf("[grbl pass-through off]\r\n> ");
                    continue;
                }
                gline[gpos++] = '\n';
                host_link_send(gline, gpos);
                gpos = 0;
            } else if ((ch == 127 || ch == 8) && gpos > 0) {
                gpos--;
                printf("\b \b");
            } else if (ch >= 0x20 && gpos < (int)(sizeof(gline) - 1)) {
                gline[gpos++] = byte;
                (void)usb_serial_jtag_write_bytes(&byte, 1, pdMS_TO_TICKS(20));
            }
            continue;
        }

        if (ch == '\r' || ch == '\n') {
            if (pos == 0) {
                /* Most terminals send CRLF.  The CR already executed the
                 * command; silently ignore the following LF instead of
                 * flooding the console with a second help/menu block. */
                continue;
            }
            line[pos] = '\0';
            pos = 0;
            printf("\r\n");
            handle_command(line);
        } else if ((ch == 127 || ch == 8) && pos > 0) {
            /* Backspace */
            pos--;
            printf("\b \b");
            fflush(stdout);
        } else if (ch >= 0x20 && pos < (int)(sizeof(line) - 1)) {
            line[pos++] = (char)ch;
            const uint8_t echo = (uint8_t)ch;
            (void)usb_serial_jtag_write_bytes(&echo, 1, pdMS_TO_TICKS(20));
            fflush(stdout);
        }
    }
}

// ── app_main ─────────────────────────────────────────────────────────────────
extern "C" void app_main()
{
    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t usb_cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
        usb_cfg.tx_buffer_size = 2048;
        usb_cfg.rx_buffer_size = 512;
        ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb_cfg));
    }

    /* NVS - must initialise before any component reads settings */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* Board profile first: the log policy and host-link pins depend on it. */
    bridge_board_init();

#if CONFIG_S3_BRIDGE_HOST_I2C
    /* mini1: the IDF console is UART0 on the J2 programming header. Mirror
     * log lines to the native USB port too, which is where the shell is. */
    s_console_vprintf = esp_log_set_vprintf(log_vprintf);
#else
    /* Other boards: a CH343 USB-serial console can stop draining while Wi-Fi
     * starts, so background logging is off; use `diag` / `trace` instead. */
    esp_log_level_set("*", ESP_LOG_NONE);
#endif

    /* Default event loop - required by esp_wifi/esp_now */
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_netif_init());

    /* Initialise ESP-NOW link first (WiFi STA, channel, peer auto-learn).
     * Must complete before the host link RX task starts so that esp_now_send()
     * is never called before esp_now_init() has run. */
    espnow_init();

    status_rgb_start();
    halt_gpio_init();

    /* Host link to grblHAL (UART or I2C, per Kconfig). */
    host_link_init();
    status_rgb_mark_runtime_ready();

    const bool boot_self_check_ok = print_boot_self_check();

    /* An OTA image becomes permanent only after its radio/host-link self-check has
     * completed. A crash before this point lets the bootloader roll it back. */
    if (boot_self_check_ok) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_ota_mark_app_valid_cancel_rollback());
    } else {
        ESP_LOGE("main", "Boot self-check failed; OTA image remains pending for rollback");
    }

    /* Launch interactive shell on USB Serial/JTAG */
    xTaskCreatePinnedToCore(shell_task, "shell", 4096, NULL, 3, NULL, 1);
}
