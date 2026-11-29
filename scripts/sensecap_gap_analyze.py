#!/usr/bin/env python3
"""
Reception gap analysis for logs written by sensecap_serial_logger.py.

For one sensor (DevAddr) it reconstructs, per frame counter (FCnt), how the frame reached this
display: directly from the sensor, as P2P retransmit of another node (forwarded or discarded as
duplicate), both, or not at all. For every missing FCnt it lists what the radio saw around the
expected arrival time, and it cross-checks the RP2040 archive (ESTIMATED buckets without a
missing frame point to a software fault, not to radio loss).

    python3 scripts/sensecap_gap_analyze.py                      # all logs in ~/sensecap_logs
    python3 scripts/sensecap_gap_analyze.py --since "2026-11-29 23:00" --until "2026-11-30 07:00"

Sources: ESP32 log (SX1262 IRQ lines, received packets with RSSI/SNR, P2P frames incl.
duplicates, own TX, SNTP, time broadcasts, watchdogs, [RF] 30 s lines with noise / health) and
RP2040 log ("Frame Header" per forwarded frame, archive Hold / Gap lines).
"""

import argparse
import glob
import os
import re
import statistics
import sys
from collections import Counter, defaultdict
from datetime import datetime, timedelta

TS_FMT = "%Y-%m-%d %H:%M:%S.%f"

RE_PKT = re.compile(r"LoRa Packet Received! Size: (\d+) bytes \| RSSI: (-?\d+) dBm \| SNR: (-?\d+) dB")
RE_P2P = re.compile(r"P2P RETRANSMIT frame received for DevAddr: 0x([0-9A-Fa-f]+) \(FCnt: (\d+), TTL: (\d+)"
                    r"(?:, Size: \d+, remote UTC (\d+), offset (-?\d+) s)?")
RE_DUP = re.compile(r"Duplicate P2P RETRANSMIT telemetry frame discarded \(DevAddr: 0x([0-9A-Fa-f]+), FCnt: (\d+)\)")
RE_MATCH = re.compile(r"MATCH FOUND: Device")
RE_UNKNOWN = re.compile(r"Ignored (?:P2P RETRANSMIT|frame) from unknown DevAddr: 0x([0-9A-Fa-f]+)")
RE_IRQ = re.compile(r"RAW SX1262 IRQ: 0x([0-9A-Fa-f]{4})")
RE_TX = re.compile(r"Transmitting Frame from TX Queue! Type: (\d+), DevAddr: 0x([0-9A-Fa-f]+)")
RE_TXDROP = re.compile(r"\[RF\] TX type (\d+) dropped")
RE_WD = re.compile(r"(TX|RX) watchdog")
RE_NTP = re.compile(r"NTP Time Sync SUCCESS")
RE_TBC = re.compile(r"Enqueued Standalone P2P Time Broadcast")
RE_INIT = re.compile(r"Initializing SX1262")
RE_RF = re.compile(r"\[RF\] 30s: .*noise (-?\d+)/(-?\d+)/(-?\d+) dBm \(floor (-?\d+)\)"
                   r"(?:.*errors 0x([0-9A-Fa-f]{4}), mode (\d+))?")
RE_EP = re.compile(r"\[RF\] noise episode (start|end)(.*)")

RE_FH = re.compile(r"Frame Header -> DevAddr: 0x([0-9A-Fa-f]+) \| FCnt: (\d+) \| FPort: (\d+) \| "
                   r"RSSI: (-?\d+) dBm \| SNR: (-?\d+) dB")
RE_HOLD = re.compile(r"Hold value for (\S+) at ts=(\d+) \(val=([-\d.]+), mode=(\w+)")
RE_GAP = re.compile(r"Gap for (\S+) at ts=(\d+)")

IRQ_BITS = {0x0001: "txdone", 0x0002: "rxdone", 0x0004: "preamble", 0x0010: "hdr_ok",
            0x0020: "hdr_err", 0x0040: "crc_err", 0x0200: "timeout"}


def parse_ts(line):
    try:
        return datetime.strptime(line[:23], TS_FMT)
    except ValueError:
        return None


def read_lines(pattern, since, until):
    for path in sorted(glob.glob(pattern)):
        with open(path, encoding="utf-8", errors="replace") as fh:
            for line in fh:
                ts = parse_ts(line)
                if ts is None or (since and ts < since) or (until and ts > until):
                    continue
                yield ts, line[24:].rstrip("\n")


class Frame:
    def __init__(self, fcnt):
        self.fcnt = fcnt
        self.t_first = None
        self.direct = None      # (ts, rssi, snr)
        self.p2p = []           # [(ts, rssi, snr, kind)] kind = forwarded | duplicate
        self.offset = None      # clock offset sender - receiver of the forwarded P2P frame

    def seen(self, ts):
        if self.t_first is None or ts < self.t_first:
            self.t_first = ts


def fmt(ts):
    return ts.strftime("%H:%M:%S") if ts else "--"


def analyze(args):
    since = datetime.strptime(args.since, "%Y-%m-%d %H:%M") if args.since else None
    until = datetime.strptime(args.until, "%Y-%m-%d %H:%M") if args.until else None
    dev = args.dev.upper().replace("0X", "")

    frames = {}
    irqs = []            # (ts, bits)
    txs = []             # (ts, type)
    events = []          # (ts, text) for the context listing
    rf = []              # (ts, min, avg, max, floor, errors, mode)
    unknown = Counter()
    last_pkt = None      # (ts, rssi, snr) of the latest "LoRa Packet Received"
    direct_pending = []  # direct packets waiting for their FCnt from the RP2040 log

    def frame(fcnt):
        if fcnt not in frames:
            frames[fcnt] = Frame(fcnt)
        return frames[fcnt]

    for ts, text in read_lines(os.path.join(args.logdir, "esp32_*.log"), since, until):
        m = RE_IRQ.search(text)
        if m:
            irqs.append((ts, int(m.group(1), 16)))
            continue
        m = RE_PKT.search(text)
        if m:
            last_pkt = (ts, int(m.group(2)), int(m.group(3)))
            continue
        m = RE_P2P.search(text)
        if m and m.group(1).upper().endswith(dev):
            f = frame(int(m.group(2)))
            rssi, snr = (last_pkt[1], last_pkt[2]) if last_pkt else (None, None)
            f.p2p.append((ts, rssi, snr, "forwarded"))
            f.seen(ts)
            if m.group(5) is not None and m.group(4) != "0":
                f.offset = int(m.group(5))
            continue
        m = RE_DUP.search(text)
        if m and m.group(1).upper().endswith(dev):
            f = frame(int(m.group(2)))
            rssi, snr = (last_pkt[1], last_pkt[2]) if last_pkt else (None, None)
            f.p2p.append((ts, rssi, snr, "duplicate"))
            f.seen(ts)
            continue
        if RE_MATCH.search(text) and last_pkt:
            direct_pending.append(last_pkt)
            continue
        m = RE_UNKNOWN.search(text)
        if m:
            unknown[m.group(1).upper()] += 1
            events.append((ts, f"foreign frame 0x{m.group(1).upper()}"))
            continue
        m = RE_TX.search(text)
        if m:
            txs.append((ts, int(m.group(1))))
            continue
        m = RE_RF.search(text)
        if m:
            rf.append((ts, int(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4)),
                       m.group(5), m.group(6)))
            continue
        for rx, label in ((RE_WD, None), (RE_NTP, "SNTP sync"), (RE_TBC, "time broadcast enqueued"),
                          (RE_INIT, "radio init (boot / config reload)"), (RE_TXDROP, None), (RE_EP, None)):
            m = rx.search(text)
            if m:
                events.append((ts, label or text.split(": ", 1)[-1][:120]))
                break

    # Direct frames: FCnt from the RP2040 "Frame Header" with the same RSSI / SNR (+-3 s)
    fh_lines = []
    holds = []
    for ts, text in read_lines(os.path.join(args.logdir, "rp2040_*.log"), since, until):
        m = RE_FH.search(text)
        if m and m.group(1).upper().endswith(dev):
            fh_lines.append((ts, int(m.group(2)), int(m.group(4)), int(m.group(5))))
            continue
        m = RE_HOLD.search(text)
        if m:
            holds.append((ts, m.group(1), int(m.group(2)), m.group(4)))
            continue
        m = RE_GAP.search(text)
        if m:
            holds.append((ts, m.group(1), int(m.group(2)), "GAP"))
    used = set()
    for pts, prssi, psnr in direct_pending:
        best = None
        for i, (fts, fcnt, frssi, fsnr) in enumerate(fh_lines):
            if i in used or frssi != prssi or fsnr != psnr:
                continue
            dt = abs((fts - pts).total_seconds())
            if dt <= 3 and (best is None or dt < best[0]):
                best = (dt, i, fcnt)
        if best:
            used.add(best[1])
            f = frame(best[2])
            f.direct = (pts, prssi, psnr)
            f.seen(pts)

    report(args, dev, frames, irqs, txs, events, rf, unknown, holds, fh_lines)


def report(args, dev, frames, irqs, txs, events, rf, unknown, holds, fh_lines):
    out = []
    p = out.append
    if not frames:
        print("No frames of 0x%s found in the selected logs." % dev)
        return
    fmin, fmax = min(frames), max(frames)
    t0 = frames[fmin].t_first
    t1 = frames[fmax].t_first
    span_h = max((t1 - t0).total_seconds() / 3600.0, 1e-9)
    p(f"Device 0x{dev}: FCnt {fmin}..{fmax}, {t0:%Y-%m-%d %H:%M} .. {t1:%Y-%m-%d %H:%M} ({span_h:.1f} h)")

    direct = [f for f in frames.values() if f.direct]
    via_p2p = [f for f in frames.values() if f.p2p]
    both = [f for f in frames.values() if f.direct and f.p2p]
    only_p2p = [f for f in frames.values() if f.p2p and not f.direct]
    only_direct = [f for f in frames.values() if f.direct and not f.p2p]
    expected = fmax - fmin + 1
    missing = [n for n in range(fmin, fmax + 1) if n not in frames]
    p(f"Expected frames {expected}, received {len(frames)} ({100.0 * len(frames) / expected:.1f} %), "
      f"missing {len(missing)}")
    p(f"  direct {len(direct)}, via P2P {len(via_p2p)}, both {len(both)}, only direct {len(only_direct)}, "
      f"only P2P {len(only_p2p)}")

    def stats(vals):
        vals = [v for v in vals if v is not None]
        if not vals:
            return "--"
        return f"min {min(vals)}, median {statistics.median(vals):.0f}, max {max(vals)}"
    p(f"  direct RSSI {stats([f.direct[1] for f in direct])} dBm | SNR {stats([f.direct[2] for f in direct])} dB")
    p2p_rx = [x for f in via_p2p for x in f.p2p]
    p(f"  P2P    RSSI {stats([x[1] for x in p2p_rx])} dBm | SNR {stats([x[2] for x in p2p_rx])} dB")
    offsets = [f.offset for f in frames.values() if f.offset is not None]
    if offsets:
        p(f"  clock offset sender - this node: {stats(offsets)} s")

    # Sensor period from the received frames
    pairs = sorted((f.fcnt, f.direct[0] if f.direct else f.t_first) for f in frames.values())
    deltas = [(b[1] - a[1]).total_seconds() / (b[0] - a[0]) for a, b in zip(pairs, pairs[1:]) if b[0] > a[0]]
    period = statistics.median(deltas) if deltas else args.interval
    p(f"  sensor period (median) {period:.1f} s")

    # Own transmissions that started while a reception was in progress
    aborted = 0
    for ts, ttype in txs:
        recent = [(t, b) for t, b in irqs if timedelta(0) <= ts - t <= timedelta(seconds=1.0)]
        started = any(b & 0x0014 for _, b in recent)
        finished = any(b & 0x0062 for _, b in recent)
        if started and not finished:
            aborted += 1
    p(f"Own TX: {len(txs)} ({dict(Counter(t for _, t in txs))}), of which {aborted} started during a reception")
    if unknown:
        p(f"Foreign LoRa frames on the channel: {dict(unknown)}")

    # Missing frames, grouped into outages
    p("")
    p("Missing frames (expected arrival interpolated from the neighbours):")
    known = sorted((f.fcnt, f.direct[0] if f.direct else f.t_first) for f in frames.values())
    outages = []
    for n in missing:
        prev = max((k for k in known if k[0] < n), default=None)
        nxt = min((k for k in known if k[0] > n), default=None)
        if prev and nxt:
            te = prev[1] + (nxt[1] - prev[1]) * ((n - prev[0]) / (nxt[0] - prev[0]))
        elif prev:
            te = prev[1] + timedelta(seconds=period * (n - prev[0]))
        else:
            te = nxt[1] - timedelta(seconds=period * (nxt[0] - n))
        if outages and n == outages[-1][-1][0] + 1:
            outages[-1].append((n, te))
        else:
            outages.append([(n, te)])
    minute_hist = Counter()
    for out_ in outages:
        first, last = out_[0], out_[-1]
        p(f"  FCnt {first[0]}..{last[0]} ({len(out_)} frame(s), ~{len(out_) * period / 60:.0f} min) "
          f"expected {first[1]:%Y-%m-%d %H:%M:%S} .. {fmt(last[1])}")
        for n, te in out_:
            minute_hist[te.minute] += 1
            lo, hi = te - timedelta(seconds=args.window), te + timedelta(seconds=args.window + 4)
            win_irq = Counter()
            for t, b in irqs:
                if lo <= t <= hi:
                    for bit, name in IRQ_BITS.items():
                        if b & bit:
                            win_irq[name] += 1
            win_tx = [fmt(t) for t, _ in txs if lo <= t <= hi]
            win_rf = [r for r in rf if te - timedelta(seconds=30) <= r[0] <= te + timedelta(seconds=30)]
            noise = ", ".join(f"{r[1]}/{r[2]}/{r[3]} (floor {r[4]}"
                              + (f", err 0x{r[5]}, mode {r[6]}" if r[5] else "") + ")" for r in win_rf) or "--"
            p(f"    FCnt {n} ~{fmt(te)}: irq {dict(win_irq) or 'none'} | own tx {win_tx or 'none'} | noise {noise}")
        ctx_lo = first[1] - timedelta(minutes=args.context)
        ctx_hi = last[1] + timedelta(minutes=args.context)
        ctx = [(t, e) for t, e in events if ctx_lo <= t <= ctx_hi]
        for t, e in ctx[:12]:
            p(f"      {t:%H:%M:%S} {e}")
        prev_frames = [f for f in sorted(frames.values(), key=lambda x: x.fcnt) if f.fcnt < first[0]][-3:]
        for f in prev_frames:
            d = f"direct {f.direct[1]}/{f.direct[2]}" if f.direct else "direct --"
            q = ", ".join(f"p2p {x[3][:3]} {x[1]}/{x[2]}" for x in f.p2p) or "p2p --"
            p(f"      before: FCnt {f.fcnt} {fmt(f.t_first)} {d} | {q}")

    if minute_hist:
        p("")
        p("Missing frames by minute of the hour (10 min bins): " +
          ", ".join(f"{m:02d}-{m + 9:02d}: {sum(v for k, v in minute_hist.items() if m <= k <= m + 9)}"
                    for m in range(0, 60, 10)))

    # Radio silence: no IRQ event at all for longer than two periods
    p("")
    p(f"Radio silence (no SX1262 IRQ for > {2 * period:.0f} s):")
    silent = 0
    for (a, _), (b, _) in zip(irqs, irqs[1:]):
        if (b - a).total_seconds() > 2 * period:
            silent += 1
            p(f"  {a:%Y-%m-%d %H:%M:%S} .. {fmt(b)} ({(b - a).total_seconds() / 60:.1f} min)")
    if not silent:
        p("  none")

    # Archive cross-check
    p("")
    p("Archive (RP2040) substitute values / gaps:")
    fh_times = [t for t, *_ in fh_lines]
    bad = 0
    shown = 0
    for t, chan, bucket_ts, mode in holds:
        if mode not in ("ESTIMATED", "GAP") or not chan.endswith(".depth"):
            continue
        b0 = datetime.fromtimestamp(bucket_ts)
        b1 = b0 + timedelta(seconds=300)
        got = [x for x in fh_times if b0 <= x < b1]
        tag = "FRAME RECEIVED IN BUCKET -> archive fault" if got else "no frame"
        if got:
            bad += 1
        if shown < 60:
            p(f"  {b0:%Y-%m-%d %H:%M} {mode:9s} {tag}")
            shown += 1
    if shown == 0:
        p("  none")
    elif bad == 0:
        p("  every substitute matches a bucket without a received frame (radio loss, not archive)")

    print("\n".join(out))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--logdir", default=os.path.expanduser("~/sensecap_logs"))
    ap.add_argument("--dev", default="05975DC9", help="sensor DevAddr (hex)")
    ap.add_argument("--since", help="'YYYY-MM-DD HH:MM' (local)")
    ap.add_argument("--until", help="'YYYY-MM-DD HH:MM' (local)")
    ap.add_argument("--interval", type=float, default=300.0, help="nominal sensor period in s")
    ap.add_argument("--window", type=float, default=15.0, help="+- seconds around an expected arrival")
    ap.add_argument("--context", type=float, default=3.0, help="minutes of events listed around an outage")
    analyze(ap.parse_args())
    return 0


if __name__ == "__main__":
    sys.exit(main())
