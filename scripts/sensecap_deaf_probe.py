#!/usr/bin/env python3
"""
Automatic probe of a "deaf radio" state, for unattended overnight runs next to
sensecap_serial_logger.py (uses its log files and its command FIFO).

Trigger: an "[RF] noise episode start" line, or no SX1262 IRQ line at all for --silence minutes
(the sensor sends every 5 min, so silence means the receiver hears nothing).

Sequence per trigger:
  1. at once:              lora_rssi 50   (confirm the level while the state is untouched)
  2. after --wait minutes, only if the state still holds (no IRQ since the trigger):
                           lora_rssi 50, lora_scan 866 870 50 5 (wideband or carrier at 868.3?),
                           then lora_rssi 50 again (did the re-tune of the scan end the state?)
The wait keeps a natural recovery (e.g. the hourly time broadcast TX) observable.

    systemd-run --user --unit=sensecap-deaf-probe python3 scripts/sensecap_deaf_probe.py
"""

import argparse
import glob
import os
import sys
import time

COMMANDS_LATE = ["lora_rssi 50", "lora_scan 866 870 50 5", "lora_rssi 50"]


def newest(logdir):
    files = sorted(glob.glob(os.path.join(logdir, "esp32_*.log")))
    return files[-1] if files else None


def send(fifo, cmd):
    # O_NONBLOCK: never hang if the logger is not running
    try:
        fd = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
    except OSError as exc:
        print(f"cannot open {fifo}: {exc}", flush=True)
        return
    try:
        os.write(fd, (cmd + "\n").encode())
    finally:
        os.close(fd)
    print(f"{time.strftime('%H:%M:%S')} sent: {cmd}", flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--logdir", default=os.path.expanduser("~/sensecap_logs"))
    ap.add_argument("--silence", type=float, default=12.0, help="minutes without any IRQ = deaf")
    ap.add_argument("--wait", type=float, default=25.0, help="minutes before the scan")
    args = ap.parse_args()
    fifo = os.path.join(args.logdir, "esp32.cmd")

    path, pos = None, 0
    last_irq = time.time()
    trigger_at = None      # time of the current trigger, None = no deaf state
    late_done = False
    while True:
        cur = newest(args.logdir)
        if cur != path:
            path, pos = cur, (os.path.getsize(cur) if cur and path is None else 0)
        if path:
            with open(path, encoding="utf-8", errors="replace") as fh:
                fh.seek(pos)
                for line in fh:
                    if "RAW SX1262 IRQ" in line or "LoRa Packet Received" in line:
                        last_irq = time.time()
                        if trigger_at is not None:
                            print(f"{time.strftime('%H:%M:%S')} radio hears again after "
                                  f"{(time.time() - trigger_at) / 60:.1f} min", flush=True)
                            trigger_at = None
                    elif "noise episode start" in line and trigger_at is None:
                        trigger_at = time.time()
                        late_done = False
                        send(fifo, "lora_rssi 50")
                pos = fh.tell()

        now = time.time()
        if trigger_at is None and now - last_irq > args.silence * 60:
            trigger_at = now
            late_done = False
            print(f"{time.strftime('%H:%M:%S')} no IRQ for {args.silence:.0f} min", flush=True)
            send(fifo, "lora_rssi 50")
        if trigger_at is not None and not late_done and now - trigger_at > args.wait * 60:
            late_done = True
            for cmd in COMMANDS_LATE:
                send(fifo, cmd)
                time.sleep(45 if cmd.startswith("lora_scan") else 5)
        time.sleep(2)


if __name__ == "__main__":
    sys.exit(main())
