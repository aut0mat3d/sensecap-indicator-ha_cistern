# Diagnostic helper services (host side)

Two host-side diagnostic helpers were run as **transient** systemd user units during the
RF/desense investigation and the long logging runs. They are **not** persistent services:
there is deliberately **no `.service` file on disk** — a `systemd-run --user` unit lives only
in `/run/user/<uid>/systemd/transient/` and disappears on `stop` or reboot. This note records
how they were launched so the setup can be reproduced on demand; the Python scripts themselves
are tracked in this folder.

> Status: not currently needed. Set up again manually only if a desense / reception
> investigation is reopened. The firmware itself needs none of this at runtime.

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
