#!/usr/bin/env python3
"""
Serial logger for the SenseCAP Indicator (ESP32-S3 console + RP2040 console).

Reads both consoles in parallel and writes every line with the host wall-clock time in front:

    2026-11-29 21:04:05.123 I (85437668) lora_model: ...

* The ESP32 port is opened with DTR / RTS deasserted (Linux still pulses them once on open, so
  starting the logger resets the ESP32 once; keep it running). The RP2040 port asserts DTR:
  its USB CDC console only writes while a terminal holds DTR (DTR does not reset the RP2040).
* The port is opened exclusively: a second reader (picocom, idf.py flash) fails instead of
  stealing bytes. Stop the logger before flashing; it reconnects by itself once the port is
  free again (also after unplugging).
* Output: one file per port and 2-hour chunk, e.g. ~/sensecap_logs/esp32_2026-11-29_20.log
  (chunks start at 00, 02, ..., 22 local time). ANSI color codes are removed, undecodable bytes
  replaced, so plain grep works without -a.

* Commands: every line written to <outdir>/<name>.cmd (a FIFO created by the logger) is sent to
  that port and noted in the log, e.g.  echo "lora_rssi 50" > ~/sensecap_logs/esp32.cmd

Run in the background (survives closing the terminal):

    systemd-run --user --unit=sensecap-logger python3 scripts/sensecap_serial_logger.py
    systemctl --user stop sensecap-logger
"""

import argparse
import os
import re
import sys
import threading
import time
from datetime import datetime

import serial

ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
CTRL_RE = re.compile(r"[\x00-\x08\x0b-\x1f\x7f]")


class ChunkWriter:
    """Appends timestamped lines to <outdir>/<name>_<date>_<HH>.log, HH = start of the 2 h chunk."""

    def __init__(self, outdir, name):
        self.outdir = outdir
        self.name = name
        self.path = None
        self.fh = None
        self.lock = threading.Lock()

    def _target(self, now):
        chunk = (now.hour // 2) * 2
        return os.path.join(self.outdir, f"{self.name}_{now:%Y-%m-%d}_{chunk:02d}.log")

    def write(self, text):
        now = datetime.now()
        stamp = now.strftime("%Y-%m-%d %H:%M:%S.") + f"{now.microsecond // 1000:03d}"
        with self.lock:
            path = self._target(now)
            if path != self.path:
                if self.fh:
                    self.fh.close()
                self.fh = open(path, "a", encoding="utf-8", buffering=1)
                self.path = path
            self.fh.write(f"{stamp} {text}\n")

    def close(self):
        with self.lock:
            if self.fh:
                self.fh.close()
                self.fh = None


def clean(raw):
    text = raw.decode("utf-8", errors="replace")
    text = ANSI_RE.sub("", text).rstrip("\r\n")
    return CTRL_RE.sub("", text.replace("\r", ""))


class PortHandle:
    """Currently open serial object of a port, shared between reader and command thread."""

    def __init__(self):
        self.ser = None
        self.lock = threading.Lock()

    def send(self, data):
        with self.lock:
            if self.ser is None:
                return False
            self.ser.write(data)
            return True


def command_fifo(path, handle, writer, stop):
    """Forward lines written to the FIFO at `path` to the port (one command per line)."""
    if not os.path.exists(path):
        os.mkfifo(path, 0o600)
    fd = os.open(path, os.O_RDWR)  # RDWR: never EOF when a writer closes
    buf = b""
    while not stop.is_set():
        data = os.read(fd, 1024)
        if not data:
            continue
        buf += data
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            cmd = line.strip()
            if not cmd:
                continue
            # The ESP console runs linenoise in dumb mode here (no terminal answer): '\n' ends a line
            ok = handle.send(cmd + b"\n")
            writer.write(f"#### logger: {'sent' if ok else 'NOT sent (port closed)'}: {cmd.decode(errors='replace')}")


def reader(port, baud, dtr, writer, stop, handle):
    """Read one port forever; reconnect after errors."""
    announced_wait = False
    while not stop.is_set():
        ser = serial.Serial()
        ser.port = port
        ser.baudrate = baud
        ser.timeout = 1.0
        ser.exclusive = True
        ser.dtr = dtr     # applied on open
        ser.rts = False
        try:
            ser.open()
        except (serial.SerialException, OSError) as exc:
            if not announced_wait:
                writer.write(f"#### logger: cannot open {port} ({exc}); retrying")
                announced_wait = True
            stop.wait(2.0)
            continue
        announced_wait = False
        with handle.lock:
            handle.ser = ser
        writer.write(f"#### logger: opened {port} at {baud} Bd")
        buf = b""
        try:
            while not stop.is_set():
                chunk = ser.read(ser.in_waiting or 1)
                if not chunk:
                    continue
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    writer.write(clean(line))
                if len(buf) > 4096:  # no newline for a long time: write what we have
                    writer.write(clean(buf))
                    buf = b""
        except (serial.SerialException, OSError) as exc:
            writer.write(f"#### logger: lost {port} ({exc}); reconnecting")
        finally:
            with handle.lock:
                handle.ser = None
            try:
                ser.close()
            except Exception:
                pass
        stop.wait(2.0)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--outdir", default=os.path.expanduser("~/sensecap_logs"))
    ap.add_argument("--esp", default="/dev/ttyUSB0", help="ESP32-S3 console")
    ap.add_argument("--rp", default="/dev/ttyACM0", help="RP2040 console ('' = off)")
    ap.add_argument("--baud", type=int, default=115200)
    args = ap.parse_args()

    os.makedirs(args.outdir, exist_ok=True)
    stop = threading.Event()
    writers = []
    threads = []
    # ESP32: DTR off (auto-reset circuit); RP2040: DTR on (USB CDC "terminal connected")
    for name, port, dtr in (("esp32", args.esp, False), ("rp2040", args.rp, True)):
        if not port:
            continue
        w = ChunkWriter(args.outdir, name)
        writers.append(w)
        h = PortHandle()
        t = threading.Thread(target=reader, args=(port, args.baud, dtr, w, stop, h), daemon=True, name=name)
        t.start()
        threads.append(t)
        threading.Thread(target=command_fifo, args=(os.path.join(args.outdir, f"{name}.cmd"), h, w, stop),
                         daemon=True, name=f"{name}-cmd").start()

    try:
        while any(t.is_alive() for t in threads):
            time.sleep(1.0)
    except KeyboardInterrupt:
        pass
    finally:
        stop.set()
        for t in threads:
            t.join(timeout=3.0)
        for w in writers:
            w.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
