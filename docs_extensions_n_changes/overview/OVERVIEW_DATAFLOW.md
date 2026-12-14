# End-to-End Data Flow & UART Protocol

> Generated 2026-11-17. Packet IDs verified against `main/rp2040/rp2040.h` and `rp2040/include/indicator_rp2040.hpp` (both identical).

## 1. Boot & configuration

```
RP2040 Core 1: SD_CHECK ─► LOAD_CFG: lorasensors_load_all() + data_storage_load_devices()
   ├─ 0x35 PUSH_LORA_CFG  (globals, RF, mesh, device count)   ─► ESP32 lora_model_on_rp2040_cfg_received()
   └─ 0x3F PUSH_LORA_DEV  (one device per burst, in ≤512 B fragments, ≥ 15 ms apart, only when the link queue has room) ─► ESP32 lora_model_on_rp2040_device_received() (staged, committed atomically when the full set arrives)
      └─ 0x46 PUSH_MQTT_DEV  (MQTT key selection of the same device, always sent) ─► ESP32 mqtt_bridge_on_rp2040_mqtt_cfg()
ESP32 → 0x3D GET_TIME → RP2040 → 0x3E RES_TIME (last saved UTC, offline clock recovery)
ESP32 → 0x37 SET_TIME_CFG (POSIX TZ) / 0x3A SYNC_TIME (after NTP or P2P time)
```
On SD insert or after USB-MSC, `sd_card_needs_config_reload()` triggers the same sequence again (RELOAD_CFG).
Reload requests (MSC end, card state change, ESP32 boot announce `0x22`) are merged: the reload starts
800 ms after the last request, so close triggers load the configuration once. A `0x22` label resync
(byte 18 = 1, sent by the SD view when the RP2040 reports a mismatch with the right label) pushes only the
SD status, the configuration only if the label changed. On the ESP32 the GUI file reload (language files,
media colors, theme) after `0x35` is merged the same way (1 s quiet time); `/config/mqtt.json` follows 2.5 s
after the last `0x35` / `0x46`.

## 2. LoRa uplink (master node with keys)

```
SX1262 RX (ESP32 lora_model) ─► FHDR parse (FOptsLen) ─► MIC check (nwk_skey, resolves 32-bit FCnt)
   ─► duplicate cache ─► AES decrypt with app_skey (FPort > 0) / nwk_skey (FPort 0)
   ├─ 0x36 LORA_RAW_FRAME (decrypted) ─► RP2040 lorasensors_process_raw_frame()
   │       ├─ decode mappings ─► 0xBB LORA_TELEMETRY per key ─► ESP32 VIEW_EVENT_LORA_TELEMETRY
   │       ├─ data_storage_add_point()       (archive)
   │       └─ virtual_decoder ─► 0xBB for volume / flowrate / ...
   └─ P2P RETRANSMIT (type 0x02, mesh AES-CTR, piggybacked UTC) to listener nodes
```
Listener nodes (no keys) ignore direct sensor uplinks and only accept the master's P2P retransmit.

**Uplink frame** (LoRaWAN 1.0.x): `MHDR | DevAddr 4 | FCtrl | FCnt 2 | FOpts 0..15 | [FPort | FRMPayload] | MIC 4`,
FOptsLen = FCtrl low nibble. Both parsers (ESP32 `lorawan_parse_uplink`, RP2040
`lorasensors_process_raw_frame`) honour FOptsLen since 2026-12-01; before, FPort was read at byte 8, so the
EM500's FOpts byte `0x0D` (DeviceTimeReq) appeared as "FPort 13" (worked around by `fport_config` in the
decoder JSON). The ESP32 logs every matched uplink (`Uplink '<name>': MHDR, FCtrl (ADR, ACK, FOptsLen),
FOpts, FPort, FCnt, MIC`). Only the low 16 FCnt bits are on air: the high word is taken from the MIC
(cached, cached + 1, then a search 0..64), so decryption keeps working after 65536 uplinks. A MIC mismatch
drops the frame (`mic fail` in the `[RF]` line) once that device had a verified MIC since boot; before, the
frame is accepted with a warning (wrong `nwk_skey` must not silence a sensor), `LORA_UPLINK_MIC_STRICT 1`
always drops. No `nwk_skey` → MIC unchecked. `0x36` forwards the frame with its FOpts; P2P retransmits carry
FPort + FRMPayload only (synthetic frame with FCtrl 0). The duplicate cache and P2P still use FCnt16.

## 2a. LoRaWAN downlink to a sensor (Class A responder)

```
console lora_dl / GUI (later) / decoder reaction ─► downlink job per device (ESP32 lora_model, one at a time)
next DIRECT uplink of that sensor (MIC ok) ─► frame built (FCntDown, AppSKey/NwkSKey, MIC) ─► armed for RX1
uplink end (RxDone, polled every 1 ms while a frame is on air) + rx1_delay_ms ─► SetTx (prepared 100 ms ahead)
confirmed: next uplink FCtrl.ACK ─► delivered │ no ACK ─► next attempt with that uplink (max_retries)
```
* Method and parameters per sensor model: decoder JSON `"downlink"` (`method` `lorawan_class_a` (default when
  the block is missing) or `none`, `rx1_delay_ms` 1000, `fport`, `confirmed`, `preamble_symbols` 8,
  `tx_power_dbm` 14, `max_retries` 3), streamed to the ESP32 in `lora_device_config_t.downlink`. Other reply
  schemes get their own method value.
* RX1 = uplink frequency and data rate, inverted IQ, **no payload CRC**, FCtrl ACK set for a confirmed uplink.
  FCntDown = 32-bit FCnt of the answered uplink (monotonic for ABP sensors that talk only to us) unless
  `fcnt=` is given. No P2P CLAIM and no random delay: the node where the job was created sends; a CLAIM
  `0x01` of old firmware for the same sensor withdraws an armed answer (retried at the next uplink).
  Coordination between nodes follows as an early announcement in the new P2P format (NEXT_STEPS).
* Uplinks that arrive only via P2P cannot be answered (no RX1 timing) and show no ACK (no FCtrl).
* Log: `[DL]` lines (tag `lora_dl`): queued, attempt / frame hex, `TX at uplink end + X ms (target, error,
  SetTx call, uplink end uncertainty)`, ACK / no ACK / FAILED, withdrawn, missed.
* **Downlink frame counter** (own per device, LoRaWAN MAX_FCNT_GAP 16384): this node keeps the counter,
  persisted in the device JSON on FAT32 (`fcnt_down`, one per sensor, survives a reboot; `0x47` writes it).
  A downlink uses `stored + 1` (reused across the retries of one job, so a repeat re-ACKs); on an ACK
  (confirmed) or after sending (unconfirmed) the new value is persisted. `fcnt=` forces a value and
  disables the search. After 2 confirmed attempts with no ACK, a **counter search** tries candidates
  ascending in steps of 16000 (< gap, so the first candidate above the sensor lands), 2 sends each,
  up to a ceiling (1 000 000, or 65535 with the decoder `fcnt16` flag), then gives up and alerts. The
  search never moves the sensor's counter by more than one gap, so it cannot lock the device out.
  `lora_dl fcntset <device> <n>` seeds / corrects the stored value (e.g. after an SD swap).
  **Milesight support confirmed (2026-12-03):** the EM500 counter is **32-bit**, rebuilt from the 16 bits on
  air against its internal counter; in ABP it is **not cleared on reboot** (so never restart low); the sensor
  is **1.0.x only**, i.e. a **single `FCntDown`** for all FPorts (no 1.1 NFCntDown/AFCntDown). 65536 is only a
  band change in the 32-bit value, so the counter may climb past it and the ascending search recovers it after
  an SD loss in any band. The 2^32 wrap is unreachable in practice (downlinks are rare; ≈ 8000 years at 1/min),
  so it is not handled.
* Console: `lora_dl <device> <fport|-> <hex|-> [confirmed|unconfirmed] [key=app|nwk|none|<32 hex>]
  [fcnt=<n>] [retries=] [delay=] [preamble=] [power=]`, `lora_dl status`, `lora_dl cancel <device|all>`.

## 3. P2P mesh frame types

### 3.1 Legacy format v1 (first byte = sync word 0x34, byte 1 = type)

| Type | Name | Layout | Purpose |
|---|---|---|---|
| `0x01` | P2P_CLAIM | `34 01` + DevAddr(4) = 6 B | Old firmware before its auto-reaction downlinks; a v2 node withdraws an armed RX1 answer for that sensor |
| `0x02` | P2P_RETRANSMIT | `34 02` + DevAddr(4) + TTL(1) + FCnt16(2) + FPort(1) + UTC(4) + CTR(TLV) | Decrypted sensor payload + UTC (applied before the duplicate check) |
| `0x03` | P2P_TIME | `34 03` + NetId(2) + UTC(4) = 8 B | Standalone UTC broadcast |

Weaknesses that v2 fixes: no version field; no sender identity (two relays of one sensor are
indistinguishable — see the misnamed `lora_p2p_peer_t`); 16-bit FCnt → AES-CTR nonce `(DevAddr,FCnt16)`
repeats after the wrap; no authentication (CTR without a MAC → any frame on the channel is trusted); the
downlink counter is not shared between nodes; coordination is a random CLAIM inside the 1 s RX1 window.

### 3.2 Format v2 (planned 2026-12-01; spec frozen here before implementation)

**Breaks interop on purpose** (user decision 2026-12-01): a v2 node ignores v1 frames and vice versa (the
first byte differs), so a mixed mesh simply stops relaying between generations until every node is updated —
accepted. The father's node (old firmware) must be reflashed; until then this node receives no P2P
retransmits (it has direct reception), which is fine.

**Common header (every v2 frame), little-endian:**

| off | size | field | notes |
|---|---|---|---|
| 0 | 1 | `MAGIC` = `0xC5` | not `0x34`, so v1 ⇄ v2 reject each other with no misparse |
| 1 | 1 | `VER_TYPE` | high nibble = version (`0x2`), low nibble = frame type (below) |
| 2 | 2 | `SRC` | low 16 bits of this node's id (from the ESP32 base MAC); identifies the sender in the mesh |
| 4 | 2 | `NET` | mesh `network_id` (frames of a foreign net are dropped) |
| 6 | … | body | per type; only the sensor TLV of a RETRANSMIT is encrypted |
| −4 | 4 | `MAC` | first 4 bytes of AES-CMAC(mesh_key) over bytes `[0 .. len-5]` (header + body) |

The `MAC` authenticates every v2 frame (origin within the mesh + integrity), replacing v1's unauthenticated
CTR. A frame whose MAC does not verify, or whose `NET` differs, is counted and dropped. `SRC` is a label, not
a security boundary (16 bits from the MAC; collisions are unlikely for a handful of nodes, and the full MAC
can travel in a NEIGHBOUR beacon if ever needed).

**Keys and the guest role (decision 2026-12-01).** There is **one shared P2P key** for the whole mesh:
`p2p_mesh.aes_key` in `config/lora_globals.json`. Whoever has that config / that key may decrypt and
authenticate the mesh's P2P frames — that is exactly how read access is granted. It is independent of a
sensor's LoRaWAN session keys (`nwk_skey` / `app_skey`), which live per device in `devices/<name>.json`.

* **Every v2 frame** (all types) is encrypted (the RETRANSMIT TLV) and MAC'd with this single
  `p2p_mesh.aes_key`. v1 used it too, but with a public default (`"4A6F..."` = "JoinTheOpenSourc") and no
  MAC, so it was effectively unprotected; v2 adds the CMAC and the default must be refused (see below). The
  unused per-device `d2d_key` field plays no role in P2P.
* **The guest** (a neighbour given read-only access) receives the **same `config/lora_globals.json`**
  unchanged — it holds no sensor secrets, only the shared `aes_key` (which the guest needs) plus the RF /
  `network_id` parameters it needs to receive anyway; `device_id: "AUTO"` makes the guest derive its own
  node id from its own MAC. No trimmed guest copy is needed. The guest additionally gets a device JSON
  **without** `nwk_skey` / `app_skey`. Lacking the sensor keys it cannot decrypt direct uplinks, cannot send
  a downlink and cannot reconfigure the sensor (downlink jobs already refuse without `nwk_skey`). It only
  reads what the mesh relays. Sensor secrets live solely in `devices/*.json`, never in `lora_globals.json`.
* **Key tiers** — master: `nwk_skey` + `app_skey` (per device) + shared `aes_key`; owner's listener node and
  guest: shared `aes_key` only (+ a device JSON without sensor keys). Master vs. listener/guest differ only
  by whether the device JSON carries the LoRaWAN keys.
* **The `aes_key` is the user's responsibility** (decision 2026-12-01): the Seeed fallback is the public
  constant `"4A6F..."` = "JoinTheOpenSource", and the sdcontent / examples use obvious placeholders. The
  firmware does **not** block or warn on a weak / default key — a user who wants to run the default may
  (their own risk); P2P is gated only by `p2p_mesh.enabled`. Change the key (and `network_id`) to a real
  secret before real deployment, on every mesh node alike.

**Frame types (low nibble of `VER_TYPE`):**

| type | name | body (after the 6-byte header, before the 4-byte MAC) |
|---|---|---|
| `0x1` | RETRANSMIT | DevAddr(4) · FCnt32(4) · FPort(1) · TTL(1) · UTC(4) · FCntDown(4) · TlvLen(1) · TLV(TlvLen, **AES-CTR**) |
| `0x2` | DL_ANNOUNCE | DevAddr(4) · Prio(1) · TtlSec(2) — "I intend a downlink to this sensor" |
| `0x3` | TIME | UTC(4) · QUAL(1: tier[7:6] · hop[5:0]) · NTP_REF(4) — 19 B total (was 15 B; size-rejects old builds) |
| `0x4` | NEIGHBOUR | Count(1) · Count × { DevAddr(4) · Rssi(int8) · Snr(int8) } — sensors this node hears directly |
| `0x5` | CLAIM | DevAddr(4) · FCnt32(4) · Slot(1) — retransmit-slot protocol (§3.3) |

* **RETRANSMIT.** The TLV is AES-CTR encrypted with the shared `p2p_mesh.aes_key`; FCnt32 is the full 32-bit
  uplink counter (resolved via the uplink MIC), so the nonce `(DevAddr, FCnt32)` never repeats. `FCntDown`
  carries this node's known downlink counter for that
  sensor (0 = unknown); every receiver takes the **highest** value it sees as the current counter and
  persists it (§2a), so the per-device counter stays in sync across the mesh without a dedicated message and
  survives one node losing its SD card. UTC is applied before the duplicate check (as in v1).
* **DL_ANNOUNCE.** Sent as soon as a node queues a downlink for a sensor (there is ~1 min until the next
  uplink, plenty of time). A node hearing an announce for the same DevAddr holds its own downlink back to a
  later uplink; ties break by `Prio` (random), then lower `SRC`. This replaces the v1 in-window CLAIM (the
  1 s RX1 window is too short for a reliable CLAIM — measured: a 6-byte CLAIM is ≈ 250 ms at SF10). The
  initiating node still sends the downlink itself (user decision); delegation ("please send for me", best
  RSSI/SNR to the sensor from the NEIGHBOUR table) is a later extension.
* **TIME.** Decoupled from SNTP: a node schedules it into a free gap computed from the observed RX cycles of
  sensors and peers, skips it when a RETRANSMIT already carried UTC within the last hour, and uses an odd
  fallback period (≈ 3611 s) so two nodes do not lock step.
* **Time provenance / quality (2026-12-08).** Every mesh time now carries a tier so a trustworthy clock
  propagates while a guess never does: **NTP** (own SNTP, fresh or free-running since it this power cycle),
  **MESH** (adopted from an NTP-rooted peer, `hop` counts the relays), **ESTIMATED** (SD-fallback guess),
  **NONE**. `NTP_REF` is the UTC of the chain origin's last real NTP sync (absolute → hop-independent
  freshness). A receiver adopts only tier ≥ MESH, and then only if strictly better: own fresh NTP (< 6 h)
  always wins; an NTP node with a stale clock may switch to a peer with a newer `NTP_REF`; a MESH node
  prefers a direct NTP source, then a fresher origin, then fewer hops. **ESTIMATED/NONE is never adopted and
  never announced** — so after a full blackout where every node loads its own SD-fallback (worst case 2) no
  node syncs any other (each keeps its own best guess), while one node that kept real time on a 5 V USV
  (worst case 1) leads the whole mesh. The RETRANSMIT piggyback carries no tier byte: a node piggybacks its
  UTC **only** when its tier ≥ MESH, so a valid piggyback always means "NTP-rooted" and a receiver with
  nothing adoptable yet (NONE/ESTIMATED) may take it. **Reactive TIME:** a node holding adoptable time that
  hears a RETRANSMIT with `UTC=0` (a peer relayed values but has no clock — e.g. a fresh node that decoded
  the sensor directly and won the retransmit slot) sends a prompt standalone TIME (jittered), instead of
  waiting out the ~1 h fallback; it is cancelled the moment any valid mesh UTC is heard, so only one holder
  transmits. A node with **NONE** may still show live values and evaluate alarm thresholds, but must never
  archive.
* **Archive integrity under unreliable time (2026-12-09).** The RP2040 only writes the archive while time
  is **trustworthy** (`TIME_FLAG_ACCURATE`, i.e. NTP or MESH; `data_storage_time_is_trusted()`). While time
  is only an SD-recovered **estimate** (`TIME_FLAG_ESTIMATED`), live samples keep flowing into the RAM
  bucket accumulator but each completed bucket is **buffered in the existing pending ring** (marked with a
  retro-fill bit in the record's `level` byte) instead of being written — so a drifting estimate never
  pollutes the archive. On the ESTIMATED→trusted edge (detected in the `0x3A` handler before the clock
  jumps) `data_storage_retrofill_arm(offset)` shifts every buffered record's ts by `real − estimated` and
  releases it; the normal paced pending drain (≤ 32/tick) then back-dates it into the archive oldest-first,
  ahead of live writes, preserving the monotonic-ts invariant `arc_scan_range` relies on. Hourly/daily
  aggregation is likewise gated on trusted time, so no aggregate is produced for the estimated window
  (raw is complete after retro-fill; a long estimated window may leave an hour/day aggregate gap). The
  feature is compile-switchable: `CISTERN_BUFFER_ON_UNTRUSTED_TIME` (default 1; 0 = legacy, estimated
  archives directly). The 61 s re-push flag now follows `tier ≥ MESH` (not own-NTP only), so a MESH node
  keeps archiving.
* **SD-backed spill buffer (2026-12-09).** The estimated-time buffer is primarily the LittleFS file
  `/data/pending_spill.bin` (not the volatile RAM ring): whenever LittleFS is mounted, records are appended
  there immediately, so the buffer is **reboot-safe within a session** and bounded only by keeping ≥60 % of
  the card free (live-checked). The RAM ring stays as the fallback for the brief windows LittleFS is
  unavailable (card out / USB-MSC) and is migrated onto the spill tail when it returns. On boot a leftover
  spill is discarded (**keep-only-final-session** — pre-reboot data cannot be exactly dated without an RTC).
  The paced drain (≤32/tick) writes the spill (oldest first) then the ring into the archive; `pending_prepare`
  applies the one armed retro-fill offset per record; the file is removed once fully drained. A node can thus
  buffer for weeks offline and back-fill the whole span non-blocking once time returns.
* **NEIGHBOUR.** Lets every node learn, per (sensor, node), the RSSI/SNR at which that node hears the sensor
  — the neighbour table (rename `lora_p2p_peer_t`). Receiving a sensor does not prove it hears us, so this
  plus the ACK of confirmed downlinks tells which node is best placed to reach a given sensor. Archive it
  (RP2040, per device/node) for later analysis of the mesh.

### 3.3 Retransmit slot protocol (CLAIM, user design)

Window = the shortest sensor interval (today 60 s) minus the uplink overhead of other sensors; it must hold
2 CLAIMs + n retransmits. A slot = one CLAIM on air + its reception + evaluation (≈ 400 ms at SF10/BW125).
1. pick a random slot; 2. listen — no foreign CLAIM for this DevAddr/FCnt, no sensor frame, noise floor
plausible; 3. send CLAIM (type `0x5`); 4. wait another random slot, re-check the floor; 5. send a second
CLAIM (the first may be lost); 6. send the RETRANSMIT. A node that hears a foreign CLAIM for the same
DevAddr/FCnt holds off and drops its own retransmit once the claimed frame arrives (sends after a timeout if
it never does). A and B win alternately (fairness), so direct-reception duplicates no longer collide (the
measured cause of the P2P losses: 46 of 274 of our retransmits started while a frame was being received).

### 3.4 Implementation status

Spec frozen 2026-12-01. **Stage 1 implemented + flashed 2026-12-01** (ESP32 only): v2 header, 4-byte
AES-CMAC, RETRANSMIT with FCnt32 CTR nonce and shared FCntDown (highest-wins adoption + persist), v1 TX/RX
replaced (v1 frames ignored with a log line), node id from MAC (a weak / default `aes_key` is the user's
own risk, not blocked). Serial test
hook `lora_p2p_inject` builds a valid v2 frame and feeds it into the RX path (no second node needed);
`corruptmac` tests MAC rejection, ttl>1 tests the on-air re-retransmit. **Found during the test: the unit's
card still had the public-default `aes_key` / NetID 0x4A6F ("JoinTheOpenSource"); the user set a real random
key + NetID (kept in `SDbackup/config/lora_globals.json`, git-ignored). The default is no longer blocked —
it is the user's choice (see above).**

**Stage 2 implemented 2026-12-02** (NEIGHBOUR beacon + local observation tables + RP2040 archive). Three
tables, two concerns:

* **Local observation (every node, pure RX).** Two tables answer "what is on my channel":
  * **KNOWN** = the existing device status table (`s_device_status`, configured devices = exactly those we
    can decode). Enriched with `rx_count_p2p` so the console shows a direct-vs-relayed split.
  * **UNKNOWN** = a new ring buffer (`MAX_LORA_UNKNOWN_RX` = 8, newest on top, oldest evicted) of senders we
    cannot decode: an unconfigured DevAddr (`LORA_UNK_NO_DEVICE`) or a configured DevAddr whose uplink MIC
    fails (`LORA_UNK_MIC_FAIL` = wrong `nwk_skey`). This is the commissioning aid — a new sensor whose keys
    do not match appears here with its DevAddr, so it is clearly a key/decoder mismatch, not a radio fault.
    A frame that does not parse as LoRaWAN carries no DevAddr (`LORA_UNK_NOT_LORAWAN`, reserved).
* **Mesh NEIGHBOUR table** (`lora_neighbour_t`, replaces the misnamed `lora_p2p_peer_t`; v2 supplies the
  `SRC` node id so it is finally keyed by (node, sensor), not sensor alone). `src_node == own id` =
  our own direct receptions (recorded on every decoded direct uplink); other ids come from received
  NEIGHBOUR beacons. RSSI is clamped to int8 for the beacon. The old peer recording on a RETRANSMIT was
  removed — the RSSI there is the relay→us link, not relay→sensor, so it is not neighbour data.
* **Beacon (type 0x4).** Every ~5 min (+ up to 60 s jitter) a node serializes its own direct-reception
  entries into a NEIGHBOUR beacon and enqueues it on the normal TX queue. Receivers verify the CMAC / NET,
  merge each entry into the neighbour table and forward the raw entries to the RP2040 (`0x48`). Proper
  gap-finding before TX comes with the CLAIM slot protocol (stage 4); for now the beacon is low-rate and
  jittered.
* **RP2040 archive.** `mesh_neighbours.{hpp,cpp}`: a bounded RAM table (`MESH_NEIGH_MAX` = 24, keyed by
  (src, dev_addr), LRU-evicted) folded from each `0x48` packet in the handler (no I/O), persisted as a
  capped text snapshot `/data/neighbours.csv` from loop1 under `g_comm_mutex` (dirty flag + ≥ 60 s between
  writes, one `littlefs_driver_rewrite_file`, never from the packet handler) and reloaded at boot. A
  per-observation time series is a later extension.
* **Console / test.** `lora_rx [known|unknown|neighbours]` dumps the three tables; `lora_p2p_neighbour
  <src> <devaddr:rssi:snr> … [corruptmac]` builds a real-key v2 beacon and injects it into the RX path
  (no second node), the beacon counterpart of `lora_p2p_inject`.

**Stages 3-5 implemented 2026-12-02** (downlink + retransmit coordination + decoupled TIME):

* **(3) DL_ANNOUNCE (type 0x2).** A downlink job gets a random `prio` at creation and broadcasts
  `DL_ANNOUNCE(DevAddr, Prio, TtlSec)` (TtlSec = device interval × 2, 60–300 s), re-announced every
  ~45 s while active. On receiving a foreign announce for a sensor we also have a job for, the higher
  `prio` wins (tie → lower `SRC`); the loser sets a hold (`s_dl_hold[idx]`, until `now + TtlSec`) and
  `dl_on_uplink` refuses to arm RX1 while held, so the two downlinks do not both hit the same window.
  An already-armed answer is withdrawn when a winning announce arrives. Replaces the v1 in-window CLAIM.
* **(4) CLAIM slot protocol (type 0x5), §3.3.** The direct-decode retransmit no longer fires blindly
  1.5–2.8 s after the uplink; it goes through a per-sensor coordinator (`s_rtx[]`, `rtx_start` /
  `rtx_service`): pick a random slot (0–4 × 450 ms), send `CLAIM(DevAddr, FCnt32, Slot)`, wait a slot,
  send a second CLAIM, then the RETRANSMIT. Hearing a foreign CLAIM for the same (DevAddr, FCnt) holds
  us off (`rtx_on_foreign_claim` → `RTX_HELD`); receiving the peer's RETRANSMIT drops ours
  (`rtx_on_retransmit_received`, called before the duplicate early-return); if neither happens within
  2.5 s we send anyway. TTL re-propagation stays a direct enqueue (TTL-bounded, dup-checked; routing it
  through CLAIM would cancel itself on its own trigger). This targets the measured collision cause
  (two masters retransmitting the same uplink).
* **(5) TIME decoupled from SNTP (type 0x3).** TIME is v2 (the old v1 8-byte frame is gone). An
  odd-period fallback scheduler (≈ 3611 s + jitter) broadcasts it only when no UTC has travelled the mesh
  within the last hour (`s_last_mesh_utc_ms`, refreshed by every retransmit that carries UTC and every
  received RETRANSMIT/TIME). In normal operation the 300 s retransmits keep it fresh, so a standalone TIME
  almost never fires. Since 2026-12-08 the frame carries a quality tier + hop + `NTP_REF`, RX adopts by
  provenance (not just "no own SNTP"), ESTIMATED/NONE is never adopted or announced, and a time-holder
  reacts to a `UTC=0` retransmit with a prompt TIME offer — see **Time provenance / quality** in §3.2.
* **Console / test hooks:** `lora_p2p_announce <src> <devaddr> <prio> <ttl>`, `lora_p2p_claim <src>
  <devaddr> <fcnt32> [slot]`, each `[corruptmac]`; both inject real-key v2 frames into the RX path.

All P2P v2 stages (1-5) are now implemented. Packet IDs / structs touched are listed in §6. Node id
(`SRC`) source: `p2p_mesh.device_id` in `lora_globals.json` (`"AUTO"` = low 16 bits of
`esp_read_mac(ESP_MAC_WIFI_STA)`). Next: a multi-day field test, then flash the father's node (same
mesh key) for de-facto real operation.

## 4. Live telemetry on the ESP32

`VIEW_EVENT_LORA_TELEMETRY` consumers: `alarm/alarm_evaluator.c` (thresholds → `0xA6` buzzer), `display/cistern_view.c` (live widgets), `lora/lora_diag_view.c`, `cmd/cmd.c` (injects test values).

## 5. Chart archive queries

```
widget ─► chart_query_scheduler_subscribe(dev_addr, key, zone, step, points, ...)
scheduler (bucket boundary crossed) ─► 0x3B GET_CHART_DATA ─► RP2040 data_storage_query_chart()   (mode GRID)
                                                              └► RP2040 data_storage_query_lttb()   (mode LTTB)
RP2040 ─► 0x3C RES_CHART_DATA (req_id, status, step, count, chart_data_point_t[] [, extremes]) ─► scheduler ─► widget
```
`cistern_view.c` subscribes 3 zones for `depth`: 7 × 86400 s, 12 × 7200 s, 11 × 300 s (zone 3 = live value).
The scheduler has 24 subscription slots of up to 100 points each (`CHART_SUB_MAX_POINTS`), held in PSRAM.

**Query modes (byte 45 of `0x3B`):**

* `CHART_QUERY_MODE_GRID` (0): one value per grid step, right-aligned, empty steps as `DATA_FLAG_NO_DATA` (bar charts).
* `CHART_QUERY_MODE_LTTB` (1): Largest-Triangle-Three-Buckets reduction for point/line charts (`trend_graph`).
  The window is split into `CHART_LTTB_BUCKETS(pts)` = 2/3 · pts time buckets (66 for 100 points, so gap
  markers still fit); `step` in the answer is the bucket width. Day, hour and raw levels are joined
  chronologically (day records before the first hour record, hour records before the first raw record).
  Two streaming passes over the archive (bucket statistics, then selection), no record buffer:
  one point per non-empty bucket at its real timestamp, the newest value is always kept, a
  `DATA_FLAG_NO_DATA` marker separates records further apart than the expected spacing of their level
  (raw: update interval + tolerance, hour 1.5 h, day 1.5 d, never less than one bucket). Alarm flags come
  from the bucket minimum / maximum as in GRID mode; `DATA_FLAG_ESTIMATED` from the selected record.
  The answer carries a 9-byte trailer after the points, `chart_window_extremes_t` (`min` f32, `max` f32,
  `valid` u8): minimum / maximum of **every** record in the window (hour / day records contribute their
  min / max), so short peaks that the point selection skipped are known. The ESP32 parser accepts it only
  if the packet is long enough (older RP2040 firmware: the scheduler takes the extremes from the points);
  `chart_query_scheduler_get_window_extremes()` hands it to `trend_graph` (dashed min / max lines).

**Alarm coloring of history bars:** the archive stores values and quality flags only, no alarm state.
Each query carries the current alarm levels of the key and their severities; the RP2040 marks a
bucket `DATA_FLAG_ALARM_WARN` or `DATA_FLAG_ALARM_DANGER` when any value behind it crossed a level
(bucket minimum for the falling level, maximum for the rising level, so episodes inside an hour or day
are visible). Hysteresis and damping are not applied here; the alarm journal records what actually
alarmed. The view re-queries the history when the device config arrives or a threshold is changed.
Only one query is in flight at a time; after each answer the scheduler waits `CHART_QUERY_GAP_MS` (100 ms) before the next one, so pages with many charts fill gradually instead of in one burst.

## 5a. Link flow control (both directions)

Rule: a page may take longer to fill, but neither MCU may stall. No side sends large blobs at once, no side blocks while holding a shared lock.

**RP2040 → ESP32** (`rp2040/src/uart_link.cpp`)
* Every packet goes through `uart_link_send()` into a 6 KB ring buffer (both cores). Only core 1 transmits, in `uart_link_process()`.
* Pacing: after a packet of *n* bytes the next one waits `max(2 ms, n / 32 B/ms)` (≈ 32 KB/s, about a third of the line rate). A 40 B telemetry packet is followed by 2 ms of silence, a 1 KB file packet by 32 ms.
* Large or many packets are produced incrementally: the alarm history stream sends one entry per loop pass when `uart_link_can_send()` allows it (no `delay()`); a device config (`0x3F`) is streamed only when `uart_link_can_queue()` reports ring room for the whole burst (fragments + its `0x46`; `uart_link_can_send()` is a single-packet check and rejects anything above `UART_LINK_MAX_PACKET`, so it must never gate a burst — the burst size is `static_assert`ed to fit the 6 KB ring, and a stall >5 s is logged), and is split into ≤512 B fragments (header: `wire_ver, dev_idx, total_devs, frag_idx, frag_count, total_bytes`), so `lora_device_config_t` may grow past one packet. The ESP32 reassembles into a staging buffer and swaps it into the live device table only once every fragment of every device has arrived intact; a wire-version / struct-size mismatch (e.g. one MCU flashed stale) is logged loudly and the previous device set is kept — it never leaves the list empty.
* Maximum packet size `UART_LINK_MAX_PACKET` = 1536 B (below the 2048 B receive buffers on both sides). One `0x3F` fragment (`LORA_DEV_CFG_FRAG_HDR` + `LORA_DEV_CFG_FRAG_PAYLOAD`) fitting is checked at compile time.

**ESP32 → RP2040**
* The alarm journal is uploaded by the UART task as acknowledged chunks of 4 entries: chunk *k+1* is sent only after `0xAC RES_ALARM_SAVE` for chunk *k* (the RP2040 writes each chunk to SD first). Missing or negative acks restart the upload from chunk 0 (3 attempts), then the journal stays dirty and is retried later.
* Chart queries: one in flight (see above). Threshold / offset writes: one request, waiting for its response.

**ESP32 receive path** (`main/rp2040/rp2040.c`)
* The UART task (and with it the UART ISR) is pinned to core 1 at priority 7, above LVGL (6): the RGB bounce-buffer ISR on core 0 copies 28.8 KB from PSRAM per interrupt and starved the UART ISR under render load. The RX FIFO interrupt fires at 64 of 128 bytes (default 120 left only ~87 µs). Slow work is deferred out of the task (the SX1262 init for `0x35` runs in the LoRa task). The task never takes the LVGL lock: views pick up model changes with LVGL timers (`alarm_view_notify_change()`, `gui_header_set_alarm_state()` only set flags).
* Events are posted with a timeout (telemetry 50 ms, control events 500 ms) instead of `portMAX_DELAY`; when the event loop (queue 32) stays congested, telemetry is dropped and counted rather than stalling reception.
* UART driver events are monitored: on a FIFO / ring buffer overflow the input is flushed, the COBS framer resynchronized and a warning logged.

**Diagnostics** (switchable): `UART_LINK_DIAG` (`rp2040/src/uart_link.hpp`), `RP2040_LINK_DIAG` (`main/rp2040/rp2040.h`), `LV_PORT_RENDER_DIAG` (`main/lv_port.h`). Every 30 s, only when there was traffic:
* RP2040 `[LINK]`: TX packets/bytes, drops, queue high-water mark, RX packets/bytes, overflows, slowest packet handler.
* ESP32 `[LINK]`: RX packets/bytes, decode errors, oversized fragments, overflows, line errors, slowest handler, event drops and longest post wait, TX packets/bytes, longest blocking write.
* ESP32 `[RENDER]`: rendered frames, average and maximum render time.

## 6. UART packet table (complete)

| ID | Name | Dir | Payload / meaning |
|---|---|---|---|
| `0x20` | CMD_GET_SYS_INFO | E→R | defined, not handled on RP2040 |
| `0x21` | RES_SYS_INFO | R→E | defined, unused |
| `0x22` | CMD_SET_ESP_MAC | E→R | 6 B MAC + 11 B expected SD label + 1 B mode (0 = boot announce: config push, 1 = label resync: config push only if the label changed) |
| `0x30` | CMD_SD_GET_INFO | E→R | – |
| `0x31` | RES_SD_INFO | R→E | present, usb_mounted, state, total_mb, label |
| `0x32` | CMD_SD_FORMAT | E→R | format_type (0 = LittleFS, 1 = full SD) + label[12] |
| `0x33` | RES_SD_FORMAT | R→E | success |
| `0x34` | CMD_USB_MSC_TOGGLE | E→R | enable |
| `0x35` | PUSH_LORA_CFG | R→E | globals + device count |
| `0x36` | CMD_LORA_RAW_FRAME | E→R | DevAddr(4) RSSI(2) SNR(1) Len(1) Payload |
| `0x37` | CMD_SET_TIME_CFG | E→R | posix_tz[64] + time_format[8] |
| `0x38` | CMD_READ_FILE | E→R | offset (uint32) + path; one chunk per request (stop-and-wait) |
| `0x39` | RES_FILE_DATA | R→E | status, chunk_len (uint16), total size (uint32), offset (uint32), data (max 512 B); the ESP32 requests the next offset until the file is complete |
| `0x3A` | CMD_SYNC_TIME | E→R | utc_ts(4) + flags(1) |
| `0x3B` | CMD_GET_CHART_DATA | E→R | req_id, dev_addr, key, start, end, step, pts, alarm_min, alarm_max, alarm flags (byte 44, `CHART_ALARM_MIN/MAX_IS_WARNING`), query mode (byte 45, `CHART_QUERY_MODE_GRID/LTTB`, §5) |
| `0x3C` | RES_CHART_DATA | R→E | req_id, status, step, count, points[]; LTTB mode: + window extremes (min f32, max f32, valid u8, §5) |
| `0x3D` | CMD_GET_TIME | E→R | – |
| `0x3E` | RES_TIME | R→E | last_utc(4) |
| `0x3F` | PUSH_LORA_DEV | R→E | one device-config fragment: `wire_ver, dev_idx, total_devs, frag_idx, frag_count, total_bytes(u16)` + ≤512 B payload; reassembled + committed atomically |
| `0x40` | CMD_SET_THRESHOLD | E→R | patch threshold in device JSON on SD |
| `0x41` | RES_SET_THRESHOLD | R→E | 1 = OK, 0 = ERR |
| `0x42` | CMD_SET_OFFSET | E→R | patch offset in device JSON on SD |
| `0x43` | RES_SET_OFFSET | R→E | 1 = OK, 0 = ERR |
| `0x44` | CMD_GET_LAST_VALUE | E→R | dev_addr(4) + key[16]: newest archived value of a key |
| `0x45` | RES_LAST_VALUE | R→E | dev_addr, key[16], status (1 = value), value (float), timestamp, expected interval (s), unit[8]; posted on the ESP32 as `VIEW_EVENT_ARCHIVE_LAST_VALUE` |
| `0x46` | PUSH_MQTT_DEV | R→E | dev_addr, count, count × {key[16], flags (bit 0 value, bit 1 alarm), expire_after_sec (uint32)}; sent right after the device's `0x3F` (§7) |
| `0x47` | CMD_SET_FCNT_DOWN | E→R | dev_addr(4) + fcnt_down(4): persist the device's downlink counter into its JSON (FAT32) |
| `0x48` | NEIGHBOUR_OBS | E→R | src_node(2) + count(1) + count × {dev_addr(4), rssi(int8), snr(int8)} + utc(4): mesh neighbour observations, archived as a capped LittleFS snapshot (`/data/neighbours.csv`) |
| `0x49` | CMD_SET_GUI_PREF | E→R | key(null-terminated) + value(null-terminated): persist a GUI preference as a flat dotted key into `/gui/storage/prefs.json` (FAT32), e.g. `cistern_view.horiz_bargraph.bar_scale_mode`=`foc`. General GUI settings store, not a device config |
| `0x4A` | CMD_SET_MQTT_CFG | E→R | mqtt.json content (null-terminated string): write `/config/mqtt.json` atomically (tmp+rename). Sent by the broker settings modal |
| `0x4B` | RES_SET_MQTT_CFG | R→E | status (uint8_t: 1=OK, 0=ERR); the ESP32 reloads the bridge on OK |
| `0xA0` | CMD_COLLECT_INTERVAL | E→R | defined, not handled |
| `0xA1/0xA2` | CMD_BEEP_ON/OFF | E→R | legacy click |
| `0xA3/0xA4` | CMD_SHUTDOWN / POWER_ON | E→R | sensor power |
| `0xA5` | CMD_RESCAN_GROVE | E→R | defined, not handled |
| `0xA6` | CMD_ALARM_SET | E→R | tON_ms(2) + tOFF_ms(2) |
| `0xA7` | CMD_ALARM_MUTE | E→R | mute_sec(4), 0 = indefinite |
| `0xA8` | CMD_ALARM_REARM | E→R | – |
| `0xA9` | CMD_ALARM_SAVE | E→R | chunk_idx, total, count (≤ 4), entries[]; next chunk only after `0xAC` |
| `0xAA` | CMD_ALARM_LOAD | E→R | – |
| `0xAB` | RES_ALARM_LOAD | R→E | chunk_idx, total, count, entries[] (one entry per packet, paced) |
| `0xAC` | RES_ALARM_SAVE | R→E | chunk_idx, status (1 = written to SD); ack per `0xA9` chunk, flow control |
| `0xBB` | LORA_TELEMETRY | R→E | DevAddr, FCnt, type, context, key, unit, value |
| `0xBC` | LOCAL_TELEMETRY | R→E | onboard/Grove sensors |

Next free ID: `0x4C` (e.g. a planned CLEAR_CHANNEL_HISTORY per NTTW roadmap).

## 7. MQTT / Home Assistant

```
device JSON "mqtt" block ─► RP2040 lorasensors_load_all() ─► 0x46 per device ─► ESP32 mqtt_bridge (selection)
/config/mqtt.json ─► ESP32 rp2040_read_file_from_sd() (2.5 s after the last 0x35/0x46) ─► broker settings
VIEW_EVENT_LORA_TELEMETRY ─► mqtt_bridge queue ─► bridge task ─► esp-mqtt outbox ─► broker
alarm_evaluator (1 s poll per selected key) ─► alarm state topic
```

* Only keys listed in the `mqtt` block of a device JSON are published (per SenseCAP: each SD card selects
  its own keys). No file `/config/mqtt.json` or `"enabled": false` → no connection at all.
* Node id: `sensecap_<last 3 MAC bytes>` (matches the SD label `SCAP_XXXXXX`).
* Device identity in HA: LoRa sensors `lora_<dev_eui>` (`lora_<dev_addr>` without `dev_eui`), shared by all
  SenseCAPs that forward the sensor, with `via_device` = node. Onboard / Grove sensors (dev_addr ≤ 0x7F),
  `rssi` and `snr` belong to the SenseCAP device (reception quality differs per receiver).
* If two SenseCAPs select the same key of the same sensor, HA receives the same `unique_id` twice and
  keeps the first one; select every sensor key on one SenseCAP only.

| Topic | Payload | Retain |
|---|---|---|
| `<base>/<node>/status` | `online` / `offline` (last will) | yes |
| `<base>/<node>/<obj>/<key>` | value (`1.25`, `42`, string) — `<obj>` = `lora_<id>` or `i2c_<addr>` | `retain_states` |
| `<base>/<node>/<obj>/<key>/alarm` | `ok` / `info` / `warning` / `danger` (most severe tripped threshold, hysteresis and damping applied) | yes |
| `<base>/<node>/<obj>/rssi`, `.../snr` | reception of the device's last frame at this SenseCAP (P2P listener: the relaying hop) | `retain_states` |
| `<prefix>/sensor/<node>/<obj>_<key>[_alarm]/config` | HA discovery (`unique_id`, `state_topic`, `availability_topic`, `device_class` / `state_class` / unit from the unit, `expire_after`, `device`, `origin`) | yes |

* Discovery of a value entity is published with its first value (type and unit come from the telemetry,
  so discovery and values always agree); alarm, RSSI and SNR entities are known in advance.
* `expire_after` (LoRa values, RSSI, SNR): `expire_after_sec` of the key, else 2 × expected interval + 60 s
  (archive `expected_interval_sec`, else `report_interval_sec`), the staleness rule of the GUI. Onboard
  sensors rely on the node availability; they are published at most every `local_interval_sec`.
* Sync after every connect and config reload: the bridge subscribes to `<prefix>/+/<node>/+/config` for 3 s,
  publishes an empty retained config for every collected topic that no selected entity produces any more
  (HA removes the entity), then publishes all known configs. HA birth (`<prefix>/status` = `online`)
  republishes the configs.
* Changing `base_topic` or `discovery_prefix` leaves the retained messages under the old names on the broker.
* Threading: the UART task and the event loops only copy into a staging table (spinlock) or the bridge
  queue (no wait); publishing uses `esp_mqtt_client_enqueue` (outbox limit 32 KB), so a slow broker never
  blocks the link. Entity table, collected topics, staging tables and queue live in PSRAM.

## 8. Differences found vs. AGENTS.md

* AGENTS.md §6 lists only 15 packets; the table above is complete (0x20–0x22, 0x32–0x34, 0x38/0x39, 0x3F–0x43, 0xA9–0xAB are missing there).
* P2P type `0x01` (CLAIM) is not mentioned in AGENTS.md.
* RP2040 code lives in `rp2040/src` and `rp2040/include`, not `rp2040/main`.
* Virtual decoder outputs (`volume`, `flowrate`) are sent to the ESP32 but were not archived (fixed with the `archive` block, see OVERVIEW_SDCARD.md).
* `sdcontent/gui/media_standards.json` was not loaded by any code (fixed: loaded by `media_standards_load_from_sd()`).
* Virtual decoders were not scoped per device (fixed: `virtual_decoder_config_t.dev_addr`, blackboard keyed by device + key).
* `main/AGENTS.md` and `main/ARCHITECTURE_PRE-FORK.md` describe the upstream Seeed fork (partly Chinese) and are outdated relative to the root AGENTS.md.
