#!/usr/bin/env python3
"""
SenseCAP archive mirror — a serverless, local mirror of the on-device SD archive.

The SenseCAP Indicator (RP2040 side) keeps a segmented binary archive on its SD card with a
rolling retention (e.g. raw ~7 days, hour ~48 h, day ~32 days). This tool owns the RP2040 USB
console (ttyACM0), discovers the available channels with `arc_list`, and incrementally pulls new
records with `arc_range` into a local SQLite database — so the full history is kept locally far
beyond the device's own retention, and nothing is lost even when this PC sleeps or is switched off
for a while (each run back-fills whatever is still within the device's retention window).

This is the "proxy" that replaces the debug logger for data capture: it is the sole owner of the
serial port while it runs. It never sends anything but read-only `arc_list` / `arc_range` commands.

Modes:
  sync             one-shot: discover channels, back-fill gaps for every channel/level, exit
  daemon           loop `sync` every --interval seconds (default 120); survives suspend/resume
                   because every tick back-fills from the local high-water mark to now
  plot             draw a PNG from the local DB (--key, --level, --days / --from/--to, --out)
  list             print the device's `arc_list` (what channels/levels exist right now)
  stats            print local mirror coverage per channel/level

Examples:
  scripts/sensecap_archive_mirror.py sync
  scripts/sensecap_archive_mirror.py daemon --interval 120
  scripts/sensecap_archive_mirror.py plot --key depth --level raw --days 3 --out depth.png
  scripts/sensecap_archive_mirror.py stats

Serial notes: the RP2040 CDC console writes only while a terminal holds DTR (DTR does NOT reset the
RP2040). Open at a normal baud — NEVER 1200 Bd, which would trigger the BOOTSEL bootloader.
"""

import argparse
import os
import sqlite3
import sys
import time
import datetime as dt

try:
    import serial
    import serial.tools.list_ports as list_ports
except ImportError:
    serial = None
    list_ports = None

RP2040_VID = 0x2886
RP2040_PID = 0x0050
DEFAULT_BAUD = 115200
DEFAULT_DB = os.path.expanduser("~/sensecap_archive/mirror.sqlite")
LEVELS = ("raw", "hour", "day")

# ── Serial console ───────────────────────────────────────────────────────────


def list_candidates():
    """Return [(device, serial_number)] for every SenseCAP RP2040 console (VID:PID 2886:0050).

    A generic Raspberry Pi Pico is VID 2E8A and a board in BOOTSEL mode enumerates differently,
    so they are excluded here; multiple SenseCAPs are told apart by their unique USB serial.
    """
    if not list_ports:
        return []
    out = []
    for p in list_ports.comports():
        if p.vid == RP2040_VID and p.pid == RP2040_PID:
            out.append((p.device, p.serial_number))
    return out


class Console:
    """Owns the RP2040 USB console. Sends read-only archive commands, parses ARC,* lines.

    Async status lines (e.g. [LINK], 'Time synchronized') are interleaved on the same console;
    every reader here dispatches strictly on the 'ARC,' prefix and ignores the rest.
    """

    def __init__(self, port, baud=DEFAULT_BAUD):
        if serial is None:
            raise RuntimeError("pyserial is not installed (pip install pyserial)")
        self.ser = serial.Serial()
        self.ser.port = port
        self.ser.baudrate = baud
        self.ser.timeout = 1.0
        self.ser.dtr = True  # CDC console writes only while DTR is asserted; does not reset
        self.ser.open()
        self.ser.dtr = True
        time.sleep(0.2)
        try:
            self.ser.reset_input_buffer()
        except Exception:
            pass

    def close(self):
        try:
            self.ser.close()
        except Exception:
            pass

    def _send(self, cmd):
        self.ser.reset_input_buffer()
        self.ser.write((cmd + "\r\n").encode())
        self.ser.flush()

    def _lines(self, end_predicate, overall_timeout, idle_timeout=None):
        """Yield decoded lines until end_predicate(fields) is True, an idle gap, or a timeout."""
        start = time.time()
        last = start
        while True:
            raw = self.ser.readline()
            now = time.time()
            if raw:
                last = now
                line = raw.decode("utf-8", "replace").strip()
                if not line:
                    continue
                yield line
                if line.startswith("ARC,"):
                    fields = line.split(",")
                    if end_predicate(fields):
                        return
            else:
                if idle_timeout and (now - last) >= idle_timeout:
                    return
            if (now - start) >= overall_timeout:
                return

    def arc_list(self):
        """Return list of dicts: {dev, key, level, keep, from_iso, to_iso}."""
        self._send("arc_list")
        chans = []

        def never(_):
            return False

        for line in self._lines(never, overall_timeout=6.0, idle_timeout=1.0):
            if not line.startswith("ARC,channel,"):
                continue
            # ARC,channel,<dev>,<key>,<level>,keep <n>,<from_iso>,<to_iso>
            f = line.split(",")
            if len(f) < 8:
                continue
            chans.append(
                {"dev": f[2], "key": f[3], "level": f[4],
                 "keep": f[5].replace("keep ", "").strip(),
                 "from_iso": f[6], "to_iso": f[7]}
            )
        return chans

    def arc_range(self, key, level, from_ts, to_ts, dev="*"):
        """Pull records for one channel/level in [from_ts, to_ts]. Yields parsed record tuples.

        Yields (ts, value, vmin, vmax, cnt, flag). For raw: vmin/vmax/cnt are None.
        Raises RuntimeError on an ARC,error response.
        """
        self._send(f"arc_range {key} {level} {int(from_ts)} {int(to_ts)} {dev}")

        def is_end(f):
            return f[1] in ("end", "error")

        for line in self._lines(is_end, overall_timeout=180.0):
            if not line.startswith("ARC,"):
                continue
            f = line.split(",")
            if f[1] == "error":
                raise RuntimeError(line)
            if f[1] == "end":
                return
            if f[1] == "raw" and len(f) >= 8:
                # ARC,raw,<dev>,<key>,<ts>,<when>,<value>,<flag>
                yield (int(f[4]), float(f[6]), None, None, None, f[7])
            elif f[1] in ("hour", "day") and len(f) >= 11:
                # ARC,<level>,<dev>,<key>,<ts>,<when>,<avg>,<min>,<max>,<count>,<flag>
                yield (int(f[4]), float(f[6]), float(f[7]), float(f[8]), int(f[9]), f[10])


# ── Local store ──────────────────────────────────────────────────────────────


def db_open(path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    con = sqlite3.connect(path)
    con.execute(
        """CREATE TABLE IF NOT EXISTS samples(
               dev TEXT, key TEXT, level TEXT, ts INTEGER,
               value REAL, vmin REAL, vmax REAL, cnt INTEGER, flag TEXT,
               PRIMARY KEY(dev, key, level, ts)
           )"""
    )
    con.execute("CREATE TABLE IF NOT EXISTS meta(k TEXT PRIMARY KEY, v TEXT)")
    con.commit()
    return con


def local_max_ts(con, dev, key, level):
    row = con.execute(
        "SELECT MAX(ts) FROM samples WHERE dev=? AND key=? AND level=?", (dev, key, level)
    ).fetchone()
    return row[0] if row and row[0] is not None else None


def get_meta(con, k):
    row = con.execute("SELECT v FROM meta WHERE k=?", (k,)).fetchone()
    return row[0] if row else None


def set_meta(con, k, v):
    con.execute("INSERT OR REPLACE INTO meta(k,v) VALUES (?,?)", (k, v))
    con.commit()


# ── Sync ──────────────────────────────────────────────────────────────────────


def sync_once(con, console, verbose=True):
    """Discover channels and back-fill every channel/level from the local high-water mark."""
    now = int(time.time())
    if now < 1_700_000_000:
        print("host clock not valid yet; skipping sync", file=sys.stderr)
        return 0
    chans = console.arc_list()
    if not chans:
        if verbose:
            print("arc_list returned no channels (LittleFS not mounted / device busy?)")
        return 0
    total_new = 0
    for ch in chans:
        dev, key, level = ch["dev"], ch["key"], ch["level"]
        hwm = local_max_ts(con, dev, key, level)
        from_ts = (hwm + 1) if hwm else 1
        if from_ts >= now:
            continue  # already current
        try:
            rows = list(console.arc_range(key, level, from_ts, now + 1, dev))
        except RuntimeError as exc:
            if verbose:
                print(f"  {dev} {key:<12} {level:<4}  {exc}")
            continue
        if rows:
            con.executemany(
                "INSERT OR IGNORE INTO samples(dev,key,level,ts,value,vmin,vmax,cnt,flag)"
                " VALUES (?,?,?,?,?,?,?,?,?)",
                [(dev, key, level, r[0], r[1], r[2], r[3], r[4], r[5]) for r in rows],
            )
            con.commit()
        total_new += len(rows)
        if verbose:
            span = ""
            if rows:
                span = f"  {iso(rows[0][0])} .. {iso(rows[-1][0])}"
            print(f"  {dev} {key:<12} {level:<4}  +{len(rows):<5} records{span}")
    con.execute(
        "INSERT OR REPLACE INTO meta(k,v) VALUES ('last_sync', ?)", (str(now),)
    )
    con.commit()
    if verbose:
        print(f"sync complete: +{total_new} new records at {iso(now)}")
    return total_new


# ── Reporting / plotting ───────────────────────────────────────────────────────


def iso(ts):
    return dt.datetime.fromtimestamp(ts).strftime("%Y-%m-%d %H:%M")


def cmd_stats(con):
    rows = con.execute(
        "SELECT dev,key,level,COUNT(*),MIN(ts),MAX(ts) FROM samples"
        " GROUP BY dev,key,level ORDER BY dev,key,level"
    ).fetchall()
    if not rows:
        print("local mirror is empty — run 'sync' first")
        return
    print(f"{'dev':<10} {'key':<14} {'level':<5} {'count':>7}  {'from':<16} {'to':<16}")
    for dev, key, level, n, mn, mx in rows:
        print(f"{dev:<10} {key:<14} {level:<5} {n:>7}  {iso(mn):<16} {iso(mx):<16}")
    last = con.execute("SELECT v FROM meta WHERE k='last_sync'").fetchone()
    if last:
        print(f"last sync: {iso(int(last[0]))}")


def cmd_plot(con, key, level, days, from_ts, to_ts, out):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    import matplotlib.dates as mdates

    now = int(time.time())
    if to_ts is None:
        to_ts = now
    if from_ts is None:
        from_ts = to_ts - int(days * 86400)
    rows = con.execute(
        "SELECT ts,value FROM samples WHERE key=? AND level=? AND ts BETWEEN ? AND ? ORDER BY ts",
        (key, level, from_ts, to_ts),
    ).fetchall()
    if not rows:
        print(f"no local data for key='{key}' level='{level}' in range — run 'sync' first")
        return
    xs = [dt.datetime.fromtimestamp(r[0]) for r in rows]
    ys = [r[1] for r in rows]
    fig, ax = plt.subplots(figsize=(12, 4.5))
    ax.plot(xs, ys, lw=1.0, color="#1f77b4")
    ax.set_title(f"{key} ({level}) — {len(rows)} points, {iso(from_ts)} .. {iso(to_ts)}")
    ax.set_ylabel(key)
    ax.grid(True, alpha=0.3)
    ax.xaxis.set_major_formatter(mdates.DateFormatter("%a %d.%m\n%H:%M"))
    fig.autofmt_xdate()
    fig.tight_layout()
    fig.savefig(out, dpi=110)
    print(f"wrote {out}  ({len(rows)} points)")


# ── CLI ────────────────────────────────────────────────────────────────────────


def open_console(args, con):
    """Select, open and VERIFY the one bound SenseCAP; never fall back to a foreign device.

    Binding rule: the mirror DB is tied to exactly one physical board by its USB serial. The first
    successful run records the serial (+ the archive DevAddr) in meta. Every later run requires that
    exact serial to be present, else it refuses — so another SenseCAP plugged in to flash, or a
    Pico used for development, is never dumped into this mirror.
    """
    cands = list_candidates()
    if not cands:
        print("no SenseCAP RP2040 (VID:PID 2886:0050) present", file=sys.stderr)
        return None

    bound = args.serial or get_meta(con, "bound_serial")
    if bound:
        match = [c for c in cands if c[1] == bound]
        if not match:
            present = ", ".join(f"{d}:{s or '?'}" for d, s in cands)
            print(f"bound SenseCAP serial {bound} not connected (present: {present}); "
                  f"refusing to use another device", file=sys.stderr)
            return None
        device, serial = match[0]
    else:
        if len(cands) > 1:
            present = ", ".join(f"{d}:{s or '?'}" for d, s in cands)
            print(f"multiple SenseCAP devices present ({present}); pin one with "
                  f"--serial <iSerial>", file=sys.stderr)
            return None
        device, serial = cands[0]

    if args.port:  # advanced override of the device path; serial still governs the binding
        device = args.port

    try:
        console = Console(device, args.baud)
    except Exception as exc:
        print(f"cannot open {device}: {exc}", file=sys.stderr)
        return None

    # Semantic verification: it must actually speak the SenseCAP ARC protocol, and (once bound)
    # carry the expected archive DevAddr — guards against a dev Pico sharing the VID, or a unit
    # that was re-carded to a different sensor.
    chans = console.arc_list()
    if not chans:
        print(f"{device} (serial {serial}) did not answer as a SenseCAP archive console; refusing",
              file=sys.stderr)
        console.close()
        return None
    devaddrs = sorted({c["dev"] for c in chans})
    bound_dev = get_meta(con, "bound_devaddr")
    if bound_dev and bound_dev not in devaddrs:
        print(f"serial {serial} archive DevAddr {devaddrs} != bound {bound_dev}; "
              f"refusing (wrong SD card / sensor?)", file=sys.stderr)
        console.close()
        return None

    if not get_meta(con, "bound_serial"):
        set_meta(con, "bound_serial", serial or "")
        set_meta(con, "bound_devaddr", devaddrs[0] if devaddrs else "")
        print(f"bound mirror to SenseCAP serial {serial}, DevAddr {devaddrs}")
    else:
        print(f"using bound SenseCAP serial {serial} ({device}), DevAddr {devaddrs}")
    return console


def main():
    ap = argparse.ArgumentParser(description="SenseCAP on-device archive -> local SQLite mirror")
    ap.add_argument("mode", choices=["sync", "daemon", "plot", "list", "stats", "devices"])
    ap.add_argument("--db", default=DEFAULT_DB)
    ap.add_argument("--serial", default=None,
                    help="bind to this SenseCAP USB serial (required when several are plugged in)")
    ap.add_argument("--port", default=None, help="override device path (advanced; serial still binds)")
    ap.add_argument("--baud", type=int, default=DEFAULT_BAUD)
    ap.add_argument("--interval", type=float, default=120.0, help="daemon sync period (s)")
    ap.add_argument("--key", default="depth")
    ap.add_argument("--level", default="raw", choices=LEVELS)
    ap.add_argument("--days", type=float, default=3.0)
    ap.add_argument("--from", dest="from_ts", type=int, default=None, help="epoch from")
    ap.add_argument("--to", dest="to_ts", type=int, default=None, help="epoch to")
    ap.add_argument("--out", default=None, help="plot output PNG path")
    args = ap.parse_args()

    if args.mode == "devices":
        cands = list_candidates()
        if not cands:
            print("no SenseCAP RP2040 (VID:PID 2886:0050) present")
        for d, s in cands:
            print(f"{d}  serial={s or '?'}")
        return

    con = db_open(args.db)

    if args.mode == "stats":
        cmd_stats(con)
        return

    if args.mode == "plot":
        out = args.out or os.path.join(os.path.dirname(args.db), f"{args.key}_{args.level}.png")
        cmd_plot(con, args.key, args.level, args.days, args.from_ts, args.to_ts, out)
        return

    console = open_console(args, con)
    if not console:
        sys.exit(1)
    try:
        if args.mode == "list":
            for ch in console.arc_list():
                print(f"{ch['dev']}  {ch['key']:<14} {ch['level']:<5} keep {ch['keep']:<6}"
                      f"  {ch['from_iso']} .. {ch['to_iso']}")
        elif args.mode == "sync":
            sync_once(con, console)
        elif args.mode == "daemon":
            print(f"daemon: syncing every {args.interval:.0f}s (Ctrl-C to stop); db={args.db}")
            while True:
                try:
                    sync_once(con, console, verbose=True)
                except Exception as exc:
                    print(f"sync error: {exc}", file=sys.stderr)
                time.sleep(args.interval)
    finally:
        console.close()


if __name__ == "__main__":
    main()
