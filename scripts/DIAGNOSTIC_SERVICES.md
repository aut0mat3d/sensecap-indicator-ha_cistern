# Diagnostic helper services (host side)

Two host-side diagnostic helpers were run as **transient** systemd user units during the
RF/desense investigation and the long logging runs. They are **not** persistent services:
there is deliberately **no `.service` file on disk** — a `systemd-run --user` unit lives only
in `/run/user/<uid>/systemd/transient/` and disappears on `stop` or reboot. This note records
how they were launched so the setup can be reproduced on demand; the Python scripts themselves
are tracked in this folder.

> Status: not currently needed. Set up again manually only if a desense / reception
> investigation is reopened. The firmware itself needs none of this at runtime.

> Not to be confused with the **archive mirror** (section 3) — that one *is* a permanent,
> enabled user service, because it is production data capture, not a debug helper.

## 1. Serial logger — `sensecap_serial_logger.py`

Captures both consoles to timestamped logs in `~/sensecap_logs` and exposes a **command FIFO**
per MCU (`esp32.cmd`, `rp2040.cmd`) so console commands can be sent while logging.

```bash
# start (transient user unit) — ABSOLUTE script path is required
# (systemd-run starts in $HOME, not the repo)
systemd-run --user --unit=sensecap-logger \
  /usr/bin/python3 \
  /home/raobereg/Code/sensecap-indicator-ha_cistern/scripts/sensecap_serial_logger.py

# defaults: --esp /dev/ttyUSB0  --rp /dev/ttyACM0  --outdir ~/sensecap_logs
# send a console command, e.g. dump an archive channel:
echo 'arc_dump depth raw 24 *' > ~/sensecap_logs/rp2040.cmd

# stop
systemctl --user stop sensecap-logger
# a transient unit vanishes after stop; if a later start says "unit already exists":
systemctl --user reset-failed sensecap-logger
```

Caveat: opening `/dev/ttyUSB0` resets the ESP32 once (CH340 DTR pulse on open).
Ports: `ttyACM0` = RP2040 (USB 2886:0050), `ttyUSB0` = ESP32 (CH340 1a86:7523).

## 2. Deaf-radio probe — `sensecap_deaf_probe.py`

Ran alongside the logger for unattended overnight runs. It watches the logger's ESP32 log for
an `[RF] noise episode start` line, or for a total absence of any SX1262 IRQ for `--silence`
minutes (the sensor transmits every 5 min, so prolonged silence means the receiver is deaf).
On a trigger it sends `lora_rssi` / `lora_scan` console commands through the logger's FIFO to
characterise the state, with a `--wait` window that keeps a natural recovery (e.g. the hourly
time-broadcast TX) observable.

```bash
# start (needs the logger running first — it uses the logger's logs + FIFO)
systemd-run --user --unit=sensecap-deaf-probe \
  /usr/bin/python3 \
  /home/raobereg/Code/sensecap-indicator-ha_cistern/scripts/sensecap_deaf_probe.py
# defaults: --logdir ~/sensecap_logs  --silence 12 (min)  --wait 25 (min)

# stop
systemctl --user stop sensecap-deaf-probe
systemctl --user reset-failed sensecap-deaf-probe   # if needed
```

## Checking / cleaning up

```bash
systemctl --user list-units --all | grep -i sensecap     # loaded transient units
systemctl --user show sensecap-deaf-probe -p ExecStart -p ActiveState   # inspect one
find ~/.config/systemd /etc/systemd /run/systemd -iname '*sensecap*'    # persistent files (none expected)
```

See also `sensecap_gap_analyze.py` (offline analysis of archive gaps from the captured logs).
Background: `docs_extensions_n_changes/NEXT_STEPS.md` §2 (desense investigation) and the
`project-status` notes from 2026-11-29/30.

---

## 3. Archive mirror — `sensecap_archive_mirror.py` (PERMANENT service)

Unlike the two transient helpers above, this is a **permanent, enabled** user service: it is the
serverless local capture of the on-device SD archive (SQLite at `~/sensecap_archive/mirror.sqlite`),
read-only (`arc_list` + `arc_range` only). It is the **proxy** that owns `/dev/ttyACM0` — the serial
logger (section 1) and this mirror cannot both own that port at once; stop one before using the other.
Full design + roadmap: `NEXT_STEPS.md` §3b.

**Where it stores data:** one portable local SQLite file, no server, no DB engine running:

```
~/sensecap_archive/mirror.sqlite          # the mirror DB (override with --db <path>)
~/sensecap_archive/*.png                  # plot outputs from the `plot` mode land here too
```

Schema — two tables:
* `samples(dev, key, level, ts, value, vmin, vmax, cnt, flag)`, PRIMARY KEY `(dev, key, level, ts)`.
  The composite key + `INSERT OR IGNORE` makes every sync idempotent (re-syncing a window never
  duplicates rows). `level` is `raw` / `hour` / `day`; `flag` is the archive quality flag
  (REAL / HOLD / ESTIMATED, SOLID / DEGRADED).
* `meta(k, v)` — the binding and sync progress: `bound_serial`, `bound_devaddr`, `last_sync`
  (plus the per-channel high-water marks drive incremental `arc_range` pulls).

The file is just a file: copy it, open it with `sqlite3`, or read it via the tool's `plot` / `stats`
modes. The daemon writes into it incrementally every interval.

**Unique device binding (important):** the tool binds to exactly one SenseCAP by USB serial
(`bound_serial` + `bound_devaddr` stored in the DB on first run) and refuses any other board — so a
Raspberry Pico (VID `2E8A`), a second RP2040 used for development, or another SenseCAP plugged in for
flashing is **never** dumped. The current unit's serial is `4250305031363914` (DevAddr `05975DC9`).

```bash
# installed unit file (on disk, enabled, Linger=yes -> starts at boot without login):
#   ~/.config/systemd/user/sensecap-mirror.service
# ExecStart: python3 .../sensecap_archive_mirror.py daemon --interval 120 --serial 4250305031363914

systemctl --user status  sensecap-mirror.service      # state + recent ticks
journalctl --user -u sensecap-mirror.service -f       # follow live sync ticks
systemctl --user restart sensecap-mirror.service      # e.g. after editing the script
systemctl --user stop    sensecap-mirror.service      # free the port for the serial logger
systemctl --user disable sensecap-mirror.service      # stop auto-start (keeps the unit file)

# list all SenseCAP candidates on USB WITHOUT opening a port (no DTR reset on strangers):
python3 scripts/sensecap_archive_mirror.py devices
# bind a different unit (first run records it; or override explicitly):
python3 scripts/sensecap_archive_mirror.py sync --serial <serial>
```

To migrate the mirror to a different physical unit, point `--serial` at the new serial (and start from a
fresh DB, since `bound_devaddr` is recorded per DB).
