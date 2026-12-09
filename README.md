# SenseCAP Indicator — Cistern & Sensor Firmware

Firmware for the dual-MCU [Seeed Studio SenseCAP Indicator D1](https://www.seeedstudio.com/SenseCAP-Indicator-D1-p-5643.html)
that turns it into a self-contained, unattended monitoring display for tanks and sensors. LoRaWAN sensors
are received and decrypted **on the device** (no gateway, no cloud), decoded by SD-card-defined decoders,
archived on the SD card with a data-quality model, shown as live values and history charts, and checked
against alarm thresholds with a buzzer and an alarm journal. Selected values are published to
Home Assistant over MQTT with auto-discovery.

It runs without a network and without a real-time clock: time comes from SNTP, from the LoRa P2P mesh, or
from the last time saved on the card — and the archive stays trustworthy even while time is only an estimate
(see [Resilience](#resilience-no-gateway-no-clock-no-problem)).

**Status: Release 1.0** — running on real hardware; a 3-device P2P mesh and a Milesight EM500-SWL cistern
sensor in continuous field use.

Origin: forked from [Love4yzp/sensecap-indicator-ha](https://github.com/Love4yzp/sensecap-indicator-ha)
(Seeed's Home Assistant MQTT panel, v1.1.0). Little of that firmware remains; its fixed-topic MQTT client
was replaced by a publisher with Home Assistant discovery (see [Home Assistant / MQTT](#home-assistant--mqtt)).

---

## The display

The start page shows one tank at a glance: a live level gauge with its limits, a telemetry panel (depth,
volume, rate of change, flow, last reception), and a multi-zone history bar graph that compresses 7 days,
24 hours and the last hour into one strip. *(The built-in UI is English and German; the screenshots are from
a German install — "Hochbehälter" = elevated water tank.)*

![Start page — live level gauge, telemetry and 7 d / 24 h / 1 h history](assets/cistern_view.png)

| | |
|---|---|
| ![Detail trends](assets/level_detail.png) | **Detail page** — tap a value for long-term line-chart trends (24 h / 7 days / 31 days), here flow and depth together, with min/max markers and the window extremes. |
| ![LoRa diagnostics](assets/lora_diagnostics.png) | **LoRa diagnostics** — live RF signal quality (RSSI, SNR, noise floor), decoded telemetry per device, frame intervals and per-device reception, with the radio setup. |
| ![Alarm journal](assets/alarms.png) | **Alarms** — the alarm journal: active and past alarms with timestamps, mute and acknowledge. |
| ![Alarm thresholds](assets/alarm_settings.png) | **Alarm settings** — per-key thresholds (percent or absolute, with direction, hysteresis and damping), edited on the device and written back to the device JSON. |
| ![Settings](assets/settings_1.png) | **Settings** — Wi-Fi, LoRa, display, SD management and the device/alarm list, all built in. |
| ![More settings](assets/settings_2.png) | **Settings (cont.)** — the second settings page. |
| ![Display settings](assets/display_settings.png) | **Display settings** — brightness day-curve, learning, night-off window and the perceptual gamma slider. |
| ![SD management](assets/sd_management.png) | **SD management** — format the card (FAT32 + LittleFS), expose it to a PC as USB mass storage, reload the configuration. |

---

## Table of Contents

- [Real-world example: a cistern with an EM500-SWL](#real-world-example-a-cistern-with-an-em500-swl)
- [Features](#features)
- [Resilience: no gateway, no clock, no problem](#resilience-no-gateway-no-clock-no-problem)
- [Architecture](#architecture)
- [SD card and configuration](#sd-card-and-configuration)
- [Build & Flash](#build--flash)
- [Toolchain versions](#toolchain-versions)
- [Display: critical settings and the local esp_lcd patch](#display-critical-settings-and-the-local-esp_lcd-patch)
- [Console commands](#console-commands)
- [Diagnostics](#diagnostics)
- [Home Assistant / MQTT](#home-assistant--mqtt)
- [Documentation](#documentation)
- [Version](#version)

---

## Real-world example: a cistern with an EM500-SWL

The system is in continuous use monitoring an elevated water tank with a
[Milesight EM500-SWL](https://www.milesight.com/iot/product/lorawan-sensor/em500-swl) submersible level
sensor (LoRaWAN, 868 MHz):

* The EM500-SWL sends encrypted depth uplinks. The **master** SenseCAP holds the sensor's session keys,
  verifies the MIC and decrypts the frame — no LoRaWAN gateway and no network server are involved.
* A per-device **virtual decoder** turns the raw depth into tank volume (tank geometry from the device JSON),
  rate of change (cm/h) and flow (m³/h).
* Depth, volume and flow are archived on the SD card and drawn as the live gauge, the history bar graph and
  the detail trend page shown above.
* The master **retransmits** the decrypted frame over a LoRa P2P mesh (AES-CTR, with the current UTC
  piggybacked) so **listener** SenseCAPs with no keys show the same data and stay time-synced.
* Depth, volume, flow, the alarm state and the reception quality are published to Home Assistant.

Everything specific to this installation — keys, tank geometry, offsets, thresholds, archive channels,
display layout — lives in one `devices/*.json` on the SD card. The EM500-SWL *decoder* (payload layout) is a
separate, reusable `decoder/*.json`.

---

## Features

- [x] **LoRaWAN reception without a gateway**: the SX1262 receives sensor uplinks; the master node decrypts them with the sensor's session keys (MIC check + AES)
- [x] **LoRa P2P mesh**: the master retransmits decrypted frames (AES-CTR, piggybacked UTC) to listener displays; P2P time broadcast, time-quality tiers and claim frames
- [x] **SD-card-driven configuration**: decoders (hardware abstraction per sensor model) and devices (one measuring installation each) as JSON, hot-reloaded on card change
- [x] **Decoding on the RP2040**: IPSO-TLV / packed-binary mappings, offsets, limits, per-device virtual decoders (tank volume for rectangle / cylinders / frustum / LUT, flow rate, dew point, …)
- [x] **Archive** on a LittleFS partition of the SD card: append-only binary segments per device / key / level (raw grid, hourly, daily), retention per level, RAM queue while the card is missing, cold-start restore
- [x] **Data-quality model**: hold values within the expected interval, limited substitute values, coverage-based hourly/daily aggregates (solid / degraded / gap)
- [x] **Trustworthy archive under unreliable time**: on estimated (SD-recovered) time, samples are buffered — reboot-safe, on an SD spill file — and back-dated into the archive once real time returns, so a drifting clock never pollutes history
- [x] **Charts**: multi-zone history bar graph (7 days / 24 h / 55 min + live), long-term detail trends (24 h / 7 d / 31 d), serialized chart queries
- [x] **Alarms**: percent or absolute thresholds with direction, hysteresis and damping, editable on the device and written back to the device JSON; buzzer patterns, mute, acknowledge, persistent alarm journal
- [x] **Onboard sensors**: SCD41 (CO₂), SGP40 (VOC), SHT41 / AHT20, ambient light
- [x] **Offline time**: SNTP, P2P mesh time, or the last known time from the SD card; no time-dependent work before time is valid
- [x] **Robust MCU link**: paced, chunked and acknowledged UART protocol (see [OVERVIEW_DATAFLOW.md](docs_extensions_n_changes/overview/OVERVIEW_DATAFLOW.md))
- [x] **MQTT / Home Assistant**: selected keys per device (values, alarm states, reception quality) with HA MQTT discovery, broker settings from the SD card
- [x] GUI languages: English and German built in, more from the SD card
- [ ] Pages generated from JSON on the SD card (today the start page is the static cistern view)
- [ ] Export of archive data as CSV; weekly / monthly / yearly aggregation
- [ ] Home Assistant entities shown on the display (HA → SenseCAP)

---

## Resilience: no gateway, no clock, no problem

The device is built to run unattended on a window sill with no network and no battery-backed clock, and to
keep its history honest anyway:

* **No gateway, no cloud.** Uplinks are received and decrypted on the device. A broker is optional and only
  used for Home Assistant.
* **Time without an RTC.** Time is taken from SNTP, from the P2P mesh, or recovered from the last time saved
  on the SD card. Mesh time carries a **quality tier** (NTP / MESH / ESTIMATED / NONE) so a trustworthy clock
  propagates between nodes and an SD-recovered guess never masquerades as accurate.
* **Archive integrity under estimated time.** While time is only an estimate, new samples are **not** written
  into the archive with a drifting timestamp. They are buffered — primarily in a reboot-safe spill file on the
  SD card, so a node can buffer for a long time without a clock — and **back-dated** into the archive with a
  single offset once real time returns (paced, non-blocking, so weeks of backlog never stall the device).
  Meanwhile the history graph renders at 50 % opacity to show the values are provisional.
* **Card removal and power loss.** The archive queues in RAM when the card is pulled; the UART link never
  blocks on SD I/O. The spill buffer survives reboots.

The mechanism and its field verification are in
[NEXT_STEPS.md](docs_extensions_n_changes/NEXT_STEPS.md) (sections 0g–0i) and
[OVERVIEW_DATAFLOW.md](docs_extensions_n_changes/overview/OVERVIEW_DATAFLOW.md).

---

## Architecture

```
┌──────────────────────────────── MicroSD (SPI, owned by RP2040) ──────────────────────────────┐
│ Partition 1 FAT32: /config, /decoder, /devices, /gui     │ Partition 2 LittleFS: /data archive│
└──────────────────────────────────────────────┬──────────────────────────────────────────────┘
                                               ▼
┌ RP2040 (PlatformIO, Arduino-Pico) ──────────────────────────────────────────────────────────┐
│ Core 0: I2C sensors, buzzer / alarm patterns                                                 │
│ Core 1: UART link (paced TX queue), SD state machine, config parsing, decoding,              │
│         virtual decoders, archive engine                                                     │
└──────────────────────────────────────────────┬──────────────────────────────────────────────┘
                                               │ UART 921600 Bd, COBS, XOR checksum
┌ ESP32-S3 (ESP-IDF 5.4, LVGL 9, FreeRTOS) ─────────────────────────────────────────────────────┐
│ SX1262 LoRaWAN decryption + P2P mesh, time service, alarm evaluator, LVGL GUI                │
│ Core 0: RGB LCD bounce buffer ISR    Core 1: LVGL rendering, UART task + ISR    (rest: free) │
└───────────────────────────────────────────────────────────────────────────────────────────────┘
```

* **Master node:** has the sensor session keys, decrypts uplinks, forwards the decrypted frame to the RP2040
  and retransmits it over P2P (mesh AES-CTR, piggybacked UTC).
* **Listener node:** no keys; ignores direct sensor uplinks and only uses the master's P2P retransmit.

The detailed, code-verified maps are in [`docs_extensions_n_changes/overview/`](docs_extensions_n_changes/overview/).
Rules for contributors (human and AI) are in [`AGENTS.md`](AGENTS.md).

---

## SD card and configuration

The SD card carries the whole application configuration. A reference set (**dummy keys only**) is in
[`sdcontent/`](sdcontent/). The card is formatted by the device (MBR with a FAT32 partition for config and a
LittleFS partition for the archive) and can be exposed to a PC as USB mass storage from the settings.

The configuration is split by role — this separation is the core idea of the project:

| Folder | Role | Holds |
|--------|------|-------|
| `decoder/*.json` | **Hardware abstraction** of a sensor model, shared by every device using that hardware | payload mappings, datatypes, fport / encryption, commands, reactions |
| `devices/*.json` | **One measuring installation** | address, keys, decoder reference, offsets, `virtual_decoder`, `thresholds`, `limits`, `display_config`, `archive` |
| `config/*.json` | Global device configuration | radio (RF) config, MQTT broker, units |
| `gui/` | GUI assets | languages, fonts, stored preferences, (future) JSON pages |

A decoder is written once per sensor **model**; a device JSON is one physical **installation** and references
a decoder. Everything derived from a device — virtual decoder values, archive channels, alarms, telemetry —
is bound to that device's address, so identical keys of different devices never mix.

The layout, the JSON schemas and the archive format are described in
[OVERVIEW_SDCARD.md](docs_extensions_n_changes/overview/OVERVIEW_SDCARD.md).

---

## Build & Flash

Both MCUs must run matching firmware: the UART protocol changes between versions.

### ESP32-S3

**Prerequisites:** ESP-IDF **v5.4** with `IDF_PATH` exported ([setup](https://docs.espressif.com/projects/esp-idf/en/v5.4/esp32s3/get-started/)).

```bash
./dev build          # idf.py build
./dev flash          # auto-detects port
./dev monitor        # Ctrl-] to exit
./dev fullclean      # reset build directory
```

or manually:

```bash
. "$IDF_PATH/export.sh"
idf.py build
idf.py -p /dev/ttyUSB0 -b 460800 flash monitor
```

After adding or removing a project component (e.g. `components/esp_lcd`), run `idf.py reconfigure` once.

### RP2040

```bash
./dev rp2040 build        # or: cd rp2040 && pio run
./dev rp2040 upload
./dev rp2040 monitor
```

### Pre-built binaries (click deploy)

[`click_deploy/`](click_deploy/) holds ready-to-flash binaries for both MCUs plus one-click flash scripts for
Linux / macOS / Windows. Refresh the binaries from a local build with `click_deploy/sync_from_build.sh`.

---

## Toolchain versions

| Component | Version | Notes |
|-----------|---------|-------|
| ESP-IDF | **v5.4** (tag, commit `67c1de1`) | `esp_lcd` is overridden locally, see below |
| LVGL | 9.6.0 | managed component |
| esp_lvgl_port | 2.9.0 | managed component |
| RP2040 core | Arduino-Pico (Earle Philhower) via PlatformIO | env `indicator_rp2040` |
| ArduinoJson (RP2040) | 6.21 | filtered parsing to save RAM |

---

## Display: critical settings and the local esp_lcd patch

The 480×480 ST7701S panel has no frame memory; the ESP32-S3 streams every frame over the 16-bit RGB
interface from two frame buffers in PSRAM through internal bounce buffers.

### Recurring 16 px display shift — fixed

For a long time (also with the unmodified Seeed firmware, on several devices) the picture
occasionally jumped 16 px to the left, wrapping around to the right edge, and stayed there until
reboot. Cause: under PSRAM load the bounce buffer interrupt is occasionally late, the LCD FIFO
underruns, and the ESP-IDF v5.4 RGB driver recovers with an ESP32-S3-specific "restart link" that
skips 17 pixels assumed to be still in the LCD FIFO. After an underrun the FIFO is empty, so the
stream ends up permanently shifted.

The project therefore contains a **patched copy of the ESP-IDF v5.4 `esp_lcd` component** in
[`components/esp_lcd/`](components/esp_lcd/): the recovery performs a full LCD engine restart (at most
one disturbed frame), plus two upstream fixes from the same function. Details, evidence and the
update procedure: [components/esp_lcd/CISTERN_PATCH.md](components/esp_lcd/CISTERN_PATCH.md).

Reported upstream: [espressif/esp-idf#19452](https://github.com/espressif/esp-idf/issues/19452).
Related: [#19070](https://github.com/espressif/esp-idf/issues/19070) (bounce buffer index resync),
[#19329](https://github.com/espressif/esp-idf/pull/19329) (restart loop after a dropped EOF).

### Settings that must not be changed without testing on the device

| Setting | Value | Why |
|---------|-------|-----|
| `CONFIG_SPIRAM_SPEED_80M` | 80 MHz octal | 120 MHz octal PSRAM is experimental in ESP-IDF (timing point chosen at power-on, accesses can fail after ~20 °C temperature change); the devices sit on window sills |
| `CONFIG_ESPTOOLPY_FLASHFREQ_80M` | 80 MHz | flash shares the MSPI core clock with PSRAM |
| `CONFIG_LCD_LVGL_DIRECT_MODE` | direct mode, 2 PSRAM frame buffers | LVGL redraws only changed areas; full refresh re-rendered 480×480 px for every change |
| `CONFIG_LCD_EVB_SCREEN_FREQ` | 12 MHz pixel clock | lowers the bounce buffer copy load |
| `bounce_buffer_size_px` | `480 * 30` (`bsp_lcd.c`) | ~1.4 ms slack for the bounce buffer ISR |
| `PCLK_ACTIVE_NEG` | 1 (`sensecap_indicator_board.c`) | 0 caused pixel noise and jumping lines on our panels |
| Panel init order | reset (IO expander IO0_5) + ST7701S init **before** the RGB stream starts | defined panel state after warm and cold starts |
| `CONFIG_LV_USE_CLIB_MALLOC` | y | LVGL 9 must allocate from the ESP heap; the built-in 64 KB pool live-locks the render task |
| `CONFIG_LCD_RGB_RESTART_IN_VSYNC` | off | would restart (now fully) on every frame |
| `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY` | y | large static tables (`EXT_RAM_BSS_ATTR`: chart scheduler slots, LoRa device table, alarm ring buffer, ~52 KB) live in PSRAM; internal DRAM stays free for DMA, Wi-Fi and lwIP (`CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP` stays off) |

`scripts/test_lcd_rgb_config.py` checks several of these settings.

Hardware note: the panel's 3-wire SPI (GPIO41 SCK / GPIO48 SDA, CS on the IO expander) shares
GPIO41/48 with the SX1262 SPI bus. The panel may only be (re)initialized before the radio's SPI bus
is set up (at boot).

---

## Console commands

Serial console on the ESP32-S3 USB port (prompt `Indicator>`):

| Command | Description |
|---------|-------------|
| `telem_inject <dev_hex> <key> <val> [unit]` | Inject a telemetry value into the event loop and UI |
| `lora_inject <dev_hex> [fport] <hex_payload>` | Inject a decrypted LoRa payload into the RP2040 decoder cascade |
| `chart_poll <dev_hex> <key> <zone>` | Trigger a history query through the chart scheduler |
| `alarm_mute [seconds]` | Mute the buzzer (default 7200 s, 0 = indefinite) |
| `alarm_ack` | Acknowledge all active alarms |
| `lcd_restart` | Diagnostics: driver restart of the RGB stream (GDMA/FIFO) at the next VSYNC |
| `lcd_rgb_reinit` | Diagnostics: full restart of the RGB LCD engine |
| `mqtt` | MQTT configuration (password hidden), connection state and published entities |

The RP2040 has its own USB console (archive dump / range queries); see
[OVERVIEW_RP2040.md](docs_extensions_n_changes/overview/OVERVIEW_RP2040.md).

---

## Diagnostics

Every 30 s (only when there was activity), switchable by defines:

| Log line | MCU | Define | Content |
|----------|-----|--------|---------|
| `[LINK]` | RP2040 | `UART_LINK_DIAG` (`rp2040/src/uart_link.hpp`) | TX/RX packets and bytes, queue high-water mark, drops, overflows, slowest packet handler |
| `[LINK]` | ESP32 | `RP2040_LINK_DIAG` (`main/rp2040/rp2040.h`) | RX/TX, decode errors, UART overflows, slowest handler, event drops |
| `[RENDER]` | ESP32 | `LV_PORT_RENDER_DIAG` (`main/lv_port.h`) | rendered frames, render time avg/max, total RGB stream restarts, longest gap between touch reads while pressed, longest touch read, longest LVGL lock hold by another task (with task name) |

A growing "RGB restarts total" means bounce buffer underruns happened (each is now recovered automatically).

Verbose per-domain debug logging (LoRa, P2P, LittleFS, UART, …) is **off** in release builds; re-enable a
domain by un-commenting its `#define` in `rp2040/src/debug_log.hpp` (RP2040) or `main/util/debug_log.h` (ESP32).

---

## Home Assistant / MQTT

The SenseCAP publishes only what each device JSON selects, and Home Assistant creates the entities
by itself (MQTT discovery), no YAML needed.

1. Copy [`sdcontent/config/mqtt.json`](sdcontent/config/mqtt.json) to `/config/mqtt.json` on the SD card,
   set `broker_uri` (and `username` / `password` if the broker needs them) and `node_name`.
2. Add an `mqtt` block to every device JSON whose values should reach HA:
   ```json
   "mqtt": {
     "depth":       { "alarm": true },
     "volume":      {},
     "battery_soc": { "alarm": true },
     "rssi":        {}
   }
   ```
   `"alarm": true` adds the alarm state of the key (`ok` / `info` / `warning` / `danger`, evaluated with
   hysteresis and damping, so HA does not need its own thresholds). `rssi` / `snr` publish how this
   SenseCAP receives the sensor.
3. Reinsert the card (or reboot). The console command `mqtt` shows the connection and every entity.

* Each SenseCAP is one HA device (`sensecap_<MAC>`); its onboard sensors and reception values belong to it.
* A LoRa sensor is one HA device identified by its `dev_eui` (or `dev_addr`), linked to the SenseCAP that
  forwards it. Several SenseCAPs (master and listeners) can receive the same sensor: select each sensor key
  on **one** SenseCAP only, otherwise two writers share one entity.
* Without `/config/mqtt.json` the SenseCAP makes no network connection to any broker.
* `mqtts://` works with the ESP-IDF CA bundle or a PEM file on the SD card (`ca_file`).

Topics, payloads and the discovery cleanup: [OVERVIEW_DATAFLOW.md](docs_extensions_n_changes/overview/OVERVIEW_DATAFLOW.md).

---

## Documentation

| Document | Content |
|----------|---------|
| [AGENTS.md](AGENTS.md) | Rules and architecture summary for contributors |
| [OVERVIEW_ESP32.md](docs_extensions_n_changes/overview/OVERVIEW_ESP32.md) | ESP32 boot sequence, modules, widgets |
| [OVERVIEW_RP2040.md](docs_extensions_n_changes/overview/OVERVIEW_RP2040.md) | RP2040 core split, files, data path |
| [OVERVIEW_SDCARD.md](docs_extensions_n_changes/overview/OVERVIEW_SDCARD.md) | SD card layout, JSON schemas, archive |
| [OVERVIEW_DATAFLOW.md](docs_extensions_n_changes/overview/OVERVIEW_DATAFLOW.md) | End-to-end flows, P2P frames, UART packet table, flow control |
| [PROTOCOL_SUPPORT.md](docs_extensions_n_changes/PROTOCOL_SUPPORT.md) | LoRaWAN + EM500-SWL coverage |
| [components/esp_lcd/CISTERN_PATCH.md](components/esp_lcd/CISTERN_PATCH.md) | Local ESP-IDF RGB driver patch |

---

## Version

| Component | Version |
|-----------|---------|
| Firmware (ESP32-S3 + RP2040) | **Release 1.0** (`v1.0.0`) |
| Based on | Love4yzp/sensecap-indicator-ha v1.1.0 |

License: MIT (see [LICENSE](LICENSE)).
</content>
</invoke>
