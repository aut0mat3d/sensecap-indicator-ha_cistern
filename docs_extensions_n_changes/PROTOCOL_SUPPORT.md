# Protocol & sensor coverage (LoRaWAN + EM500-SWL)

**Who this is for:** someone extending this firmware — adding deeper LoRaWAN support or another
sensor model — who wants to know, without re-reading the whole code, what is already handled, what
we deliberately left out, and what is clearly identified but not implemented.

Everything below is code-verified against `main/lora/lora_model.c` (uplink parsing, crypto, Class A
downlinks), `sdcontent/decoder/EM500-SWL.json` (the mappings) and Milesight's own reference decoder
`em500-swl-decoder.js` / `em500-swl-encoder.js` (vendor source, not in this repo). See also
[overview/OVERVIEW_DATAFLOW.md](overview/OVERVIEW_DATAFLOW.md) §2 (uplink) and §2a (downlink).

Scope note: this node is a **sensor-side master/listener**, not a LoRaWAN network server. It decrypts
ABP uplinks and answers Class A downlinks for sensors it owns the keys for. It is intentionally *not*
a full MAC-layer implementation.

---

## 1. LoRaWAN standard — implemented

* **Uplink parsing** (`lorawan_parse_uplink`): MHDR (data-up types), FHDR = DevAddr + FCtrl + FCnt,
  **FCtrl honoured** including the **FOptsLen** nibble, the **FOpts** bytes are skipped by their
  length (parsed as MAC commands but not acted upon — see §2), then FPort + FRMPayload + MIC.
* **AES / integrity**: FRMPayload decryption (`lorawan_cipher_payload`, AppSKey for FPort ≥ 1,
  NwkSKey for FPort 0), **uplink MIC verification** (`lorawan_calculate_mic`, AES-CMAC with NwkSKey),
  and **32-bit frame-counter reconstruction** from the 16 bits on air, resolved via the MIC
  (`lorawan_verify_uplink`). `MAX_FCNT_GAP` (16384) applies as in the reference stack.
* **ABP session**: session keys (NwkSKey / AppSKey), DevAddr from the device JSON. No join.
* **Class A downlink responder** (`dl_*`, console `lora_dl`): answers an uplink in its exact **RX1**
  window (RECEIVE_DELAY1, no random CLAIM), confirmed (sets/clears ACK, watches the next uplink's ACK
  bit) or unconfirmed, with a configurable preamble, TX power and retries. **FCntDown** is this node's
  own per-device counter (persisted on FAT32, highest-wins across the mesh, bounded ascending search
  on repeated no-ACK). Modular per vendor via the decoder `downlink` block.
  *Milesight support confirmed (2026-12-03) for the EM500:* 32-bit counter rebuilt from the 16 bits on air;
  ABP counter **not cleared on reboot** (never restart low); **1.0.x only → a single `FCntDown`** for all
  FPorts (no 1.1 NFCntDown/AFCntDown split). 65536 is only a band change in the 32-bit value (the counter may
  cross it; the search recovers any band after an SD loss). The 2^32 wrap is unreachable in practice (downlinks
  are rare — ≈ 8000 years at one per minute), so it is not handled. Details: NEXT_STEPS "FCntDown".
* **Works for 1.0.2 and 1.0.3 uplinks**: the parser is version-agnostic because it skips FOpts by
  length instead of assuming a fixed FHDR size. (Our EM500 sends a 1.0.3 MAC command every uplink —
  see §4 / §5.)

## 2. LoRaWAN standard — identified, NOT implemented

* **MAC commands**: we parse `FOptsLen` and *skip* the FOpts bytes; we **act on none** of them. This
  is deliberate (we are not a network server). Identified commands seen / possible:
  * **DeviceTimeReq / DeviceTimeAns** (CID `0x0D`, 1.0.3) — the EM500 sends `DeviceTimeReq` in every
    uplink (this is the byte historically misread as "FPort 13"). We do not answer; see §5.
  * LinkCheckReq/Ans, LinkADRReq/Ans, DutyCycleReq, RXParamSetupReq, DevStatusReq/Ans, NewChannelReq,
    RXTimingSetupReq, TxParamSetupReq, DlChannelReq … — none handled.
* **OTAA** (JoinRequest / JoinAccept) — ABP only.
* **RX2 window** — only RX1 is used for downlinks.
* **Class B / Class C** — not supported.
* **MAC-command downlinks** — our downlink path sends application FRMPayload on a FPort (AppSKey).
  Sending a MAC command *to* the sensor (in the downlink FOpts, or as FPort 0 with NwkSKey) is not
  built. This is exactly the missing piece a DeviceTimeAns would need (§5).

## 3. EM500-SWL (Milesight) — implemented

Uplink channels mapped in `sdcontent/decoder/EM500-SWL.json` (`mappings`), each verified against
`em500-swl-decoder.js`:

| Channel · Type | Field (our key) | Note |
|---|---|---|
| `0x01` · `0x75` | `battery_soc` | battery %, every uplink |
| `0x03` · `0x77` | `depth` | cm, uint16 LE, every uplink |
| `0x20` · `0xCE` | `history_depth` | buffered timestamp + depth (IPSO history) |
| `0xFF` · `0x01` | `ipso_version` | device info (after reboot only) |
| `0xFF` · `0x09` | `hardware_version` | device info |
| `0xFF` · `0x0A` | `firmware_version` | device info |
| `0xFF` · `0x16` | `serial_number` | device info |
| `0xFF` · `0x0B` | `device_status` | device info |

Downlink **commands** (decoder `commands`): `reboot` `FF10FF`, `read_status` `FF28FF`,
`set_report_interval` `FF03<u16 LE>` — all on FPort 85. One **reaction** (`read_status` on a trigger).

## 4. EM500-SWL — identified, NOT implemented

Channels Milesight's decoder handles that we do **not** map yet. All are diagnostic / configuration
echoes, and every device-info channel is sent **only after a reboot** (`FF10FF`); in normal operation
only battery + depth arrive. So nothing here affects the live measurement — it is missing *diagnostic*
coverage, not data we rely on.

| Channel · Type | Milesight field | Why it may matter |
|---|---|---|
| `0xFF` · `0xFF` | `tsl_version` | diagnostic version |
| `0xFF` · `0x0F` | `lorawan_class` | Class A/B/C/CtoB the device runs |
| `0xFF` · `0xFE` | `reset_event` | reboot cause |
| `0xFF` · `0x1B` | `measuring_equipment` | the sensor's own configured rate + range_min/range_max |

Also not modelled:

* **Depth error sentinels**: a raw depth of `0xFFFF` means *sensor error* and `0xFFFD` means
  *over/under range* (on both `0x03/0x77` and the history channel). We currently treat these as plain
  out-of-range numbers (the `depth` limits `val_min -1 … val_max 500` reject them) rather than as
  explicit error states. A dedicated `depth_error` key would make the cause visible.
* **Downlink-response echo**: the sensor confirms executed downlink commands in an uplink (channel
  `0xFE`/`0xFF` + the command's type byte; `handle_downlink_response` in the vendor decoder). We send
  commands but do not decode the confirmation.
* **Further downlink commands** in `em500-swl-encoder.js` not wired here: time sync (`FF4A…`),
  calibration, alarms / thresholds, D2D, collection/report tuning, etc. Only reboot / read-status /
  report-interval are exposed.

Adding any of the four channels above is a one-line `mappings` entry each (plus EN/DE strings if shown
in the GUI); ask before adding, to avoid cluttering the entity list with rarely-seen diagnostics.

## 5. Time sync (DeviceTimeReq/Ans) — deliberately not implemented

The EM500 asks the network for the time in **every** uplink via the `DeviceTimeReq` MAC command
(`0x0D`). This is **part of the LoRaWAN standard** (1.0.3), not a Milesight feature — any 1.0.3 device
can send it. The correct answer is a `DeviceTimeAns` (also `0x0D`): 4 bytes seconds since the GPS epoch
(1980-01-06) little-endian + 1 byte in 1/256 s, i.e. `gps = unix_utc − 315964800 + 18` leap seconds,
sent as a MAC command (downlink FOpts, or FPort 0 with NwkSKey) in the RX1 window.

**We do not implement it, on purpose:** this project needs only live current values. Lost packets are
handled with substitute/estimated values, offsets and historical reconstruction **on our side**; we do
not depend on the sensor's own clock. The only thing the sensor's clock feeds is the timestamp of its
internal **Historical-Data** buffer (§3, channel `0x20/0xCE`), which we do not rely on.

If a future user *does* need it (e.g. to trust the sensor's buffered history after an outage), it fits
the existing Class A responder: add a downlink type that builds a `DeviceTimeAns` MAC command (NwkSKey,
GPS epoch + current leap seconds), send it **rate-limited** (e.g. once a day or on reboot — not every
uplink: EU868 duty cycle, and it would compete with the retransmit-coordination slots). Pointers:
`dl_*` and the decoder `downlink` block, [overview/OVERVIEW_DATAFLOW.md](overview/OVERVIEW_DATAFLOW.md) §2a.
