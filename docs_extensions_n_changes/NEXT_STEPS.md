# NEXT_STEPS - handoff and todo list

Living document: status, running verifications, next feature and backlog. Update it at the end of a
session; remove items once they are committed and verified.

Last update: 2026-12-14. **Released as `v1.1.0`** (section 0k): fixes the RP2040 freezing silently in
the device-config stream (a burst reservation through the single-packet `uart_link_can_send()`) that left
the ESP32 without any device — no telemetry, no archive, GUI frozen; device config now streamed in
fragments and committed atomically on the ESP32; gated alarms (`in_range` vd + threshold `needs`);
one central debug config per MCU with all periodic diagnostics off; hourly retention 48 → 720 h; host-side
archive mirror service.

Previous update: 2026-12-09. **Release 1.0 prep** (section 0j): debug domains disabled on both MCUs
(RP2040 `DEBUG_LORA`/`DEBUG_P2P`/`DEBUG_LITTLEFS`, ESP32 `DEBUG_LORA`/`DEBUG_UART`/`DEBUG_P2P`) plus the
ESP32 `LOG_MEM_INFO` heap-log loop; boot banner version `v1.1.0` (Seeed stock) → `v1.0.0`. Both MCUs built,
flashed and live-verified on the PC-connected unit (0 DBG / 0 MEM lines, banner `v1.0.0`); `click_deploy`
bundle synced (md5-identical to build). **Released as `v1.0.0`** (commit 3dd0d6b, annotated tag pushed to
origin/main) after a clean 3 h soak; GitHub release published with both firmware assets.
**SD-backed spill buffer** (section 0i): the estimated-time buffer now lives
primarily in a LittleFS spill file (`/data/pending_spill.bin`) — reboot-safe, bounded only by keeping ≥60 %
of the card free — so a node can buffer for weeks without a time source and retro-fill it all (paced,
non-blocking) once time returns; discarded on boot (keep-only-final-session). Built clean (`pio run`) and
**field-verified** (spill-to-disk past the RAM window, boot-discard, `Retro-fill armed +46 s` → paced drain
→ `Spill fully drained`, `arc_dump` seam monotonic 16 rec, quality flags preserved). Committed 3dd0d6b (part of the `v1.0.0` release). **Archive integrity under unreliable time** (section 0h): a node on
estimated time buffers instead of archiving a drifting timestamp and retro-fills on resync; history graph
dims to 50 % meanwhile. Built clean and **field-verified** (buffer → MESH adoption → `+632 s`/`+65 s`
retro-fill → monotonic seam, display un-greyed). Committed e8747c8. **Time provenance / quality in the P2P mesh** (section 0g): mesh time now carries
a tier (NTP / MESH / ESTIMATED / NONE) + hop + NTP ref so a trustworthy clock propagates and an SD-fallback
guess never does (worst cases 1 & 2), plus a reactive TIME offer that fixes a fresh node getting values but
no time. Also: brightness learning now weights both bounding anchors by proximity, field-tuned brightness
defaults + `display_get`/`display_set` tty tooling, de-rounded day-curve timer. **rc6** (section 0f):
touch/scroll fix (FT5x06 kept in Active scan) — **user-confirmed smooth/acceptable** — plus a `screenshot` +
`goto` console tooling and a refreshed `assets/` screenshot set. **rc5** (section 0e): MQTT broker settings GUI (broker modal editing
`/config/mqtt.json`, write-back via UART 0x4A, LAN broker search via mDNS incl. HA-host fallback).
**rc4**: bar_scale_mode persistence moved to `/gui/storage/prefs.json` + load-timing fix.
**rc3** (section 0c): display brightness day-curve + learning + night-off
window + perceptual gamma + finer slider, and a project-font fix (umlauts + LVGL symbols). **rc2**
(section 0b): horiz_bargraph scale modes (LIN/DS/FOC) with long-press
cycling, footer readout, SD-persisted default (FOC). **rc1** (section 0): chart-query blocking + two
boot-log-noise fixes, flashed and baked on the listener. **Beta 2** (commit "feat: beta 2 ..."): the fixes of section 1 are verified, the
detail page of section 3 is verified on the test unit, `interval_sec` (3.4) still needs its field test. The outdated upstream
`TASKS.md` and the archived `docs_extensions_n_changes/old/` were removed (git history keeps them).

---

## 0k. Release 1.1 (2026-12-14, released as `v1.1.0`)

**1. Device-config stream froze the RP2040 (the main fix).** Symptom on the unit after flashing the
`needs` firmware: ESP32 `Ignored frame from unknown DevAddr 0x05975DC9`, GUI showed no packets, a tap on
the level graph logged `Device 0x05975DC9 not found`, and the archive stopped. Root cause, proven by a
dual-console capture: `SYS_STATE_STREAM_DEV_CFG` gated the per-device burst (config + its `0x46` MQTT
packet) with `uart_link_can_send(LORASENSORS_STREAM_CHUNK_SIZE)`. `can_send()` is a **single-packet** check
and returns false for anything above `UART_LINK_MAX_PACKET` (1536 B). `needs[16]` × 8 thresholds grew
`lora_device_config_t` from 1260 to 1388 B, the burst from 1479 to 1607 B → the gate was permanently false
and the state machine never reached `RUNNING` (no stream, and no bucket flush / aggregation / SD-reload
check either). The `static_assert` only covered one packet (1391 B), not the reservation. Fix:
* `uart_link_can_queue(ring_bytes)` — ring-space check for a multi-packet burst; the stream uses it.
* `static_assert(LORASENSORS_STREAM_CHUNK_SIZE <= UART_LINK_TX_RING_BYTES)` (burst always fits a drained
  6 KB ring) and `static_assert(4 + sizeof(alarm_entry_t) <= UART_LINK_MAX_PACKET)` for the alarm stream.
* A stall in `STREAM_DEV_CFG` longer than 5 s is now logged instead of silent.

**2. Device config in fragments, committed atomically.** `0x3F` now carries ≤512 B fragments (header
`wire_ver, dev_idx, total_devs, frag_idx, frag_count, total_bytes`; `LORA_DEV_CFG_*` in `rp2040.h` ⇄
`indicator_rp2040.hpp`), so the struct may grow past one packet. The ESP32 stages them and swaps the whole
set into `g_devices` only when every device is complete; `0x35` no longer clears the live list. A wire-version
or struct-size mismatch (one MCU flashed stale) is logged as `WIRE MISMATCH` and the previous set is kept.
Verified: `Streamed Device [1/1] … in 3 frag(s), 1388 B` → `Committed 1 streamed device(s) atomically`.

**3. Gated alarms, Phase 1.** `calculation: "in_range"` virtual decoder (1.0 if `min ≤ x < max`, else 0.0)
and threshold `"needs": "<channel>"`: the alarm is armed only while the gate channel is non-zero; a closed
gate resets the damping counter and resolves an active alarm; an unknown or stale (>1 h) gate counts as
**armed** (fail-safe). See [ALARM_GATING.md](ALARM_GATING.md). Damping semantics unchanged (N+1 samples).

**4. One debug config per MCU.** ESP32 `main/util/debug_log.h`, RP2040 `rp2040/src/debug_log.hpp`; every
switch `#define NAME 0|1`, `#ifndef`-guarded (`-DNAME=1` overrides), always tested with `#if`. Scattered
ESP32 switches moved in; the split `RP2040_LINK_DIAG` (collect) / `UART_LINK_DIAG` (print) became one
`UART_LINK_DIAG`; RP2040's duplicate `UART_LINK_DIAG` in `uart_link.hpp` removed. Off for the release:
`UART_LINK_DIAG`, `LV_PORT_RENDER_DIAG` (`[RENDER]`), new `LORA_RF_DIAG_LOG` (the 30 s `[RF]` line only;
the radio-side reads and the noise-episode events stay), new `LORA_IRQ_TRACE_LOG` (`RAW SX1262 IRQ` per
interrupt; the IRQ counters stay).

**5. Other.** Reference device JSONs: hourly retention of depth / flowrate 48 → 720 h. Host-side archive
mirror (`scripts/sensecap_archive_mirror.py`, systemd user service, see `scripts/DIAGNOSTIC_SERVICES.md`).
UART speed stays as is (decided against, see backlog note).

**Version.** `PROJECT_VER` and the boot banner `VERSION` are `v1.1.0`. Correction to 0j: `PROJECT_VER`
takes precedence over `git describe` and was already `"v1.1.0"` (Seeed stock leftover) at the `v1.0.0`
release, so HA showed `sw_version v1.1.0` for that release — not `v1.0.0` as noted below. Both values are now
bumped together (comment in `CMakeLists.txt`).

**Verification.** Both MCUs built and flashed on the PC-connected unit; dual-console capture of the
stream (above); user-confirmed: the level-graph tap opens the threshold config again, and the first frame
after the fix decoded end to end (`depth 108 cm`, `volume 4.32 m3`, `inalarmrange 0` — correct, gate closed
above 100 cm). No multi-hour soak for this release. Known data gap on that unit: no archive from ~11:10 to
~12:50 CET on 2026-12-14 (frames were dropped while the device was unknown). `click_deploy` synced
(md5-identical to the builds).

## 0j. Release 1.0 preparation (2026-12-09, released as `v1.0.0` — commit 3dd0d6b)

Quieting the firmware to "status + important only" for the release build and fixing the stale version hint:

* **Debug domains off, both MCUs.** RP2040 `rp2040/src/debug_log.hpp`: `DEBUG_LORA` / `DEBUG_P2P` /
  `DEBUG_LITTLEFS` commented out (SD/UART/I2C were already off). ESP32 `main/util/debug_log.h`:
  `DEBUG_LORA` / `DEBUG_UART` / `DEBUG_P2P` commented out. The important events stay — they use
  `LogSerial`/`ESP_LOGI` directly, not the `DBG_*` macros (e.g. `[STORAGE] …`, `Time synchronized`,
  `[LINK]` 30 s link stats, WiFi/SNTP). Re-enable a domain by un-commenting its `#define`.
* **ESP32 heap-log loop off.** `main/main.c` `LOG_MEM_INFO` `1` → `0` — the `while(1)` at the end of
  `app_main` that logged `MEM: DRAM/PSRAM` every 10 s is now compiled out (the sibling `_heap_monitor_task`
  was already commented). `app_main` now returns after init, which is fine (other FreeRTOS tasks run on).
* **Boot banner version.** `main/main.c` `#define VERSION` `"v1.1.0"` (Seeed stock) → `"v1.0.0"`. The HA
  `sw_version` (`esp_app_get_description()->version`) comes from `git describe`, so tagging `v1.0.0` at
  commit makes HA show the clean release version instead of `rc6-9-g…`.

Not touched (deliberate): the IDF WiFi stack's `retry to connect to the AP` logging (reflects a real
condition — the PC-connected unit's configured AP is unreachable; suppressing IDF logs would hide genuine
WiFi diagnostics); the `main/sensor/sensor_model.c` per-sample log is already runtime-gated to `ESP_LOG_NONE`
(`VIEW_LOG == 0`).

Both MCUs built, flashed and live-verified (0 DBG, 0 MEM, banner `v1.0.0`), `click_deploy` synced.
Committed, tagged `v1.0.0` and pushed (3dd0d6b) after a clean 3 h soak (64 baseline boots, 0 crash
signatures, 0 unexpected reboots, time held NTP/LoRa-Accurate); GitHub release published with both
firmware assets. `git describe` = clean `v1.0.0`, so HA `sw_version` reports exactly `v1.0.0`.

---

## 0i. SD-backed spill buffer — reboot-safe, ~unbounded (2026-12-09, released as `v1.0.0` — commit 3dd0d6b, field-verified)

Follow-up to §0h: the estimated-time buffer was the volatile 1024-record RAM ring (≈ 1.3–8.5 h depending on
channel count, lost on every power cycle). Now, whenever LittleFS is mounted and time is untrusted, records
go straight to the **spill file** `/data/pending_spill.bin` (same `pending_record_t` layout, append-only).
Design agreed with the user:
* **Scratch primary, RAM fallback:** `archive_write()` spills to disk; the RAM ring is used only while
  LittleFS is unavailable (card out / USB-MSC) and is migrated onto the spill tail on the next tick.
* **Keep-only-final-session:** a leftover spill from a previous boot is discarded in `spill_boot_check()`
  (pre-reboot data is not exactly datable without an RTC — the off-duration is unmeasurable). So no session
  markers; the drain sees only current-session records and applies **one** exact offset.
* **≥60 % free, live-checked:** `spill_has_budget()` via `littlefs_driver_free_bytes()`/`total_bytes()` (new),
  evaluated at spill time (not a boot snapshot). 60 % (not 30 %) because at drain time the full spill and the
  copy it writes into the archive coexist. Over budget → overflow into the RAM ring.
* **Drain (`spill_drain`, paced ≤32/tick in the 1 Hz loop):** `read_at` batches → `pending_prepare()` applies
  the armed offset to retro-fill-flagged records → `arc_append` oldest-first; file `remove()`d when empty.
  Live values during a long drain append to the spill tail (no marker) → written after the backlog
  (monotonic). Crash-safe: a mid-drain reboot discards the spill (keep-only-final-session), so no duplicates.
* **`retrofill_arm`** now just stores the single offset (`s_retrofill_offset`/`armed`); `pending_prepare()`
  applies it per record for ring and spill uniformly (no in-place file edit).

Files: `rp2040/src/data_storage.cpp` (spill_* helpers, archive_write, drain, retrofill_arm, init),
`rp2040/src/littlefs_driver.cpp`/`.hpp` (`free_bytes`/`total_bytes`). No ESP32 change. Built: `pio run`
clean (RAM 62.4 %). Switch `CISTERN_BUFFER_ON_UNTRUSTED_TIME` (default 1; 0 = legacy RAM-only §0h behavior).

Field-verified 2026-12-09 on the PC-connected unit (isolated, no AP → ESTIMATED, time source via P2P master):
spill grew across a reboot boundary (`Spilled (time estimated): … (N on disk)`, `Flush`=0); power-cycle
mid-buffer → `Discarded stale spill of a previous session (keep-only-final-session)`; master on → P2P time →
`Retro-fill armed: offset +46 s (11 on disk + 0 in RAM pending)` → `Spill fully drained to archive` in ~2 s
(paced); `arc_dump depth raw` showed 16 strictly-monotonic records, all estimate-grid slots shifted by the
one +46 s offset, the first post-sync live value trailing without offset, and the per-record quality flag
(REAL/HOLD/ESTIMATED = fresh uplink vs. hold, independent of time trust) preserved through the drain.
Deliberately skipped: USB-MSC out/in RAM-fallback migration (user call); the ≥60 % cap overflow is not
practically reproducible on a 1 GB card with 28 B records.

---

## 0h. Archive integrity under unreliable time — buffer + retro-fill (2026-12-09, COMMITTED e8747c8, FIELD-VERIFIED)

Follow-up to §0g, found by verifying node 0xA140 in SD-fallback (no AP, no peers): a node on estimated time
wrote fresh samples **into the archive with the drifting estimated timestamp** (`Flush SUCCESS` at 08:56:10).
The RP2040 write gate `data_storage_is_time_valid()` accepted any time ≥ sentinel; the 0x01/0x02 flag gated
nothing. User decision: while there is no trustworthy time, buffer live values and retro-fill the archive once
real time arrives; dim the whole history graph meanwhile.

Implemented:
* **RP2040** (`rp2040/src/data_storage.cpp`/`.hpp`, `rp2040/src/main.cpp`):
  * `g_time_trusted` / `data_storage_time_is_trusted()` = `TIME_FLAG_ACCURATE` (NTP/MESH), set in
    `data_storage_set_time_valid()`.
  * `archive_write()` buffers into the **existing** `g_pending` ring when not trusted, marking the record
    with `PENDING_FLAG_RETROFILL` (high bit of the `level` byte → **zero extra RAM**); `flush_pending()`
    defers marked records until trusted; aggregation gated on `archive_writes_allowed()`.
  * Resync hook in the `0x3A` handler: captures `offset = real − estimated` **before** `settimeofday`, calls
    `data_storage_retrofill_arm(offset)` which shifts each buffered ts and clears the bit; the normal paced
    drain (≤ 32/tick) then back-dates them oldest-first ahead of live writes (keeps `arc_scan_range`
    monotonic-ts invariant).
  * Feature switch `CISTERN_BUFFER_ON_UNTRUSTED_TIME` (default 1; 0 = legacy).
* **ESP32**: `sync_61s_timer_cb` flag now `tier ≥ MESH ? 0x01 : 0x02` (`main/wifi/sntp_service.c`) — a MESH node
  no longer demotes to ESTIMATED after 61 s. `horiz_bargraph.dim_history` (whole graph → 50 %) driven by
  `lora_time_tier_get() < TIME_TIER_MESH` in `cistern_clock_timer_cb`; footer clock prefixed `~` when estimated.

Built clean: `pio run` (RAM 62.1 %, unchanged) + `idf.py build`.

Known limits / to confirm in the field test:
* RAM buffer (~8 h / 10 ch, FIFO-drop oldest) is **lost on a reboot before resync** (trade-off vs. the old
  reboot-safe-but-drifted flash records — user chose RAM buffering).
* A long estimated window may leave an **hour/day aggregate gap** (raw is complete after retro-fill).
* A node that **never** reaches NTP/MESH never archives (in a real mesh it adopts MESH time, so unaffected).

Field-verified 2026-12-09 (father's keyholder node on USB, master 0xA534 at the window):
* Isolated SD-fallback phase: recovery → ESTIMATED, no TIME propagation, display grey (`dim_history`),
  `battery_soc` holds **buffered** (7 pending), `Flush SUCCESS` = 0 — archive untouched. (Direct sensor RX
  was marginal that session — drizzle: 2 preambles at the 5-min cadence, 1 hdr ok, 0 rx done — an RF/range
  issue, not firmware.)
* On powering the master: `P2P v2 TIME from 0xA534 (tier 3, hop 0)` → adopted **MESH hop 1, flag 0x01**;
  `Retro-fill armed: corrected 7 record(s) by +632 s` → `Flushed 7 queued records (0 left, 0 dropped)`;
  display un-greyed (all bars blue); subsequent syncs stay `(Accurate)`.
* Monotonicity (arc_dump battery_soc raw): strictly increasing across the seam (…`1796806800` 10:00:00 →
  `1796807732` 10:15:32), no duplicates/out-of-order, the dark period left as a real gap. **Minor cosmetic
  note:** back-dated ts are off the clean 5-min grid by `offset mod interval` (here +32 s) — harmless for raw
  storage, hour aggregation and chart bins; a grid-snap was avoided to prevent collisions/reordering.
* Not yet exercised: direct-RX archiving with the node's *own* MESH-synced (NTP-less) clock once reception
  is good; a reboot *during* the estimated phase (RAM-buffer loss, by design); a long (> 8 h) estimated window.

---

## 0g. P2P time provenance / quality of 2026-12-08 (committed 726fe2d; partial field test — 3-node 2 h comms+NTP clean, worst-cases 1 & 2 and fresh-node still to run)

Found during the 3-device test: a fresh node received values via P2P but **no time**, even after minutes.
Root cause (not the suspected duplicate-suppression — the piggyback UTC is applied before the dup check):
with retransmit enabled, a master hands out time **only** via its own retransmit's piggybacked UTC, and the
CLAIM slot is **not** time-weighted — so a timeless node can win the slot, retransmit with `UTC=0`, and the
time-holder holds its retransmit back → its good time never airs; the standalone-TIME fallback only fires
after ~1 h. CLAIM stays un-weighted on purpose (relaying the actual water level always has priority).

Implemented (ESP32 only; `main/lora/lora_model.c`, `main/lora/lora_model.h`, `main/wifi/sntp_service.c`):
* **Time tier** carried with every mesh time: `NONE` / `ESTIMATED` (SD-fallback guess) / `MESH` (adopted from
  an NTP-rooted peer, with hop count) / `NTP` (own SNTP, fresh or free-running). Set on SNTP sync
  (`lora_time_mark_ntp`), on SD recovery (`lora_time_mark_estimated`), on adoption.
* **TIME frame (0x3) format change:** `UTC(4) · QUAL(1: tier<<6 | hop) · NTP_REF(4)` = 19 B (was 15). Old
  builds size-reject it, but the **RETRANSMIT frame is unchanged**, so values keep flowing across a mixed
  flash; only cross-version time-sync pauses. `NTP_REF` = origin's last real-NTP UTC (absolute → hop-safe
  freshness compare).
* **Adoption by provenance** (`time_should_adopt`): never adopt < MESH (so SD-fallback/none never
  propagates → **worst case 2** holds); own fresh NTP (< 6 h) wins; stale NTP may switch to a fresher
  `NTP_REF`; MESH prefers direct NTP, then fresher origin, then fewer hops. **Worst case 1** (one USV
  survivor at NTP tier) leads the mesh automatically.
* **Piggyback rule:** a node piggybacks its UTC on a retransmit only when tier ≥ MESH, else `UTC=0`. A valid
  piggyback therefore means "NTP-rooted" and is adoptable without a provenance byte (only to upgrade a
  NONE/ESTIMATED node; a later TIME frame refines hop/ref).
* **Reactive TIME:** hearing a retransmit with `UTC=0` while holding tier ≥ MESH schedules a prompt jittered
  standalone TIME (not the 1 h fallback); cancelled as soon as any valid mesh UTC is heard, so one holder
  answers. This is the actual fix for the fresh-node case.
* **NONE policy:** live values + alarm-threshold evaluation allowed, archiving never. *(Superseded by §0h:
  ESTIMATED now also does not archive directly — it buffers + retro-fills.)*

Verified on the bench (single node): clean boot, SNTP sync, TIME broadcast now logs `tier 3, hop 0,
ntp_ref …`. **TO FIELD-TEST (3 devices, needs RF):** WC1 = one NTP/USV node leads; WC2 = all SD-fallback →
no cross-sync; fresh node now gets time within seconds via the reactive TIME; `NTP_REF`/age best-source
selection when an NTP node's own clock is stale. Docs: OVERVIEW_DATAFLOW §3.2 (frame table + "Time
provenance / quality"). Revert = this commit.

---

## 0f. Touch/scroll fix + screenshot/goto tooling of 2026-12-07 — tag `rc6`

**Touch/scroll fix (user-confirmed).** The sluggish/stepwise scrolling and the missed horizontal
settings-tileview swipe (open item from 0e) were **not** a rendering problem. A touch diagnostic in
`main/lv_port.c` (`touchpad_read` + the `[RENDER]` line: pressed reads, duplicate-coordinate reads, max
per-read jump) measured the old firmware at `tp reads 314, dup 234, jump max 60 px` → **75 % of reads
returned the previous coordinate**. LVGL polls the indev at ~100 Hz; 75 % dup = the FT5x06 updated at
~25 Hz, the **Monitor-mode** rate (`1000/PERIODMONITOR`, PERIODMONITOR=40 ms): the controller dropped
into the slow Monitor scan during drags → coarse ~60 px steps.

Cause: `components/i2c_devices/touch_panel/ft5x06.c` `ft5x06_init()` set PERIODACTIVE / TIME_ENTER_MONITOR
/ PERIODMONITOR but **never wrote `ID_G_CTRL` (0x86)**, leaving auto-switch-to-Monitor at its default.
Fix: write `ID_G_CTRL = 0` (keep Active scan, never auto-enter Monitor) and raise `TIME_ENTER_MONITOR`
to 255 s as a safeguard; PERIODACTIVE stays 12 ms (~83 Hz). Boot clean, `touch read errors 0`. The user
confirmed scrolling is now smooth and the device is cleanly operable; phone-speed flicking is not
reachable (old controller + ~100 Hz poll is the ceiling), which is acceptable. Revert = drop the two
register writes. The `[RENDER]` touch counters stay in (cheap, useful).

**Screenshot + goto console tooling.** `screenshot [step]` (`main/display/screenshot.c`, own 8 KB task)
snapshots the on-screen page (active screen, or the top-layer modal when shown) as RGB888 and streams it
base64 to the console (`SHOT_BEGIN … SHOT: … SHOT_END` + CRC32); `scripts/decode_screenshot.py <log>`
makes a PNG (stdlib only, BGR→RGB, CRC-checked). Needs `CONFIG_LV_USE_SNAPSHOT=y`. `goto <page>` opens a
named page from the console (`settings`, `settings2`, `lora`, `alarm`, `sd`, `thresholds`, `leveldetail`,
`battery`, `display`, `broker`, `wifi`) via `lv_async_call` / `VIEW_EVENT_SCREEN_START`, so screenshots
(or a future PC helper tool — user's intent) reach any page without a finger. Needed a public
`settings_view_show_tile()` and reused the public openers (`lora_diag_view_show`, `alarm_view_show`,
`sd_view_show`, `device_config_controller_open_thresholds`, `key_detail_view_show[_ex]`). Documented in
OVERVIEW_ESP32 "Touch / Screenshots".

**`assets/` refreshed.** Removed the 6 old upstream HA/MQTT screenshots; added a current set captured with
the new tool (full 480×480): `settings_1/2`, `lora_diagnostics`, `alarms`, `alarm_settings` (depth
thresholds), `sd_management`, `level_detail` (flow/level 24 h), and `cistern_view` (main page, 10 min
after reboot). **Not captured:** a dedicated "time settings" page — no standalone opener was found; ask
the user where it lives (likely part of WiFi/SNTP or display). The README/GitHub page that references
these is a later task.

---

## 0e. MQTT broker settings GUI of 2026-12-07 — tag `rc5`

`main/mqtt/broker_view.c` (new) handles `SCREEN_BROKER_MODAL` (the Settings→Broker tile was a dead
placeholder). Scrollable modal (fixed header, project font, shared TEXT/NUMBER keyboard) editing every
`mqtt.json` field (scheme/host/port split, password masked). Opens pre-filled from `/config/mqtt.json`
(`rp2040_read_file_from_sd` + cJSON); on Back builds mqtt.json → UART `0x4A` (`rp2040_send_mqtt_cfg`,
acked `0x4B`) → RP2040 writes `/config/mqtt.json` atomically → `mqtt_bridge_on_rp2040_cfg_reload()`.
LAN broker search via `espressif/mdns` (`_mqtt._tcp`) + HA-host fallback (`_home-assistant._tcp` → host
with default 1883, labelled "HA:"). i18n `broker.*` EN+DE. Verified: save path (status=1, mqtt.json
written), mDNS query runs (0 found here — no broker advertises `_mqtt._tcp`; HA does advertise itself).

Resolved: **touch/scroll responsiveness** — fixed and user-confirmed; see **section 0f** (the FT5x06 was
dropping into Monitor-mode scan during drags).

---

## 0c. Display brightness + font fix of 2026-12-07 — tag `rc3` (Phase 2 of the display-settings tree)

Brightness control (ESP32, NVS blob `bl_ctrl`, versioned, independent of the legacy `display` blob;
`main/display/display_model.c`, `display_view.c`, `view_data_types.h`):
* **Perceptual gamma** backlight curve (`_bl_pm_to_duty`, γ=2.2 + min-duty floor); the slider is per-mille
  (0.1% steps) for fine control. % is stored/learned as whole percent.
* **Day curve** (`BL_MODE_SCHEDULE`): 4 anchors Morning/Noon/Evening/Night (time + %, Night optional),
  linear interpolation with midnight wrap, evaluated every 30 s at valid time; the day-off `Night`
  anchor only dims. **Field-tuned defaults (2026-12-08):** mode default **SCHEDULE** (Auto is the
  out-of-the-box behaviour; falls back to the manual brightness until the clock is synced), curve
  06:00/50, 12:00/50, 19:00/39, 22:30/30, manual-brightness fallback 50 %, night display-off **OFF**
  by default (preset 23:00→05:30 if enabled). Applies to freshly flashed units; existing units keep
  their NVS. Readable/settable over tty via `display_get` / `display_set` (OVERVIEW_ESP32 tooling);
  `lux_source` reports `avail=0` (no lux datapoint source exists yet — Phase 3).
* **Learning:** in Auto, moving the brightness slider shifts **both** anchors bounding "now" toward the
  chosen %, weighted by temporal proximity (`dA=(1-pos)*k`, `dB=pos*k`, `k=D/((1-pos)^2+pos^2)`), so the
  curve passes through the chosen % exactly now (persisted, debounced to the 30 s tick). The nearer anchor
  absorbs more of the change (all of it at a slot edge, an even split at the midpoint); the bounded
  denominator avoids the old "nearer-anchor-only" blow-up/clamping near `pos=0.5` (fixed 2026-12-08). The
  slider reflects the live curve value when the page opens.
* **Night-off window** (independent of the inactivity sleep): display off in a from/to window; a button
  click wakes it and keeps it on until the next window start. Fields reused the former `_reserved[5]`.
* UI: scrollable Display page (fixed header so Back is always reachable), anchor-row editor + roller
  time-picker + night-off controls, Auto switch. Event `VIEW_EVENT_BL_CTRL_APPLY`.

Font fix (see [[gui-fonts]]): `ui_font_font0` (20 px, project min) and `ui_font_font2` (30 px)
regenerated with `lv_font_conv` to merge LibraSans (Latin-1 + umlauts + €) **and** the LVGL FontAwesome
symbol set, so one project font renders text, umlauts and icons. Montserrat removed from the Display
page + footer, header, sd_view, sensor_view, settings_view, battery_icon, trend_graph (mapping ≤20→font0,
≥24→font2). Convention documented in OVERVIEW_ESP32 "Fonts".

Open: 3-device real-life P2P test (user flashes 2 more units at this state) — watch retransmit behaviour,
competing effects, P2P reception. Next feature: Phase 3 (generic lux-sensor auto-brightness).

---

## 0b. horiz_bargraph scale modes of 2026-12-07 — tag `rc2` (Phase 1 of the display-settings tree)

The cistern history bars (`main/gui/horiz_bargraph.c`) got three Y-axis scaling modes so small changes
near a full tank stay visible:
* **LIN** linear over the device range; **DS** dynamic zoom to the data band (lower padding = 10% of
  full scale); **FOC** non-linear magnifier (data band gets the middle 50% of height, two amber focus
  lines). DS/FOC rescan the visible bars on each history refresh, not on every live tick.
* **Long-press** on the bars cycles LIN→DS→FOC; short tap still opens the detail page
  (`LV_EVENT_SHORT_CLICKED` vs `LV_EVENT_LONG_PRESSED`). Footer right shows the mode + band, e.g.
  `Fokus 100-120 cm` (i18n EN+DE: Linear/Dynamic/Focus · Linear/Dynamisch/Fokus).
* **Persisted** in **`/gui/storage/prefs.json`** (general GUI settings store, flat dotted key
  `cistern_view.horiz_bargraph.bar_scale_mode`=`foc`). ESP32 cycles in RAM, reads prefs.json
  at start (`rp2040_read_file_from_sd` + cJSON) and sends a debounced (~2.5 min) UART `0x49`
  (`rp2040_send_gui_pref`); RP2040 writes the file (`lorasensors_save_gui_pref_to_sd`). Default **FOC**.

> Correction: rc2/rc3 first wrote this into the *device* JSON (`display_config.cistern_view…`).
> That was the wrong place (devices/ = sensor configs) and it never actually persisted on the card.
> Moved to `/gui/storage/prefs.json`; `bar_scale_mode` removed from `tank_display_config_t`.

Next: Phase 3 (generic lux-source auto-brightness). See the plan file.

---

## 0. Log-analysis fixes of 2026-12-06 — tag `rc1` (committed, verified on device)

Three independent findings from a log review, all flashed and baked ~3 h on the listener (steady state:
chart queries fast, no resets, no UART errors, no stray log lines, flushes healthy).

| Area | Files | What / why |
|---|---|---|
| Chart query blocked the UART loop | `rp2040/src/archive_store.cpp/.hpp` | `arc_scan_range` opened every segment from the oldest and skip-probed each one (an lfs metadata walk, ≈55–60 ms each); the recurring 5-minute Zone 2 GRID query took up to 311 ms and stalled loop1 (RX/TX/SD). Fix: a RAM hint `newest_first_ts` lets a recent window start at the newest segment with **zero** file I/O (24/7 hot path, measured 311 ms → 22–27 ms); older windows binary-search the start segment by first-record ts (probe at offset 0 = one open, no `lfs_stat`) instead of a linear skip (boot full-span 482 ms → 237 ms, 7-day LTTB ≈1100 ms → ≈550 ms). Semantics unchanged; the hint is cleared on segment creation and set only after a successful append, so a failed write never leaves a stale (too-old) hint. |
| Boot "uart driver error" noise | `main/rp2040/rp2040.c` | A send could reach `_uart_write_safe` before `esp32_rp2040_comm_task` installed the UART driver, which ESP-IDF logged as a driver error. A `volatile bool s_uart_ready` guard drops such early sends; set once right after `uart_set_pin`. |
| Missing `/gui/lang/` override logged as error | `rp2040/src/main.cpp` | A missing optional language file in the READ_FILE handler logged "File not found or read error"; builtin EN/DE cover the UI, so these are expected. Silenced for the `/gui/lang/` prefix only; every other missing file still logs. |

Not changed on purpose: LTTB level selection still reads raw for the full 7-day width (quality/cost
tradeoff, only on a user-opened 7-day graph).

---

## 1. Fixes of 2026-11-19 (committed, verified 2026-11-20)

| Area | Files | What / why |
|---|---|---|
| LoRa freeze (IRQ race) | `components/lora/radio.c`, `main/lora/lora_model.c` | SX1262 IRQ register was read and cleared by two tasks (poll + DIO1 path via IO expander); a lost TxDone left the radio in standby, listener stopped receiving. `RadioOnDioIrq` only sets `IrqFired`, the LoRa task owns all SPI. TX watchdog (8 s), RX watchdog (chip mode every 2 s). |
| LoRa: foreign-task radio access | `main/lora/lora_model.c/.h` | Found 2026-11-19 by the RX watchdog (chip mode 2 right after each hourly SNTP sync): `lora_model_enqueue_time_broadcast()` ran in the SNTP task and called `Radio.Random()`, which switches the SX1262 to STDBY_RC with all radio IRQs disabled. Jitter now via `esp_random()` (all 4 call sites); SNTP only hands the UTC over (`s_pending_time_bcast_utc`), the LoRa task enqueues. |
| Ghost touches | `components/bsp/src/indev/indev.c`, `indev_tp.c`, `components/i2c_devices/touch_panel/ft5x06.c`, `main/lv_port.c` | I2C read error returned `ESP_OK` with uninitialized `indev_data` → random / clamped (0,0) press = settings gear. Errors now propagate, last valid state kept, FT5x06 status masked (1..5 points, lift-up / no-event ignored). `[RENDER]` line shows `touch read errors N`. |
| Docs | `docs_extensions_n_changes/overview/OVERVIEW_ESP32.md` | Radio ownership, watchdogs, RNG rule. |

Flash state: slave = LoRa IRQ fix + touch fix (not yet the time-broadcast / RNG fix). Master = LoRa IRQ
fix only (kept on purpose as ghost-touch reference).

## 2. Running verification: P2P / reception gaps (since 2026-11-29)

Symptom (user): roughly hourly 3 grey (substitute) bars + 1 black (gap) in the 5-minute depth bars,
sometimes a single grey bar. Topology: two masters with the session keys and TTL 2 (father's node,
this node at the user); both may receive the sensor directly and both retransmit in the same random
window 1.5–2.8 s after the uplink. Archive rule: a grey bar is a really missing frame (an empty bucket
becomes ESTIMATED once `last_rx + 300 + 15 + 6 s` passed); "3 grey + 1 black" = ≥ 4 missing frames.

Tooling:

```sh
systemd-run --user --unit=sensecap-logger python3 $PWD/scripts/sensecap_serial_logger.py   # absolute path: systemd-run starts in ~
systemctl --user stop sensecap-logger                                                 # before flashing
echo "lora_scan 863 870 25" > ~/sensecap_logs/esp32.cmd                                # console command via FIFO
python3 scripts/sensecap_gap_analyze.py [--since "YYYY-MM-DD HH:MM"]                   # per-FCnt report
systemd-run --user --unit=sensecap-deaf-probe python3 $PWD/scripts/sensecap_deaf_probe.py   # auto rssi/scan on a deaf radio
journalctl --user -u sensecap-deaf-probe                                              # what the probe did
echo "arc_dump depth raw 240" > ~/sensecap_logs/rp2040.cmd                             # RP2040 archive as CSV
echo "lora_rx" > ~/sensecap_logs/esp32.cmd                                             # KNOWN / UNKNOWN / NEIGHBOUR tables
echo "lora_p2p_neighbour A534 05975DC9:-95:7" > ~/sensecap_logs/esp32.cmd              # inject a NEIGHBOUR beacon (standalone test)
```

The analyzer classifies every FCnt as direct / P2P (forwarded or duplicate) / missing, lists IRQ events,
own TX and noise around each missing frame, radio silence periods and archive substitutes without loss.

Findings 2026-11-29 evening (listener = user node, firmware beta2 + RF diagnostics):
* 22:49:52 – 23:06 (reboot): RSSI sample stuck at −74 dBm (floor −97), **no IRQ at all** for 16 min
  although the sensor sends every 5 min; chip mode RX, sync word ok, no watchdog. Gone with the reboot;
  a scan right after showed no carrier 863–870 MHz. Suspect: a deaf radio state that only a reconfigure
  (own TX → `lora_model_restore_rx`, e.g. the hourly SNTP time broadcast) ends. Device errors are logged
  since 23:13 to catch PLL / TCXO faults when it recurs.
* Own retransmit started 0.3 s into the reception of the other master's retransmit (header valid) and
  aborted it: there is no listen-before-talk and no suppression of a retransmit already heard.
* Direct reception works at the moment (−92 dBm, SNR +2), unlike earlier (snow / dry air).

* CLAIM (user design: announce every transmission incl. FCnt, everyone else stays silent): in all
  states since 2026-10-06 (git and the manual archives in ~/Code) the CLAIM (`0x01`, DevAddr only) is
  sent only before a **downlink** reaction and only purges downlinks; P2P retransmits and time
  broadcasts are never announced. `OnCadDone` exists, `Radio.StartCad()` is never called (no LBT).
* Bus sharing: every IO expander / touch access is one I2C transaction under the `i2c_bus` mutex
  (`components/bus/i2c_bus.c`), so no electrical collision. Remaining race: `tca9535_set_level`
  read-modify-writes the shared `output_reg` shadow without a lock; besides the LoRa task (NSS, RST)
  only `indev_reset()` writes at runtime (after 100 consecutive touch read errors, logged as
  `indev_tp_read err, reset...`). During the deaf episode: 0 touch read errors, no reset.
* The device radiates into the band: −86..−90 dBm at 864.0 MHz = 72nd harmonic of the 12 MHz RGB
  pixel clock (not on the 868.3 MHz channel).

* Archive history (RP2040 `arc_dump depth raw 240`, 20.11. 20:30 – 29.11. 23:35, 2631 buckets: 2262
  REAL, 77 ESTIMATED, 3 HOLD, 289 without record; long blocks = device off / reboots / flashing):
  short outages last 4–11 buckets (20–55 min), start uniformly over the minute of the hour, almost only
  between 08 and 23 h (one at 05:05), and became much more frequent: about 1/day on 21.–26.11., then
  6 (27.), 5 (28.), 9 (29.). **But they end at a fixed minute of the hour per boot** (first REAL bucket
  after the outage): `:00` on 21.–26.11. (8 of 8 multi-bucket outages), `:30` on 27.11. morning, `:20`
  from 27.11. noon to 28.11. (11 of 11), `:35` / `:20` on 29.11. SNTP resyncs every 3600 s after boot
  (`CONFIG_LWIP_SNTP_UPDATE_DELAY`) and each sync sends the P2P time broadcast → the outage ends with
  the first sensor frame after the node's **own hourly TX**. Single-bucket losses do not follow this.

* User notes 2026-11-29 23:53: long blocks without records = no power. The node stood alternately at
  the window and next to the TV (times not noted), so reception conditions changed. Suspect TV /
  soundbar (outages 08–23 h); TV and satellite receiver were switched off at **00:46 on 30.11.**
  (correction of the user, 30.11. morning). Father's node sits on a DC UPS; user checks there on 30.11.
  A stuck TX of the father's node cannot explain −74 dBm here (its frames arrive at about −97 dBm).

Findings night 2026-11-29 23:43 → 2026-11-30 09:34 (node at its normal place, direct reception all night):
* FCnt 24012..24130: 118 of 119 received (all directly), 1 missing (24071, 04:38:39).
* **Second desense episode** 04:35:38 – 04:42:54 (435 s), after the TV was off: RSSI constant −75..−73 dBm
  (floor −99), chip mode RX, sync 0x3444, device errors 0, nss / busy errors 0, loop timing normal, no
  touch reset. Onset without any event (last own TX 2 min before). The expected sensor frame produced a
  **preamble IRQ but no header** (sensor −91 dBm vs. −74 dBm = −17 dB SNR, below the SF10 limit): the
  receiver is on frequency but its noise floor is 25 dB up. Ended **within 3 s of the node's own TX**
  (time broadcast after the hourly SNTP at 04:42:52); WiFi pings during the episode did not end it.
  The 22:49 episode of 29.11. had the same signature (no own TX for 16 min, preambles without header)
  and ended with the reboot. Together with the archive end minutes: the state persists until the radio
  goes through standby → TX → RX again. A node without direct reception transmits only once per hour
  (nothing to retransmit), which explains outages of 20–55 min ending at the boot minute.
  Open: internal (AGC / LNA / PLL state; `lora_model_restore_rx` uses `Radio.RxBoosted`) or an external
  carrier ending by chance? A plain RX restart while the state holds decides it.
* The other 3 s "episodes" (−81..−88 dBm, one sample) are RSSI samples taken during a frame; harmless.
* P2P from the father's node: −98 dBm, SNR median −11, min −14 dB (SF10 limit −15 dB). Heard in 54 of
  114 cycles; **every** cycle without it overlaps our own retransmit (28 aborted after its preamble,
  32 while we were sending). The P2P link itself did not lose a frame when we were silent, but its SNR
  margin is only 1–4 dB.
* Clock offset father's node − this node: −3 s (median).

**Clock source suspect (2026-11-30):** `lora_model_apply_rf_config()` enables TCXO mode
(`SX126xSetDio3AsTcxoCtrl(TCXO_CTRL_1_8V, 500)`, added with the fork in 9296aa5, 2026-10-06), while the
Seeed driver (`RadioStandby`, upstream 2024: "xt_config 16, hw version 1.3 or above") trims the load caps of
a **crystal** (XTA/XTB). In TCXO mode the SX1262 expects a clipped sine on XTA and forces XTA to 0x2F. The
log confirms TCXO mode is active: `busy max 9 ms` only right after a TX (= 7.8 ms TCXO start delay on the
STDBY_RC → RX transition), `errors 0x0020` (XOSC_START_ERR) after every boot. No fallback mode is set, so
every TX ends in STDBY_RC = oscillator restart, which is exactly what ended the desense episode at 04:42:52.
**Clock configuration corrected the same day (desense NOT resolved by it, see the 24 h result below):** Seeed upstream (SenseCAP_Indicator_ESP32 55d1df47 / 38854d0a, 2025-01) supports
two board variants: PCA9535 IO11 pulled up = TCXO supplied by DIO3 at **2.4 V**, else crystal (trim 16).
Our fork is based on the 2024 code without that detection, and 9296aa5 forced TCXO mode at **1.8 V**.
The user's node reports `SX1262 clock: TCXO (auto: expander IO11 high in 5 of 5 reads)`: its TCXO was
under-supplied (Meshtastic saw the same on the ThinkNode G3: a TCXO at too low a voltage oscillates
unreliably / degrades sensitivity / loses PLL lock). Note: the TCA9535 driver starts with all pins as
outputs (configuration shadow 0), so IO11 must be set to input before it is read. ESPHome documents the
Indicator D1 as crystal (`tcxo_voltage: NONE`), so both variants are in the field.
Fix flashed on the user's node 2026-11-30 11:04: `SX126X_BOARD_CLOCK` (AUTO / XTAL / TCXO) with voltage,
wake-up and trim defines in `components/lora/sx126x-board.h`, the 1.8 V call in `lora_model.c` removed,
`RadioStandby` uses STDBY_RC on TCXO boards (as upstream). The desense workaround stays active to count
any remaining episodes. **The father's node needs this firmware too.**
To watch: first hour after the fix showed floor ≈ −95 dBm and direct SNR +1 dB (night before: −99 dBm,
median +4 dB; evening with TV: −97 dBm, +2/+3 dB) – compare over a full day before judging; an A/B of
1.8 V vs. 2.4 V via `SX126X_BOARD_TCXO_VOLTAGE` is possible if needed.

**Desense workaround flashed on the user's node 2026-11-30 10:37** (`LORA_DESENSE_WORKAROUND`, see
OVERVIEW_ESP32 RF diagnostics): restart ladder 1 RX restart → 2 STDBY_XOSC → 3 STDBY_RC (oscillator
restart) → 4 calibration, each step logged; TCXO mode unchanged on purpose so the result stays clean.
Check: `grep -h "desense" ~/sensecap_logs/esp32_*.log`. Afterwards: `RxBoosted` off as a separate
experiment (costs ~3 dB; P2P margin from the father's node is only 1–4 dB).

**24 h result after the clock fix (2026-11-30 11:04 → 2026-12-01 08:05, user's node, no reboot):**
* Reception: 252 of 252 sensor frames (FCnt 24149..24400), no gap, no substitute value in the archive
  (user saw no grey bar). 251 direct, 1 only via P2P. P2P from the father's node arrived for only 131
  (52 %): 46 of our 274 retransmits started while a frame was being received (collision, §2 CLAIM design).
* Desense still occurs: 7 episodes (15:10, 19:19, 19:21, 19:50, 20:16 ×2, 20:19), none overnight, same
  signature as before (RSSI −74..−73 dBm, rx gain 0x96, xta 0x2F, errors 0x0000, chip mode RX). Not
  triggered by our own TX/RX (last activity 60–70 s before onset). Ladder counters `cleared 0/6/1/0`:
  step 1 (SetRx only) never helps, step 2 (`RadioStandby` = STDBY_RC on TCXO boards + RX config) clears
  6, step 3 one (20:16:03, re-occurred 9 s later). Each episode is ended ≈ 10 s after onset (3 samples
  à 3 s + 0.3 s ladder), so no frame was lost. Before the fix: 4 long hangs in ~12 h (16 min, 30 s, 3 min,
  7 min) → the rate did not drop; the 1.8 V TCXO supply was a wrong configuration but **not** the cause.
  The state survives a new SetRx but not a standby (oscillator / PLL / front end reset); trigger looks
  external (evening cluster, but also 04:36 the night before with the TV off). Root cause open.
  → `LORA_DESENSE_WORKAROUND` stays enabled; it is effective and must go to the father's node as well.
* Noise / SNR (hourly medians): night with 1.8 V floor −98 dBm, direct −91 dBm, SNR +4 dB; night with
  2.4 V floor −96 dBm, direct −90 dBm, SNR +3 dB; daytime (both) floor −95..−97 dBm, SNR 0..+2 dB.
  ≈ 1 dB SNR difference at night, inside the scatter; A/B test of the TCXO voltage not needed for now.

**Downlink to the sensor (user, 2026-11-30):** the reply with a parametrization must go out in an exact
time frame after the sensor uplink: no CLAIM and no random time before it. Today a random CLAIM `0x01`
30–700 ms is sent before each auto-reaction downlink (Gemini-era addition) → remove with the protocol work.
Must stay extensible: other manufacturers may use other reply methods / windows (Milesight EM500-SWL
reference: `~/Zisterne/milesight_decoders/SensorDecoders/em-series/em500-swl/`, manual
`~/Zisterne/MIL_EM5-SL54846W_MAN-EN.pdf`; SX1262 datasheet `~/Zisterne/SX1262_datasheet.pdf`).

Retransmit coordination (user design; **frozen as P2P format v2 in OVERVIEW_DATAFLOW §3.2/§3.3, 2026-12-01, implementation pending**):
1. pick a random slot (slot = one CLAIM on air + reception + evaluation, ~400 ms at SF10 / BW125);
2. listen: no CLAIM of another node, no sensor frame, noise floor fits the site;
3. send CLAIM (type, DevAddr, FCnt, sender id; new P2P type so old firmware ignores it);
4. wait another random slot, check the floor again; 5. second CLAIM (the first may be lost or collided);
6. send the P2P frame. A node hearing a foreign CLAIM for the same DevAddr / FCnt holds off and drops its
retransmit only once the claimed frame arrived (sends itself after a timeout). Fair: A and B win alternately.
Window: 2 CLAIMs + n retransmits must fit into the shortest sensor interval (today 1 min) minus overhead of
simultaneous uplinks of further sensors; the current 1.5–2.8 s ("before packet 2": meaning unclear) can grow.
Time broadcast: decouple from SNTP (3600 s from boot), place it into a free gap computed from the observed
RX cycles of sensors and peers, skip it when a retransmit carried the UTC in the last hour, 3611 s fallback.

### Review 2026-11-30: LoRaWAN parsing, sensor downlink, P2P

**Points 1–3 implemented 2026-12-01** (flashed on the user's node 08:22 together with the RP2040 8 KB JSON
buffer): FOptsLen parsed on ESP32 + RP2040, MIC check with 32-bit FCnt resolution, `Uplink '<name>': ...`
log line per uplink, `mic fail` counter in `[RF]`, RP2040 `Frame Header` line ends with `FOptsLen`. Details
OVERVIEW_DATAFLOW §2. The old decoder JSON keeps working (its fport 13 rule no longer matches direct uplinks;
frames now decode as FPort 85 with full decryption). To verify: FOptsLen 1 / FOpts `0D` / FPort 85 / MIC ok
in the log, depth values unchanged, P2P from not yet updated nodes (fport 13 + `0x55`) still decoded.
**Father's node needs this firmware before the JSON cleanup** (drop `fport_config` from `EM500-SWL.json`).

**Points 4–8 (Class A responder) implemented 2026-12-01** (OVERVIEW_DATAFLOW §2a): downlink job per device,
sent in RX1 of the next direct uplink at uplink end + `rx1_delay_ms` (RxDone polled every 1 ms while a frame
is on air, TX prepared 100 ms ahead, SetTx at the target), random CLAIM removed, no payload CRC, confirmed
with ACK check and retries, decoder JSON `"downlink"` profile (missing = Class A defaults, so the SD card
needs no change), console `lora_dl`. The reaction (`reactions[0]`) now creates such a job (trigger still on
the old misparse, never matches; reaction schema cleanup together with the JSON cleanup).
Open from the review: 7 FCntDown policy (from uplink; `fcnt=` to test what the EM500 accepts),
9 / 10 multi-node coordination → early announcement in the new P2P format (user decision 2026-12-01: announce
the planned downlink early via P2P instead of a CLAIM inside the 1 s RX1 wait; a node hearing a foreign
announcement for the same sensor defers to the next uplink), DeviceTimeAns (only after all nodes parse FOpts).
Test plan: `lora_dl 05975DC9 85 FF28FF confirmed` (read status: ACK + device info uplink), then
`lora_dl 05975DC9 85 FF035802` (interval 600 s), watch the uplink period, back with `FF032C01` (300 s).

**First downlink field test 2026-12-01 (user's node, EM500 0x05975DC9):** RX1 timing exact (TX at uplink end
+ 1000.5 ms, uplink end ±0.2..1 ms, SetTx call ~1 ms). `FF28FF confirmed` with FCntDown = FCntUp (24418..24420):
no ACK, ignored. Same with `fcnt=10000`: **accepted** – the sensor sent an extra uplink 1.2 s after the
downlink (FCnt 24422, FCtrl 0x20 = ACK, no FOpts, depth only). → The EM500 enforces LoRaWAN 1.0.2
MAX_FCNT_GAP (16384): its FCntDown was < 10000 (never got an accepted downlink before, or reset), 24418 was
too far ahead. Its FCntDown is now 10000 → "from uplink" (24.4k) is within the gap again.
**FCntDown policy (user decision 2026-12-01, to implement):** this node keeps its own downlink counter per
device (last used / ACKed), persisted on the SD card (LittleFS), sent as last + 1. It travels in every P2P
retransmit (new format); the highest value seen in the network wins and becomes the current value. Only when
2 attempts get no ACK, guessing starts (confirmed probes in 16000 steps, then climbing to the wanted value).

**Implemented 2026-12-01 (flashed, verified).** Per-device counter in the device JSON on FAT32 (`fcnt_down`,
one per sensor, up to 16); RP2040 parses it, streams it via `0x3F`, and persists it on `0x47`
(`lorasensors_save_fcnt_down_to_sd`). ESP32: a downlink uses `stored + 1`, reused across the retries of one
job; persisted on the ACK (confirmed) or after sending (unconfirmed). `fcnt=` forces a value (and disables
the search); `lora_dl fcntset <dev> <n>` seeds/corrects it; decoder `downlink.fcnt16` hooks a 16-bit device
(off by default, unverified). Counter search after 2 confirmed failures: candidates +16000 each, 2 sends
each, ceiling 1 000 000 (65535 if fcnt16), then abort + alert; cannot lock the sensor out (never jumps > one
gap). Seeded `fcntset 10002`; verified `FF28FF confirmed` -> FCntDown 10003, delivered (the ACK-carrier
uplink first came only via P2P, so attempt 2 re-sent 10003 and the EM500 re-ACKed the duplicate - exactly the
reuse path), persisted 10003. Open: carry the counter in the new P2P format (highest wins) so a second node
keeps it; add `fcnt_down` to the sdcontent reference device JSON once the real card is updated.
Extra uplinks (ACK carrier 2 s after a regular one) must not disturb the report interval learner.
FF28FF ("report_status") gave no device-info channels (`FF 01/09/0A/16/0F`), neither in the ACK uplink nor in
the next regular one (09:56, which came 2.2 s later than the old 300.4 s raster: the extra uplink shifts
the schedule). **Reboot test 10:26 (`FF10FF`, fcnt=10001, retries=0):** accepted, the EM500 restarted. 14 s later the device
info uplink (FCnt 24430, 31 bytes: `FF0B FF` power-on, IPSO version, SN 612605975DC94029, HW 0x1002, FW 0x1101),
5 s later battery + depth (FCnt 24431, no FOpts), then a new 5 min raster. **The uplink FCnt continues over a
reboot** (non-volatile). The ACK of the reboot command never comes (lost by the restart): for a reboot the
device-info uplink is the proof, not the ACK. **EM500: device info only after a reboot** (FF28FF does not send
it) – the GUI "read sensor details" must reboot the sensor (decoder JSON needs a way to say so).
**FCntDown over a reboot (10:41–11:06):** `fcnt=1` and `fcnt=2` (confirmed FF28FF) after the reboot: no ACK;
`fcnt=10002`: ACK at once (extra uplink 1.2 s later). → **The EM500 keeps its downlink counter over a reboot
too** (now 10002). Both counters are non-volatile; only a factory reset / new ABP session could reset them.
**FCntDown upper bound / rollover (research 2026-12-01, Semtech LoRaMac-node = LoRaWAN reference stack):**
* v4.3.2 (LoRaWAN 1.0.2), `LoRaMac.c` OnRadioRxDone: the device keeps a **32-bit** `DownLinkCounter`; from the 16
  bits on air it rebuilds `candidate = N + ((FCnt16 − N16) mod 65536)` (16-bit roll-over handled), checks the
  MIC with that 32-bit value, rejects when the 16-bit difference ≥ `MAX_FCNT_GAP` 16384, rejects candidate == N
  (repeat; confirmed repeat: ACK only). Accepted window: N+1 .. N+16383.
* v4.4.7 (1.0.3), `LoRaMacCrypto.c` LoRaMacCryptoGetFCntDown: same 32-bit rebuild, gap check for every 1.0.x;
  difference: a never-used counter (0xFFFFFFFF) accepts any first FCnt. The EM500 rejected 24418 on its first
  downlink → it behaves like the 1.0.2 reference (4 observations match: 24418 no, 10000 yes, 1/2 no, 10002 yes).
* Upper bound: 2^32 − 1 (4 294 967 295). The 16-bit boundary 65536 is no limit in the reference stack as long as
  the sender uses the true 32-bit value for MIC / encryption. Reserve from 10002 at +1 per downlink: 55 533
  downlinks until the 16-bit boundary (years), 4.29 × 10^9 in total.
* **CONFIRMED by Milesight support (2026-12-03):** the EM500 uses a **32-bit** counter and rebuilds the full
  value from the 16 bits on air against its internal counter (as the reference stack does); in **ABP the FCnt
  is not cleared**, so after a reboot low FCnts (1, 2) are rejected — you must never restart the downlink
  counter low. The EM500 is **LoRaWAN 1.0.x only (no 1.1)**, so there is a **single `FCntDown`** for all FPorts
  (no NFCntDown / AFCntDown split). This matches our design exactly (own persisted counter, highest-wins,
  never restart at 1, ascending search with spacing < gap). The earlier "65536 crossing unverifiable" worry is
  thereby resolved: the 65536 boundary is just a band change in the 32-bit counter, handled by the rebuild —
  the counter may climb past it. The ascending search (spacing 16000 < 16384, up to 1e6) therefore recovers
  the device's counter after an SD loss **even if it has crossed 65536** (we send the full 32-bit guess, so the
  MIC matches in whichever band the device is in; verified by working the band arithmetic).
* **Overflow at 2^32?** Milesight did not say what happens at the 32-bit wrap. In practice it is unreachable:
  the downlink counter only increments when *we* send a downlink, which is rare; even at a generous 1/min it
  would take ≈ 8000 years to reach 2^32. So we neither handle nor need to handle a 2^32 wrap; the 1e6 search
  ceiling is far below it and more than enough.
* The rejected policy "FCntDown = FCntUp" would have pushed the counter to 65536 within months (uplink 24k
  after ~84 days) – good that it is replaced by an own counter.

**Gemini-era "other port" explained:** the EM500 sends some frames with FOpts `0D` and some without; the old
parser read "FPort 13" for the first and the real FPort 85 for the second.

**Neighbour table + observation tables — DONE 2026-12-02 (P2P v2 stage 2).** `lora_p2p_peer_t` (keyed by
relayed sensor only, no sender id) is replaced by `lora_neighbour_t`, keyed by (src_node, dev_addr) now that
v2 frames carry `SRC`. Three tables (OVERVIEW_DATAFLOW §3.4): KNOWN (device status, decoded devices, +
direct/p2p split), UNKNOWN (ring of undecodable senders: unconfigured DevAddr or MIC fail = key mismatch —
the commissioning aid the user asked for), NEIGHBOUR (our own direct hearings under our own node id +
received NEIGHBOUR beacons). Beacon type 0x4 every ~5 min (+jitter); receivers merge + forward to the RP2040
(`0x48`), which keeps a bounded RAM table and a capped snapshot `/data/neighbours.csv` (`mesh_neighbours.cpp`,
reloaded at boot). Console: `lora_rx [known|unknown|neighbours]`; test injection `lora_p2p_neighbour <src>
<devaddr:rssi:snr> … [corruptmac]`. **Standalone-tested (passed 2026-12-02):** `lora_p2p_neighbour` inject →
entries merged → `lora_rx neighbours` → `0x48` → RP2040 `/data/neighbours.csv` snapshot persisted. Flashed
as part of later stands (the code also ships in the `v1.0.0` release); a dedicated multi-node field check of
the neighbour/observation tables has not been called out separately.
Deferred to later stages: delegation ("please send for me", best RSSI/SNR node), which needs the ACK /
expected-answer proof per node (the EM500 antenna pattern is unknown — receiving a sensor does not prove it
hears us), and a per-observation time series instead of the current last-seen snapshot.

**Stages 3-5 — DONE 2026-12-02 (coordination).** (3) DL_ANNOUNCE (type 0x2): a downlink job announces its
intent with a random prio; a peer with a lower prio (tie → higher SRC) holds its RX1 answer, so two
downlinks never hit the same window. (4) CLAIM slot protocol (type 0x5, §3.3): the direct-decode
retransmit now runs through a per-sensor coordinator (`s_rtx[]`/`rtx_start`/`rtx_service`) — random slot,
two CLAIMs, then RETRANSMIT; a foreign CLAIM holds us off, a peer's RETRANSMIT drops ours, timeout 2.5 s —
instead of the old blind 1.5–2.8 s delay (the measured collision cause). (5) TIME (type 0x3) is v2 now
(UTC + src flag) and decoupled from SNTP: an odd-period (~3611 s) fallback that fires only when no UTC has
travelled the mesh in the last hour. Console/test: `lora_p2p_announce`, `lora_p2p_claim`. Both firmwares
build. **This is the test base**: flash the listener, exercise announce/claim/time via the inject hooks,
then run the multi-day field test. Only Announce+Claim create the real radio stress; after flashing the
father's node (same mesh key 0xD733) it is de-facto real operation. Not yet field-tested with two nodes.


Sources: `main/lora/lora_model.c`, `rp2040/src/lorasensors.cpp`, `sdcontent/decoder/EM500-SWL.json`,
Milesight EM500 manual (Class A, LoRaWAN 1.0.2 / 1.0.3, ABP / OTAA, application port 85 by default) and
`em500-swl-encoder.js` (downlinks `FF..` on port 85: reboot `FF10FF`, report status `FF28FF`, report
interval `FF03 <u16 LE>` 60–64800 s, sync time `FF4A00`, time sync enable, alarms, D2D ...).

LoRaWAN uplink parsing (correctness, independent of the protocol work):
1. **FOpts are ignored** by both parsers (FHDR is assumed to be 7 bytes, FPort at byte 8). The sensor
   frames are 18 bytes: MHDR + DevAddr + FCtrl + FCnt (8) + **FOpts 1 byte `0x0D`** + **FPort `0x55` = 85**
   + FRMPayload 4 + MIC 4. `0x0D` is the MAC command DeviceTimeReq (LoRaWAN 1.0.3, the sensor's time sync
   asks in every uplink and never gets an answer). What we call "FPort 13" is that FOpts byte; the
   "plain 0x55 byte" is the real FPort. `EM500-SWL.json` `fport_config` (fport 13, partial encryption,
   offset 1) is a workaround for the misparse (a FRMPayload is always fully encrypted). It breaks as soon
   as the sensor sends no or other MAC commands (e.g. LinkCheckReq `0x02` with rejoin mode). To verify
   in the next build: log FCtrl (FOptsLen must be 1). Fix: parse FOptsLen (ESP32 + RP2040), decoder JSON
   back to standard (port 85, full encryption) – firmware and SD cards of all nodes change together.
2. **16-bit FCnt** is used for decryption and the downlink MIC; LoRaWAN 1.0.x counts 32 bit. After
   65536 uplinks (5 min interval: ~227 days; FCnt 24150 on 2026-11-30 → about April 2027) every payload
   decrypts to garbage. Fix: 32-bit FCnt per device, resolved with the MIC (try the next high word),
   high word persisted (RP2040 / SD).
3. **No uplink MIC check** (NwkSKey): a foreign device with the same DevAddr or a corrupted frame is
   accepted. The MIC check also solves 2.

Sensor downlink / parametrization:
4. The reaction is built on the misparse: trigger fport 228 / prefix 0x55 never matches (no REACTION in
   any log since 2026-11-29). Only `reactions[0]` is used; `timing_mode` is parsed on the RP2040 but not
   sent to the ESP32; `max_retries` and `trigger_encrypted` are not used on the ESP32. No manual command
   path exists (the "DEFERRED manual command" branch has no caller).
5. Random CLAIM 30–700 ms before the downlink: remove (user: exact time frame, no claim, no random).
6. Timing is not exact: target = RxDone *processing* time + 980 ms; IRQ poll 10 ms, task loop 10 ms and
   the TX setup over the IO expander (every SPI command toggles NSS via I2C) → TX start about
   0.98–1.04 s after the uplink end. Better: precise RxDone timestamp (fast poll while `s_rx_busy`),
   TX config + buffer prepared right after decoding, only `SetTx` at the target time.
7. FCntDown = FCntUp of the trigger uplink: monotonic, fine for ABP sensors that only talk to us,
   conflicts with a real network server; 16-bit issue as in 2. Downlinks are sent with payload CRC on
   (LoRaWAN downlinks have none; works because the explicit header carries the flag, but off-spec).
8. Unconfirmed only: no proof of delivery. Option: Confirmed Data Down → the sensor sets ACK in FCtrl of
   its next uplink = natural retry condition for `max_retries`; or verify via the status report.
9. Multiple masters: proposal "downlink owner" flag per device in the devices JSON of one node (no
   on-air negotiation, exact timing).
10. Extensible: a generic LoRaWAN Class A responder (RX1 delay, RX2 frequency / DR, confirmed, MAC
    answers) parametrized from the decoder JSON; vendor specifics stay in `commands`. Answering
    DeviceTimeReq (DeviceTimeAns, GPS epoch) would give the sensor a correct clock (its data storage /
    `20CE` history retransmission uses it).

History (user notes `~/Zisterne/Zisterne_sw_roadmap.odt`, Gemini era): "FPort 13" was taken for the
Milesight D2D mode; the downlink `FF 84 00` (d2d_enable = 0, port 85, RX1 at 1000 ms) was sent to make the
sensor "switch to port 85" – which it always used (the misparse hid it). User memory: the factory sensor
sent device info + level / battery on another port after a reboot and only those were received; after an
OTA change it always used one port. Which change did that is unknown (D2D off, channel mode, ...).
`timing_mode: rx1_exact` in the reaction expresses the user's intent (exact RX1, no random, no claim).
User decisions 2026-11-30: a downlink is sent by the node where the user triggers it (e.g. "change report
interval" in the GUI → waits for the next uplink of that sensor → RX1); other nodes are not involved.
Wanted functions: read sensor details (`FF28FF` report status), set the report interval (`FF03`) from
the GUI. First real test: change the interval (e.g. 300 → 600 s → back) and watch the uplink period.
Deployment order for the FOpts fix: the old JSON keeps working with fixed firmware (its fport 13 rule
simply never matches again), but P2P frames of not yet updated nodes still carry "fport 13" + `0x55` +
TLV, which needs that rule. So: firmware on all nodes first, JSON cleanup (drop `fport_config`, new
reaction schema) afterwards. Nobody may answer DeviceTimeReq before all nodes parse FOpts (the sensor
would stop sending it and old parsers would misread every frame).

Report interval auto-config (user proposal 2026-11-30, spec draft, not implemented):
A downlink that changes the report interval (or a change with the Milesight ToolBox app) makes
`report_interval_sec` wrong on every node except the initiating one (which writes its JSON directly).
No broadcast of the change (unknown reach, nodes may be off); instead each node learns it from what it
receives:
* Estimate per step between two received frames of a device: `period = Δt / ΔFCnt`. The FCnt says how
  many uplinks lay in between, so reception holes do not create false multiples (2T, 3T).
* Adopt when ≥ 10 consecutive step estimates lie within ±5 % of their median and the median differs
  from the configured value by > 5 %. Tolerance at least ± twice the P2P retransmit window (frames via
  P2P arrive 1.5–2.8 s late today, more with CLAIM slots), which matters for 60 s intervals.
* Outliers: extra uplinks (threshold alarms, status replies, history retransmission `20CE`, LinkCheck)
  shorten single steps – median based; a FCnt step backwards (sensor reboot / rejoin) restarts the
  learner; the 16-bit wrap is handled.
* Write-back: only the number after `"report_interval_sec":` in the device JSON is replaced (stream copy
  to a temp file + rename, no ArduinoJson rewrite: keeps the user's formatting, needs little RP2040 RAM),
  logged with old / new value; the running config (archive expected interval, ESP32 device watchdog,
  virtual decoder effective interval, HA expire_after) is reloaded.
* Side benefit: ΔFCnt also gives the real loss rate per device (received / expected frames).

P2P (besides the known missing coordination):
11. No protocol version field; mesh AES-CTR nonce = (DevAddr, FCnt16) repeats after the 16-bit wrap;
    no authentication (CTR without MAC). For the new frame types: version, 32-bit FCnt, short MAC.
12. Time line after an uplink to respect: RX1 downlink at 1.0 s (+ airtime), RX2 at 2.0 s on
    869.525 MHz / SF12 (> 1 s airtime) if ever used, P2P contention only after the reply window.

### Verification of the 2026-11-19 fixes

| Observation | Meaning / next action |
|---|---|
| `RX watchdog ... chip mode 2` right after `Enqueued Standalone P2P Time Broadcast` | Expected on firmware without the RNG fix; must disappear after flashing it. |
| Any other `TX watchdog` / `RX watchdog` | A further radio stall path exists; look at the 50 lines before it. |
| `touch read errors N` > 0 | I2C read errors happen; each would have been a ghost press before the fix. |
| Ghost press seen, counter stays 0 | Not an I2C error: check FT5x06 thresholds (`ft5x06_init`: `THGROUP 70`, `THPEAK 60`, `THDIFF 20`), touch sensitivity was raised earlier; log raw coordinates of presses. |

Night 2026-11-18 → 19 (slave): 0 touch read errors, no ghost seen, 2 RX watchdog hits (the SNTP case above),
no freeze.

**Verified 2026-11-20** (slave with all fixes incl. RNG, log 19.11. ~09:30 → 20.11. 09:16, ~23.7 h):
0 watchdog hits across 23 hourly time broadcasts, 0 touch read errors, no ghost touch, no missed P2P
packet while observed. The master (old firmware) had ghost touches on the `vert_graph` the same night.
→ Fixes count as proven; flash the master too. Optional beta tag possible (backlog).

---

## 3. Flow rate / level detail page (beta 2, 2026-11-20)

### 3.1 Spec (user, 2026-11-20; replaces the 2026-11-19 draft with the list widget)

* Tap on the `horiz_bargraph` ("Verlauf Pegel") in `cistern_view` opens a full-screen page (like the
  battery page). The `vert_graph` tap keeps opening the thresholds.
* Two `trend_graph`s of 10 × 4 cells: `flowrate` on top, `depth` below, same time range. Ranges
  24 h (default), 7 days, 1 month. No list (the `autocompact_listview` idea is dropped).
* Both Y axes automatic (flowrate signed, mostly 0.0, range unknown). Dashed lines at the window
  maximum / minimum.
* Touch zones per graph: head line = next range (both graphs), plot = drag cursor with time + value
  (both graphs show the same time), X label row = dead zone.

### 3.2 Implementation

| Part | Files |
|---|---|
| Window extremes: LTTB pass 1 tracks min / max of every record; `0x3C` trailer `chart_window_extremes_t` (9 B) in LTTB mode | `rp2040/src/data_storage.cpp/.hpp`, `rp2040/src/main.cpp` |
| Parser accepts the trailer (length check, older RP2040 firmware still works); scheduler stores it per slot, `chart_query_scheduler_get_window_extremes()`, fallback from the points | `main/rp2040/rp2040.c/.h`, `main/rp2040/chart_query_scheduler.c/.h` |
| `calc_derivative`: no value (instead of a fake 0.0) for the first sample after boot / reload and for non-increasing timestamps | `rp2040/src/virtual_decoder.cpp` |
| `trend_graph`: touch zones, cursor + coupling callbacks, automatic scale (zero inclusion, minimum span, nice step), zero line, extreme lines, unit | `main/gui/trend_graph.c/.h`, `main/gui/docs/trend_graph_readme.md` |
| `key_detail_view_show_ex()`: one key (unchanged battery page, 31 days) or two coupled keys | `main/display/key_detail_view.c/.h` |
| Wiring: `on_horiz_graph_clicked` (flowrate with 0 in the scale); Y span from the data only, no per-key constants | `main/display/cistern_view.c` |
| `horiz_bargraph`: chart and zone dividers no longer swallow the tap | `main/gui/horiz_bargraph.c` |
| i18n `telemetry.flowrate`, `trend.1m`, `trend.max`, `trend.min` (EN + DE) | `main/gui/i18n/gui_i18n_builtin_*.c` |
| `archive.depth.retention.single` 144 → 2016 (same resolution as flowrate) | `sdcontent/devices/Wasser_Hochbehaelter.json`, `Guest_Wasser_Hochbehaelter.json`; **test unit SD: user** |

Both MCUs build. Verified on the test unit 2026-11-20: Y scaling to the window min / max, cursor,
coupled ranges; battery page unchanged incl. cursor.

### 3.3 Verification on the device (slave first; it then also gets the RNG fix of §1)

* Tap level history → page with both graphs, 24 h; head tap switches both 24 h → 7 days → 1 month;
  a tap on the X label row of the upper graph does nothing.
* Flow rate ~0: symmetric axis around 0 with zero line; min / max lines match the extremes.
* Drag the cursor: both graphs show time + value at the same time; gone 10 s after the last touch.
* `vert_graph` tap still opens the thresholds; battery page unchanged (31 days, info rows).
* Log: `RES_CHART_DATA` without "length too short"; note the 7-day query time (raw level) before
  raising `single` further.
* After a reboot: no 0.0 as first flowrate value in archive / MQTT.

### 3.4 Open points

* **Flow rate resolution (log 2026-11-19/20, 24 h):** depth arrives in whole cm (119 / 120 / 121),
  tank 2 × 2 m → 1 cm = 40 l. One step per 5 min report = **480 l/h** (`flowrate` ±0.48 m³/h; 276 × 0.00,
  5 × -0.48, 4 × +0.48 = level jitter by 1 cm). A trickle of tens of l/h is invisible per report.
  The step is level resolution × area / time span: report interval 60 min → 40 l/h, a rate over 6 h →
  6.7 l/h.
* **`interval_sec` implemented 2026-11-20** (beta 2, field test pending): one computation per local
  raster slot, first packet of the slot triggers, no intermediate values; sensor slower than the raster
  → every packet computes (warning at load). Effective interval feeds archive `expected_interval_sec`
  default and HA `expire_after`. The cistern keeps `interval_sec: 0` (user decision). Details:
  `OVERVIEW_SDCARD.md`. To test: a device with e.g. `"interval_sec": 3600` on a derivative → one value
  per local hour, archive without gaps, HA not "unavailable".
* Unit: the cistern files configure `m³/h`; `"unit": "l/h"` works as well (units table: `l` = liter).
* While the cistern overflows (depth at max) the net flow is 0 regardless of the draw: the level
  derivative only shows draw when inflow < draw.
* Existing threshold `alarm_frate`: danger at -2.0 m³/h falling, hysteresis 0.4, damping 2: tune it
  from the observations on the new page.

---

## 3b. Archive mirror tool — host-side, serverless (prototype running 2026-12-11)

`scripts/sensecap_archive_mirror.py` (uncommitted working-tree file). A standalone Python tool that
keeps a complete local copy of the on-device SD archive on this PC, **without any server** (the project
is meant to work serverless; MQTT/HA stay optional). It is the **proxy** that owns the RP2040 CDC
console (`/dev/ttyACM0`), not a logger — read-only, only `arc_list` + `arc_range`. Data stays available
locally regardless of when the tool runs.

**State (prototype, works):**
* SQLite store `~/sensecap_archive/mirror.sqlite`: `samples(dev,key,level,ts,value,vmin,vmax,cnt,flag)` +
  `meta`. Incremental sync by per-`(dev,key,level)` high-water mark → `arc_range key level hwm+1 now+1 dev`;
  `INSERT OR IGNORE` dedup. Self-heals gaps after the PC was suspended / off for days (pulls everything
  still inside device retention, ~7 d raw).
* Modes: `sync` (one-shot), `daemon` (interval), `plot` (matplotlib, time-range filter), `list`, `stats`,
  `devices`.
* **Unique device identification (hardened 2026-12-11):** binds to one SenseCAP by USB serial
  (`bound_serial` + `bound_devaddr` recorded in the DB on first run); refuses any other board, refuses on
  ambiguity (multiple `2886:0050` without `--serial`), verifies the port answers as an archive console and
  the DevAddr matches before dumping. A Raspberry Pico (VID `2E8A`) and foreign SenseCAPs/SD cards are
  never dumped. `devices` lists candidates without opening a port (no DTR reset on strangers).
* **Deployed as a permanent user service:** `~/.config/systemd/user/sensecap-mirror.service`
  (`enabled`, `Linger=yes` → survives reboot without login), pinned to serial `4250305031363914`,
  120 s interval, `PYTHONUNBUFFERED=1` for live journal ticks. Documented in `scripts/DIAGNOSTIC_SERVICES.md`.

**Open / next:**
* Commit the tool + service doc (currently uncommitted).
* Two explicit modes the user wants surfaced: **raw view** (7-day history + live actuals while running) and
  **histories** (aggregated hour/day).
* Mirror speed is **pacing-bound**, not baud-bound — the device dump is paced per poll + ~20 ms SD-SPI read
  latency. Accepted; no action unless retention windows grow a lot (then see the UART-speed backlog note).
* **Future vision (user, 2026-12-11):** per-weekday footprint (typical draw by weekday), same-day-last-week
  overlay, whole-week vs. previous-week comparison, and outlier/anomaly detection on the cyclic draw
  (see the field investigation in the `cistern-draw-cycle` note).

## 4. Backlog

* **ESP32 build suppresses ALL compiler warnings.** The root `CMakeLists.txt` has
  `add_compile_options(-fdiagnostics-color=always -w)`; `-w` silences every warning in every component, so
  "builds without warnings" says nothing. Remove `-w` (at least for `main/`), triage the warning list
  (expect many from upstream / Seeed code), then keep `main/` warning-clean. Not done for v1.1.0 on purpose.

* **Gated alarms via a boolean channel + `needs` — Phase 1 SHIPPED in `v1.1.0` (section 0k,
  [ALARM_GATING.md](ALARM_GATING.md)); Phase 2 / 3 below are still open.** (Design agreed 2026-12-14.)
  **Root cause of the cyclic drawdown is solved (field, 2026-12-11):** a self-priming **overflow siphon**
  at the Hochbehälter. Brim-full under snowmelt → the 2" overflow pipe primes → gravity siphons the
  104–121 cm band empty in a ~55-min limit cycle. Harmless, but it trips `alarm_frate` on some cycles.
  **Fix:** gate the alarm on a boolean channel. For the siphon: arm `alarm_frate` only while
  `depth < 100 cm` (below the siphon band) — the overflow cycle never alarms, a genuine depletion below
  100 cm still does.

  **Code status checked 2026-12-14 (authoritative):** no boolean/range vd type exists — vd calc types are
  all arithmetic → float ([virtual_decoder.hpp:31-42](../rp2040/src/virtual_decoder.hpp#L31-L42)). Thresholds
  are parsed on the **RP2040** ([lorasensors.cpp:1008-1059](../rp2040/src/lorasensors.cpp#L1008-L1059)),
  evaluated on the **ESP32** ([alarm_evaluator.c:89](../main/alarm/alarm_evaluator.c#L89), matches by
  `dev_addr`+`key` only); `lora_threshold_config_t` has **no** dependency/`needs` field. The `type` JSON key
  is already taken for volume geometry, so the vd operation must go in `calculation`, not `type`.

  **Why this architecture works:** `alarm_evaluator_evaluate(dev_addr,key,value)` runs per incoming channel,
  so a bool computed on the RP2040 and streamed as a named channel reaches the evaluator automatically —
  solving the cross-channel problem (alarm on `level_gain`, gate on `depth`) without any value cache on the
  ESP32 (the RP2040 blackboard `g_vd_outputs` already holds all per-device channel values).

  **Phase 1 (ship the siphon fix): declarative `in_range` vd + `needs: "<channel>"` — DONE in `v1.1.0`**
  (as built: `needs` is `char[16]`; the gate value cache lives in the ESP32 evaluator, stale after 1 h;
  unknown or stale gate = armed).
  ```jsonc
  "virtual_decoder": { "inalarmrange": { "calculation": "in_range", "source_key": "depth",
                                         "min": 0, "max": 100 } }   // 1.0 in-range else 0.0, unit from source
  // threshold: { "id":"alarm_frate", "key":"level_gain", "needs":"inalarmrange", ... }
  ```
  - RP2040: new `CALC_IN_RANGE` in virtual_decoder.{hpp,cpp}; parse `min`/`max` in lorasensors.cpp; float 1/0.
  - Threshold: add `needs` (char[32]) to `lora_threshold_config_t` (keep rp2040.h ↔ indicator_rp2040.hpp in
    sync, AGENTS §5) + parse + UART-stream.
  - ESP32 evaluator: cache the latest value of the `needs` channel per device; if gate is false/unknown, hold
    the alarm and reset `consecutive_hits` (clean re-arm). Bool channel streamed but **not archived** (control
    signal), MQTT only opt-in ([[mqtt-selective-publishing]]).

  **Phase 2 (the elegant evolution): inline expression in `needs`, e.g. `"needs": "depth < 100"`.**
  The RP2040 detects operators in the `needs` string at config-load, **compiles it once** into a hidden bool
  vd (RPN token array, not re-parsed per sample), and replaces `needs` with that hidden channel name before
  streaming — so the ESP32 evaluator still only ever sees `needs: "<channel>"`. `&&`/`||`/`==` then fall out
  of the same engine (`"(depth < 100) && (pump == 1)"`). Numeric only first; a symbol table (`ON`→1) later.

  **Phase 3 (optional): full `calculation: "expr"` vd** with a `formula` for arbitrary computed channels, not
  just gates.

  **Traps — binding requirements (not optional):**
  1. **Fail-safe is #1:** a typo/parse-error/unknown-channel in a gate must **never silently disable a safety
     alarm**. On error the gate falls to **armed** (alarm active) **and** a config error is logged loudly.
  2. Compile the expression once at config load; allocation-light; operator whitelist; length/depth caps
     ([[stability-over-speed]]).
  3. **Staleness:** gate sources update at different rates (depth 5 min, pump event-driven) — per-channel
     freshness check; stale → the #1 fail-safe path; plus `alarm_time_is_valid()`.
  4. **Ordering:** update the gate bool **before** the gated value is evaluated (analogous to the P2P
     UTC-before-dedup rule), else the gate lags one cycle.
  5. Re-arming: gate false→true resets `consecutive_hits`; true→false mid-damping holds.
  6. NaN / div0 / missing channel → the #1 error path.
  Keep everything data-driven, no new compile constants ([[workarounds-behind-define]]).

* ~~**README.md rewrite (open work package, agreed 2026-12-08).**~~ **Done 2026-12-09** (part of the
  Release 1.0 prep, §0j): rewritten around purpose + features (LoRaWAN without gateway, P2P mesh, tank
  monitoring, resilience under unreliable time, SD config, MQTT/HA), a visual tour using all nine `assets/`
  screenshots, the EM500-SWL real-world example, and the decoder-vs-device split; status → Release 1.0,
  version table → `v1.0.0`. Shipped with the Release 1.0 commit (3dd0d6b).
* ESP32 boot: `E (1780) uart: uart_write_bytes(1472): uart driver error` at every boot (seen since 2026-11-29 at least), a UART write before the driver is installed; harmless so far, find the caller.

* Optional beta git tag once section 1 is verified.
* HA → SenseCAP direction: show HA entities (Fronius Symo GEN24, battery, Wattpilot).
* Logging cleanup (WARN default, keep the 30 s `[LINK]` / `[RENDER]` diagnostics switchable).
* Move the "button" settings out of `alarm_config.json`.
* Wi-Fi core split.
* Collapsible list scroll range.
* CSV export of the archive; NTTW aggregation (weeks / months / years retention is parsed but not aggregated).
* ~~**Retention bump `hours` 48 → ~720 (cheap win, 2026-12-11).**~~ **Done 2026-12-11** (JSON-only).
  `depth` and `flowrate` `hours` 48 → **720** (~30 d) in both reference device JSONs
  (`sdcontent/devices/Wasser_Hochbehaelter.json` + `Guest_Wasser_Hochbehaelter.json`); `battery_soc`
  left at 24 (daily sensor, hour level moot). Cost is **LittleFS only, not RAM**: retention drops whole
  4096-byte segments (`archive_store` header: *"retention is not limited by RAM"*), and an agg record is
  23 B → 178/segment → ~24 KB/channel vs. ~8 KB before, ≈ +32 KB total — negligible next to the spill's
  ≥60 % free-space reserve. `keep_entries` is `uint16`, 720 fits. **Takes effect only once the device's SD
  card JSON is updated** (copy the edited device JSON to partition 1 `/devices/`); existing data and the
  day level are unaffected — the hour level simply stops dropping segments as early.
* **UART speeds — DECIDED AGAINST changing them (2026-12-11). Do not "optimise" this.** Documented here
  precisely so the idea is not re-attempted. Two separate links, both deliberately left as-is:
  * **Inter-MCU link (921600 Bd COBS):** tested, works, and **measured idle**. The compiled-in `[LINK]`
    diagnostic (30 s window, `UART_LINK_DIAG` / `RP2040_LINK_DIAG`, both `1`) over 3 windows showed
    **TX ~6 pkt / 114 B per 30 s, drops 0, queue max 21/6144 B (0.34 %), RX overflows 0.** The link is
    over-provisioned by orders of magnitude; raising the baud buys nothing and only risks COBS framing /
    paced-loop timing. Runtime stability has priority. Only reconsider if `[LINK]` ever shows real drops /
    queue pressure (e.g. many more sensors), and then 2–3 Mbaud, not 500 k/1 M, with full re-verification.
  * **Host-facing consoles:** ESP32 via CH340 (real UART) and RP2040 via native USB CDC. Raising these
    toward the PC brings **nothing** — the archive-mirror dump speed is pacing-bound (per-poll + ~20 ms
    SD-SPI read latency), not baud-bound (§3b). Not a bottleneck to chase.
* JSON-generated pages from `/gui/pages/*.json`.
* JSON parse buffer raised to 8 KB (temporary heap, `SD_JSON_PARSE_DOC`, 2026-11-30, built, flashed together with the next ESP32 build): check the `JSON uses N of 8192 B` lines after the first boot.
* Python theme color tool (low priority).
* Idea (user, 2026-11-30), separate project: headless node on a Raspberry Pi Pico + SX1262 dev board
  (Berrybase). Start: independent reference receiver next to the Indicator (RSSI on 868.3 MHz + frames,
  logged by `sensecap_serial_logger.py`) to tell site noise from device faults. Final: knows n sensors
  (compiled-in config, no SD), direct reception + P2P retransmit, MQTT to the broker, HA does the alarms.
  Prerequisite: the P2P protocol (frame types, mesh AES, CLAIM slots) fully specified in
  OVERVIEW_DATAFLOW, so a second implementation can follow the spec instead of this code. Check the
  dev board's clock source (crystal / TCXO and its voltage) first – lesson of 2026-11-30.
* SX1262 chip identity: the version string register (0x0320, used by RadioLib) tells SX1261 / SX1262 /
  LLCC68 apart (LLCC68 lacks SF11 / SF12 at BW125) – useful once other hardware joins.

## 5. Working notes for a new session

* Read `AGENTS.md` and the four overview documents first.
* ESP32 build: `source ~/esp/esp-idf/export.sh && idf.py build`; RP2040: `cd rp2040 && pio run`.
* Release binaries for click deploy: `click_deploy/sync_from_build.sh`.
* Never touch / stage `SDbackup/`, `tmp/`, `assets/fonts/*.bak`; dummy keys only in `sdcontent/`.
* Radio rule: only `lora_model_task` talks to the SX1262; no `Radio.Random()` (use `esp_random()`).
