# Schematics & wiring

Electrical diagrams, photos, and wiring notes for Modulus (Tab5, ExtEncoder, E-Stop, NanoH2, S3 bridge, RS-485 / COMMU).

| File | Description |
|------|-------------|
| `IMG20260808000044.jpg` | Wiring / assembly photo |
| `Screenshot 2026-08-08 005107.png` | Schematic / interconnect capture |
| `Screenshot 2026-08-08 103910.png` | Schematic / interconnect capture |
| `Screenshot 2026-08-08 105146.png` | Schematic / interconnect capture |

Firmware sources of truth: `firmware/tab5/.../tab5_hw.h`, `firmware/nanoh2/main/nanoh2_hw.h`, `firmware/s3-bridge/main/bridge_config.h`. Quick Tab5 overview: root [README](../README.md#pinout-tab5).

---

## 1. Tab5 pendant — Port A, NanoH2, E-Stop

```
Handwheel ──► ExtEncoder 0x59 ──Port A Grove (I2C1)──► Tab5 front
NanoH2 Grove ── UART2 + 5V/GND ──────────────────────► Tab5 M5-Bus rear
E-Stop NO ── G16 ↔ GND ──────────────────────────────► Tab5 M5-Bus pin 2
```

Enable **EXT5V** in Power settings (PI4IOE1 P2) for Port A Grove and M5-Bus pin 28 (`SYS_EXT5VO`).

### ExtEncoder / handwheel → Port A (front HY2.0-4P)

I2C1 @ **0x59**. Use front Port A only — not rear M5-Bus.

| ExtEncoder (Grove) | Tab5 Port A | Signal |
|--------------------|-------------|--------|
| GND (black) | Pin 1 | GND |
| 5V (red) | Pin 2 | EXT5V |
| SDA (yellow) | Pin 3 **G53** | I2C1 SDA |
| SCL (white) | Pin 4 **G54** | I2C1 SCL |

### NanoH2 → M5-Bus (UART2)

Cross TX↔RX. GPIO6 shared with COM.X STAMP — leave STAMP empty.

| NanoH2 Grove | Tab5 M5-Bus | P4 GPIO | Notes |
|--------------|-------------|---------|-------|
| G1 white **TX** (GPIO1) | Pin **15** G13/RXD2 | **GPIO7** | H2 TX → P4 RX |
| G2 yellow **RX** (GPIO2) | Pin **16** G14/TXD2 | **GPIO6** | P4 TX → H2 RX |
| GND | Pin 1 / 3 / 5 | — | Common ground |
| 5V | Pin **28** SYS_EXT5VO | — | EXT5V_EN gated |

Default link baud: **460800**.

### E-Stop → M5-Bus

Momentary **NO** to GND. Firmware toggle-latches (press ON, press again OFF). Internal pull-up; press → G16 LOW.

| E-Stop | Tab5 M5-Bus | Behavior |
|--------|-------------|----------|
| One side | Pin **2** **G16** | Input, pull-up |
| Other side | Pin 1 / 3 / 5 **GND** | Press → LOW |

Pendant E-Stop is convenience only — machine mushroom is primary.

---

## 2. ESP32-S3 cabinet bridge → grblHAL

```
Tab5 P4 ──SDIO2──► C6 (ESP-NOW) ──air──► S3 bridge ──I2C──► grblHAL (Flexi-HAL)
```

Board: Expatria I2C/ESP32 handwheel module (ESP32-S3-MINI-1-N8), firmware board `mini1`. **3.3 V** logic, no level shifter. The `mini1` build always uses the I2C host link; the UART link is only built for the other boards (see the XIAO section below).

Build: `.\scripts\build_s3_bridge.ps1 -Board mini1` (the default). After switching branches, run it once with `-Action fullclean`.

### I2C link to grblHAL

The S3 is an I2C device and grblHAL is the I2C host. The S3 pulls **KPSTR** low whenever it has characters waiting, and grblHAL reads them. This needs the grblHAL I2C stream plugin on the controller.

| ESP32-S3 | Signal | grblHAL side | Note |
|----------|--------|--------------|------|
| **GPIO8** | SDA_host | I2C SDA | Pull-up on host |
| **GPIO9** | SCL_host | I2C SCL | Pull-up on host; S3 may stretch SCL |
| **GPIO38** | KPSTR_host | I2C strobe input | Open-drain, active **LOW** while data waits |
| GND | GND | GND | Common |

- Address: **0x4A** (Kconfig `S3_BRIDGE_I2C_ADDR`)
- Frames: grblHAL reads 32 bytes, `[hdr][31 data]` (hdr bits 0-5 = count, bit 6 = HALT, bit 7 = more). grblHAL writes `[count][data]`, count 1-31.

### HALT_host

| ESP32-S3 | Signal | Note |
|----------|--------|------|
| **GPIO37** | HALT_host | Active **LOW**; pulled up on the host |

Left released on the I2C link: the pendant stops the machine with a grblHAL realtime character instead. (UART builds drive it from Tab5 `MOD_HALT1` / `MOD_HALT0`.)

### Activity LEDs (on board)

Both are active high (IO → LED → 1 kΩ → GND). Both light for 0.5 s at boot.

| GPIO | Silk | Meaning |
|------|------|---------|
| **45** | LED_R / D3 | Pulse on data to grblHAL; stays lit while data is waiting for grblHAL to read it (KPSTR asserted) |
| **46** | LED_G / D2 | Pulse on data from grblHAL |

`led test` lights both for 2 s. `led off` / `led on` is saved; `status` shows if they are off.

### USB shell and logs

The shell is on the module's native USB port (USB Serial/JTAG). Log lines also appear there, except during `grbl` pass-through. The IDF console (boot and panic output) is UART0 on the J2 header (ESP_TXD / ESP_RXD, 115200).

- `status`: link health, I2C address/pins, KPSTR, frame and byte counters, LEDs, HALT
- `ping`: send `?` to grblHAL over I2C and report whether it answered
- `grbl`: pass-through to grblHAL. Lines are sent on Enter, `? ! ~` and Ctrl-X are sent immediately. Type `exit` (or press **Ctrl-]**) to return to the shell
- `mpg`: send 0x8B to toggle grblHAL MPG mode (this link takes or gives back control; grblHAL only switches while Idle with no job running)
- With MPG mode off, grblHAL still accepts realtime characters, `$` commands (including `$J=` jogging) and `?` from this link, but refuses plain G-code
- `diag`: build, crash and link diagnostics to copy into a bug report

### ESP-NOW (no copper to Tab5)

| Item | Value |
|------|-------|
| Path | C6 ↔ S3 ESP-NOW (not P4-native Wi-Fi) |
| Channel | Match Tab5: **1 / 6 / 11** |
| Peer | Tab5 Settings → Wireless → ESP-NOW → **S3 MAC** |
| Encrypt | Plain ESP-NOW (PMK breaks CNC path) |

Bring-up (mini1): common GND, SDA/SCL/KPSTR to grblHAL → power up (both LEDs flash) → USB shell `status` → `ping` (or `grbl` to type commands) → Tab5 ESP-NOW MAC + channel.

### Seeed XIAO ESP32-S3 (UART link, `-Board xiao`)

UART builds keep the original serial link: UART1, default 115200 baud, shell commands `baud`, `txgpio`, `rxgpio` and `board <id>`.

ESP32-S3R8: **do not** use GPIO33–37 (octal PSRAM) or GPIO37 HALT from the MINI-1 map.

| XIAO | GPIO | Flexi-HAL / role |
|------|------|------------------|
| **D6 TX** | 43 | USART6_RX (commands) |
| **D7 RX** | 44 | USART6_TX (status) |
| **D0** | 1 | HALT_host active LOW |
| GND | GND | Common |
| User LED | 21 | TX+RX pulse (active LOW) |

Shell: USB-C Serial/JTAG. Build: `.\scripts\build_s3_bridge.ps1 -Board xiao`
