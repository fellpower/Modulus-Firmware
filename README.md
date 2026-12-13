<p align="center">
  <img src="assets/modulus-firmware-hero.png" alt="Modulus Firmware — Tab5 CNC pendant" width="720">
</p>

<p align="center">
  <a href="https://www.youtube.com/watch?v=mvP2etHl_e0">
    <img src="https://img.youtube.com/vi/mvP2etHl_e0/maxresdefault.jpg" alt="Watch the Modulus project video on YouTube" width="720">
  </a>
</p>

<p align="center"><strong><a href="https://www.youtube.com/watch?v=mvP2etHl_e0">Watch the Modulus project video</a></strong></p>

<p align="center">
  <strong>English</strong> · <a href="#deutsch">Deutsch</a>
</p>

# Modulus Firmware

**Version:** 3.1.8-ota<br>
**Author:** D. McLean / BufferRoot  
**Platform:** M5Stack Tab5 (ESP32-P4 + ESP32-C6)  
**Stack:** Zig 0.16 + ESP-IDF 6  
**Hackster:** [Modulus pendant](https://www.hackster.io/BufferRoot/modulus-the-ultimate-universal-smart-cnc-pendant-2587ed) · [M5Stack GIC 2026](https://m5stack.com/global-innovation-contest-2026)  
**License:** [MIT](LICENSE)

**Community discussion:** Join the [Modulus discussion on Discord](https://discord.com/channels/648972213734604807/1540534494921105419) for questions, feedback and build experiences.

**Thanks:** Special thanks to **Sae** and **Miklos** for repeatedly testing the
Tab5 ↔ S3 radio link and providing the diagnostics that led to the fixed-channel design.

**One Device, One Software. Real control for any machine — no lag, no brand lock-in, no compromise.**

## Why this OTA feature branch exists

Modulus runs across multiple processors, but the Tab5's ESP32-C6 radio and the
cabinet ESP32-S3 bridge traditionally required separate USB/bootloader access.
This branch adds guarded **C6 Update** and **S3 Update** pages to M Panel. C6
application images travel over the internal ESP-Hosted/SDIO link; S3
application images travel over ESP-NOW. Both updater pages read the root of a
FAT-formatted USB-A drive and reject images built for the wrong chip. microSD
support was useful during development, but was removed from the updater UI
because the slot is inaccessible in many installed enclosures and presenting
two maintenance sources made the workflow unnecessarily ambiguous. Other
Modulus microSD features are unchanged.

The maintenance sequence is **P4 first, then C6 and/or S3**: install the P4
firmware containing the OTA UI, boot Modulus normally, and select the matching
updater. The XIAO ESP32-S3 needs the OTA-capable full image once over USB; later
updates use only its application image. Image inspection, explicit arming,
progress feedback, and a guarded restart keep every write deliberate. After a
successful C6 activation, the P4 restarts automatically after a short delay to
resynchronize the ESP-Hosted/SDIO link.
Nothing is flashed automatically.

The complete C6 and XIAO S3 OTA paths, including an S3 update from USB-A and a
successful boot from its second OTA slot, have been verified on real hardware.

> [!IMPORTANT]
> **OTA must be enabled by a one-time wired flash first.** Flash the P4 package
> over USB so the Tab5 has the OTA menus. A new or previously installed XIAO
> ESP32-S3 must then be flashed once over USB at offset `0x0` with
> `modulus-s3-xiao-full.bin` from the latest release. This installs the OTA receiver
> and dual-slot partition table. Only after that first flash can subsequent S3
> updates use `modulus-s3-xiao-ota.bin` through **M Panel → S3 Update**.
> Do not send the first-flash/full image through the OTA menu.

> **NanoH2 Full resets the Zigbee network.** Use the NanoH2 full image only for
> initial installation or recovery. It erases the coordinator network data, so
> every Zigbee node must be paired again. For normal NanoH2 firmware updates,
> use the OTA/app image; it preserves the network and paired devices.

If an external Zigbee node remains unavailable or communicates only
intermittently, see the cautious [Zigbee node recovery procedure](docs/zigbee-node-recovery.md).

For the Tab5 C6, the stock ESP-Hosted firmware already provides slave OTA. The
P4 OTA-enabled firmware still has to be installed first before **C6 Update** is
available. If the C6 no longer boots or answers over SDIO, restore its complete
flash package over the C6 USB bootloader before using OTA again.

Handheld DRO + MPG **client** on Tab5 — Zig dual-core anti-lag firmware talking to grblHAL (and other engines) over ESP-NOW or RS-485. It does not replace your motion controller.

Most M5 projects cram UI and radio onto one busy chip. Modulus uses Tab5 as designed: **P4** dual-core HMI/control, **C6** for Wi-Fi/BLE/ESP-NOW, **NanoH2** for Zigbee — so motion RF and shop-IoT RF never fight.

---

## Four-firmware architecture

The following overview shows the wired buses, radio links, power connection,
and the GPIO assignments currently used by the Tab5, NanoH2, S3 bridge, and
external Zigbee node. The ULN2803A relay connection is planned and still awaits
the hardware test.

![Modulus connection and pin overview](assets/modulus-connection-pin-overview.png)

```
                 [Operator touch UI + MPG wheel]
                              │
                              ▼
┌──────────────────── ESP32-P4 (Tab5 main MCU) ────────────────────┐
│  Core 0: LVGL 720p Material 3 UI · settings · audio (async)      │
│  Core 1: heap-free ~100 Hz MPG poll · envelope · command stream  │
└─────────┬──────────────────────┬───────────────────────┬─────────┘
          │ SDIO2                │ UART GPIO6/7          │ UART1
          ▼                      ▼                       ▼
┌───────────────────┐  ┌───────────────────┐  ┌───────────────────┐
│ ESP32-C6          │  │ NanoH2 (ESP32-H2) │  │ SIT3088 RS-485    │
│ Wi-Fi 6 / BLE /   │  │ ZBOSS Zigbee hub  │  │ wired field bus   │
│ ESP-NOW           │  │ shop automation   │  │                   │
└─────────┬─────────┘  └───────────────────┘  └───────────────────┘
          │ ESP-NOW
          ▼
┌───────────────────┐
│ ESP32-S3 bridge   │ ── UART/I2C ──► CNC controller (e.g. grblHAL)
└───────────────────┘
```

| Target | Job |
|--------|-----|
| **P4** | Core 0 = UI · Core 1 = heap-free ~100 Hz MPG / envelope / streams |
| **C6** | Wi-Fi 6, BLE, ESP-NOW only (never Zigbee-exclusive builds) |
| **NanoH2** | Zigbee coordinator @ 460800 baud UART — vacuums, lights, fans |
| **S3 bridge** | Cabinet ESP-NOW → UART or I2C to controller |

**Why Zig:** no GC. Core 1 never touches the allocator, so a heavy Core 0 frame cannot stall the handwheel. Error unions + `defer` for deterministic transport cleanup. Zig owns state/jog/ABI (`src/modulus/`); C shims own IDF/BSP/LVGL.

---

## Anti-lag design

| Shop failure | Fix |
|--------------|-----|
| UI redraw delays jog | Dual-core — Core 1 never blocks on LVGL |
| Wi-Fi reconnect freezes pendant | ESP-NOW is connectionless — drop bad frame, run next |
| Bridge backlog under RF hit | Bounded S3 queue — stale frames drop (50 ms TTL) |
| 10 clicks ≠ 10 steps | `envelope.zig` clamp + NVS divider/polarity before send |
| UI refresh starves Core 0 | Dashboard timer floor ≥ 33 ms (never 16 ms under `sw_rotate`) |

**Bench numbers** (grblHAL + ESP-NOW + S3):

| Metric | Value |
|--------|-------|
| Wheel-to-motion latency | **2 ms** |
| MPG poll (Core 1) | ~100 Hz |
| ESP-NOW RTT (P4↔S3) | **25 ms** |
| Late-frame drop TTL | 50 ms |
| UI refresh floor @ 720p | ≥ 33 ms |
| ESP-NOW PHY default | 24M OFDM |
| Cold boot → live DRO | ~16 s |
| Runtime per pack | 8–10+ h (NP-F hot-swap) |

---

## Features

| Feature | Notes |
|---------|--------|
| Live multi-axis DRO + MPG | ExtEncoder; 0.001–1.0 mm detent steps |
| Overrides / hold / cycle / macros | Native commands — no HID keyboard hacks |
| Multi-engine client | grblHAL, Grbl, FluidNC, LinuxCNC, Mach3/4, Masso |
| Multi-transport | ESP-NOW, RS-485, USB serial, WebSocket, Telnet, BLE |
| Zigbee shop IoT | NanoH2 hub — Run can start dust extraction; Hold/Alarm spins down |
| Material 3 UI | Dark/light + accents · 10 settings tabs · Quick Settings · PIN lock |
| Power | INA226 (%, V, A, W) · NP-F hot-swap · PMIC soft shutdown |

**Honest status:** pendant stack complete; **grblHAL over ESP-NOW (Tab5↔S3) field-verified**. Full motion soak + live Zigbee soak still open. Other engines/transports implemented, not all field-verified. Keep the machine E-Stop in reach.

### Transports (`cnc_conn`)

✅ field-verified · 🔧 implemented · ⏳ planned

| Transport | Path | Status |
|-----------|------|--------|
| ESP-NOW | C6 → air → S3 → UART / I2C | ✅ |
| RS-485 | UART1 TX20 / RX21 / DE34 | 🔧 |
| USB serial | Direct USB / UART | 🔧 |
| WebSocket | C6 Wi-Fi | 🔧 |
| Telnet | C6 Wi-Fi | 🔧 |
| BLE | NimBLE on C6 | 🔧 |
| I2C | Bus peer | 🔧 |
| CAN | via COMMU | ⏳ |

### Motion engines (`cnc_proto`)

| Engine | Typical transport | Status |
|--------|-------------------|--------|
| grblHAL | ESP-NOW / RS-485 | ✅ |
| Classic Grbl | RS-485 / serial | 🔧 |
| FluidNC | WebSocket | 🔧 |
| LinuxCNC | Telnet | 🔧 |
| Mach3 / Mach4 | Telnet | 🔧 |
| Masso | WebSocket / UDP | 🔧 |

### Safety

Pendant E-Stop is a **convenience layer**, not a safety-rated cutoff. It rides the active link (GPIO16 NO → feed-hold `!` then soft reset). **If the wireless link is down, pendant E-Stop will not stop the machine.** Machine mushroom E-Stop is primary. Software: `envelope.zig` soft limits, zero-while-running confirm, link-offline warnings, low-battery MPG lockout.

**Out of scope (roadmap):** SC2356 camera UI · on-screen FFT  · PCNT GPIO quadrature (replace I²C ExtEncoder).

---

## Directory layout

```
src/modulus/         Zig: state, jog math, cnc_proto, envelope, ABI
firmware/tab5/       P4 app: IDF/BSP/LVGL C shims + modulus_zig
firmware/tab5-c6/    C6 ESP-Hosted wireless slave
firmware/nanoh2/     H2 Zigbee coordinator (ZBOSS)
firmware/s3-bridge/  ESP-NOW → grblHAL bridge (UART or I2C)
cad/                 STL + CAD (enclosure / mounts)
schematics/          Schematics + wiring diagrams
assets/              README media (hero image)
scripts/             Build / flash helpers
tools/               NVS manifest generator (used by zig build)
LICENSE              MIT
```

---

## Install and update

Download the firmware from the [latest GitHub release](https://github.com/fellpower/Modulus-Firmware/releases/latest).
The Releases tab always contains the current installation files and checksums.

### v3.1.8 release files

This release provides firmware for the **M5Stack Tab5 (ESP32-P4)**, the
**generic ESP32-S3 DevKit bridge**, and the **Seeed Studio XIAO ESP32-S3 bridge**.
The paired `full` and `app`/`ota` images have different purposes:

| File | Hardware and use |
|------|------------------|
| `modulus-tab5-full.bin` | Tab5 P4 clean USB installation/recovery, write at `0x0`; replaces the bootloader, partition table and app, and clears stored P4 settings in the included range. |
| `modulus-tab5-app.bin` | Tab5 P4 application update over USB at `0x10000` on the existing release partition table; keeps NVS settings and pairing data. |
| `modulus-s3-generic-full.bin` | Generic ESP32-S3 DevKit bridge first installation/recovery over USB at `0x0`; use only on the generic DevKit profile. |
| `modulus-s3-generic-ota.bin` | Generic ESP32-S3 DevKit app image for **M Panel → S3 Update** after its OTA partition layout is installed. |
| `modulus-s3-xiao-full.bin` | XIAO ESP32-S3 bridge first installation/recovery over USB at `0x0`; use only on the XIAO profile. |
| `modulus-s3-xiao-ota.bin` | XIAO ESP32-S3 app image for **M Panel → S3 Update** after the one-time full USB installation. |

The full S3 images contain the bootloader, partition table, initial OTA metadata
and app. Their padded image range overwrites NVS; plan to configure and pair the
bridge again after a full flash. S3 `ota` files contain only the application and
retain the existing NVS and pairing data. **Never upload a `full` image through
an OTA menu.**

### Installation and update order

1. Stop the CNC and keep its hardware E-Stop available. Download only the image
   for the exact target board and verify it against `SHA256SUMS.txt`.
2. Install/update the **Tab5 P4 first**. For a clean installation/recovery, use
   `modulus-tab5-full.bin` over USB at `0x0`. For a normal update with the
   existing release partition table, write only `modulus-tab5-app.bin` at
   `0x10000`; do not erase the flash. This P4 version provides the S3 updater.
3. For a new S3 bridge, connect its USB serial port and write the matching
   `modulus-s3-*-full.bin` at `0x0` once. For the generic DevKit use
   `--chip esp32s3` and its USB-UART port; for the XIAO use its USB serial/JTAG
   port. A full install resets bridge settings and ESP-NOW pairing data.
4. For subsequent S3 updates, copy exactly one matching
   `modulus-s3-*-ota.bin` to the root of a FAT-formatted USB-A drive connected to
   the Tab5. In **M Panel → S3 Update**, select **Refresh USB → Check S3 image →
   Flash S3**. Wait for successful completion, then select **Restart S3**. The
   OTA application write preserves bridge NVS/pairing data. Ensure the saved S3
   MAC address and radio channel match under **Settings → Wireless** if needed.

USB commands, port selection and checksums are also included in `FLASH-README.md`
and `SHA256SUMS.txt` in the release. A full image is for first installation or
recovery; use the app/OTA image for routine updates to preserve settings.

### Changes and known limitations in v3.1.8

- Adds theme-correct colors to Device Management, board-aware S3 UART pin
  selection, and XIAO D-pin labels in UART settings.
- Improves S3 UART configuration and ESP-NOW lifecycle handling.
- Prevents the touch contact that wakes a sleeping/dimmed Tab5 display from
  being passed to the UI; the complete contact is suppressed until release.
- Reports of uneven MPG jogging by direction remain under investigation. This
  release does not change encoder counting or jog-distance calculations; verify
  motion with the machine safely disabled before production use.

### S3 RGB status LED

| LED indication | Meaning |
|----------------|---------|
| Solid green | ESP-NOW connection to the Tab5 is established |
| Brief cyan/blue-green | UART data was sent to or received from the CNC controller; the indication remains active for about 140 ms |
| Orange | ESP-NOW transmission error |
| Flashing violet | Searching for the configured wireless channel |
| Flashing blue | No connection; normal connection search is in progress |
| Dim amber | The S3 is still starting up |

The S3 bridge does **not** interpret the CNC machine state. In particular,
cyan/blue-green activity while the controller is in an alarm state only means
that data is moving to or from the controller. It is not an S3 alarm indication. The LED
returns to solid green when the link is connected and no controller traffic is active.

---

## Build from source

**Prerequisites:** Zig **0.16+** · ESP-IDF **6.0**

```bash
git clone https://github.com/BufferRoot/Modulus-Firmware.git
cd Modulus-Firmware
zig build test        # host logic + ABI parity
zig build tab5-lib    # freestanding Zig library
```

| Target | Command |
|--------|---------|
| Tab5 P4 | `.\scripts\build_tab5.ps1` then `.\scripts\flash_tab5.ps1 -Port COM5` |
| Tab5 C6 | Build with `scripts/build_tab5_c6_modulus.ps1`, then install the app via the Tab5 C6 update menu |
| NanoH2 | `idf.py -C firmware/nanoh2 flash` (hold BUTTON; enable EXT5V) |
| S3 bridge | `.\scripts\build_s3_bridge.ps1 -Action flash -Port COM8` |
| S3 XIAO | same image: USB shell `board xiao` (or factory ` -Board xiao`) then flash |

> **Use the build scripts — plain `idf.py build` is not supported for Tab5 P4.**
>
> `scripts/build_tab5.ps1` runs `scripts/patch_tab5_idf6_deps.ps1` first, which
> patches the *managed components* for ESP-IDF 6: `esp_hosted`'s CMakeLists for
> the moved `sdmmc` headers, a retry-safe `gpio_reset_pin` before GPIO
> reconfigure, and the Modulus SDIO diagnostics/drain constants. Those files
> live under `managed_components/`, which is gitignored and regenerated by the
> component manager — so the patches are reapplied on every build and are lost
> after `idf.py fullclean` or a dependency re-solve.
>
> Running `idf.py build` directly gives an image that either fails to compile or
> boots with a broken SDIO link to the C6 (`sdmmc_send_cmd returned 0x107`).
>
> `dependencies.lock` **is tracked** for every firmware. Do not delete it to
> "get newer components": an unpinned re-solve pulls releases that assume a
> newer IDF than 6.0.1 and the build breaks
> ([#2](https://github.com/BufferRoot/Modulus-Firmware/issues/2)).

Host regression test for C6 OTA: `python scripts/test_c6_ota.py` (requires Zig).

### Pinout (Tab5)

| Signal | Pin | Note |
|--------|-----|------|
| RS-485 TX / RX / DE | GPIO 20 / 21 / 34 | onboard SIT3088 |
| ExtEncoder MPG | Grove Port A (I2C) | powered via `EXT5V_EN` |
| Hardware E-Stop | GPIO16 (M5-Bus pin 2) | NO to GND, pull-up |
| NanoH2 UART | GPIO 6 TX / 7 RX | 460800 baud |

---

## BOM (short)

Tab5 · ExtEncoder + wheel · industrial NO E-Stop · Stamp NanoH2 · ESP32-S3 cabinet bridge · NP-F pack(s) · optional COMMU Module Extend.

Mechanical files: [`cad/`](cad/) · Wiring / schematics: [`schematics/`](schematics/).

---

<a id="deutsch"></a>

## Deutsch

[Nach oben: English](#modulus-firmware) · **Deutsch**

**Release:** v3.1.8-ota · **Branch:** `feature/tab5-ota` · **Lizenz:** [MIT](LICENSE)

**Community-Diskussion:** Im [Modulus-Thread auf Discord](https://discord.com/channels/648972213734604807/1540534494921105419) könnt ihr Fragen, Feedback und Erfahrungen zum Aufbau teilen.

**Danksagung:** Besonderer Dank an **Sae** und **Miklos** für die wiederholten
Tests der Tab5 ↔ S3-Funkverbindung und die Diagnose-Logs, die zur festen
Kanalsteuerung geführt haben.

Modulus macht das M5Stack Tab5 zum CNC-Pendant. Der P4 übernimmt Oberfläche und
Steuerungslogik, der C6 WLAN und ESP-NOW. Eine S3-Bridge verbindet das Pendant
mit der CNC-Steuerung. NanoH2 ist der optionale Zigbee-Hub.

### Verbindungs- und Pinübersicht

Die Grafik zeigt die kabelgebundenen Busse, Funkstrecken, Versorgung und die
aktuell verwendeten GPIOs von Tab5, NanoH2, S3-Bridge und externem Zigbee-Node.
Die dargestellte Relaisanbindung über den ULN2803A ist geplant und noch nicht
an der Hardware getestet.

![Modulus Verbindungs- und Pinübersicht](assets/modulus-connection-pin-overview.png)

### Erstinstallation

Die aktuellen Dateien stehen immer im [neuesten GitHub-Release](https://github.com/fellpower/Modulus-Firmware/releases/latest).
Der Reiter **Releases** enthält die Installationsdateien, Anleitung und Prüfsummen.

- Das **Full-Image** enthält alles für eine saubere Installation, löscht alte
  Einstellungen und wird bei Adresse `0x0` geschrieben.
- Für den Tab5 wird `modulus-tab5-full.bin` verwendet.
- Für den S3 wird passend zum Board `modulus-s3-generic-full.bin` oder
  `modulus-s3-xiao-full.bin` verwendet.
- Die S3-**OTA-Images** sind für spätere Aktualisierungen über das S3-Menü gedacht.

> **Achtung beim NanoH2:** Ein Full-Flash löscht das gespeicherte Zigbee-Netzwerk
> einschließlich Netzwerkschlüssel und gekoppelter Geräte. Danach müssen alle
> Zigbee-Nodes erneut angelernt werden. Für normale NanoH2-Aktualisierungen das
> OTA-/App-Image verwenden; dabei bleiben Netzwerk und Geräte erhalten.

Das Ziel über seinen normalen USB-Anschluss verbinden und die passende einzelne
Full-BIN an Adresse `0x0` schreiben. Beispiel für den XIAO (`COM8` durch seinen
tatsächlichen Port ersetzen):

```powershell
python -m esptool --chip esp32s3 -p COM8 erase-flash
python -m esptool --chip esp32s3 -p COM8 write-flash 0x0 modulus-s3-xiao-full.bin
```

### Spätere S3-Updates

Das passende `modulus-s3-*-ota.bin` aus dem neuesten Release ins Hauptverzeichnis
des Sticks kopieren. **M Panel → S3 → Firmware Update → Refresh USB → Check S3
image → Flash S3**. Nach erfolgreicher Prüfung **Restart S3** drücken.

### S3-RGB-Status-LED

| LED-Anzeige | Bedeutung |
|-------------|-----------|
| Grün dauerhaft | Die ESP-NOW-Verbindung zum Tab5 steht |
| Kurz Cyan/Blaugrün | UART-Daten wurden zur CNC-Steuerung gesendet oder von ihr empfangen; die Anzeige bleibt etwa 140 ms aktiv |
| Orange | ESP-NOW-Sendefehler |
| Violett blinkend | Suche nach dem eingestellten Funkkanal |
| Blau blinkend | Keine Verbindung; die normale Verbindungssuche läuft |
| Dunkles Amber | Der S3 startet noch |

Die S3-Bridge wertet den Maschinenzustand der CNC **nicht** aus. Cyan oder
Blaugrün während eines Alarms zeigt nur UART-Datenverkehr an.

### Sicherheit

Updates nur bei stillstehender Maschine durchführen. Der echte
Maschinen-Not-Aus bleibt die primäre Sicherheitseinrichtung; der
Pendant-Not-Aus ersetzt ihn nicht.
