#!/usr/bin/env python3
"""Headless Raspberry Pi FreeRTOS lab monitor (Python 3; pyserial for live input).

Live: python rpi_latency_monitor_v2.py --port COM5 --csv latency.csv
Offline: python rpi_latency_monitor_v2.py --input serial.log
UART: 115200 8N1. No hardware/software flow control.
"""
from __future__ import annotations

import argparse
import csv
import sys
from collections import deque
import os
from pathlib import Path

WINDOW = 256
PINS = (17, 27)
BUCKET_LABELS = ("<=25", "25-50", "50-100", "100-250", "250-500", "500-1000", "1000-2000", ">2000")
BAR_WIDTH = 16
BOUNDS = (25, 50, 100, 250, 500, 1000, 2000)
MASK32 = (1 << 32) - 1
DEFAULT_NAMES = {1: "HARE", 2: "TURTLE", 3: "TIMER", 4: "LOG",
                 5: "BTN_H", 6: "BTN_L", 7: "IDLE"}


def summarize(samples):
    """Samples are (sequence, latency_us, interrupted_task_id)."""
    if not samples:
        return None
    n = len(samples)
    values = sorted(s[1] for s in samples)
    bins = [0] * 8
    for value in values:
        index = 0
        while index < len(BOUNDS) and value > BOUNDS[index]:
            index += 1
        bins[index] += 1
    maximum = values[-1]
    max_src = next(s[2] for s in reversed(samples) if s[1] == maximum)
    return dict(n=n, minimum=values[0], maximum=maximum,
                average=sum(values) // n,
                p50=values[(50*n + 99)//100 - 1],
                p95=values[(95*n + 99)//100 - 1],
                p99=values[(99*n + 99)//100 - 1],
                last=samples[-1][1], last_src=samples[-1][2],
                max_src=max_src, histogram=bins)


def enable_dashboard(out):
    """Enable ANSI cursor control if supported; redirected output stays plain."""
    if not out.isatty():
        return False
    if os.name != "nt":
        return os.environ.get("TERM", "") != "dumb"
    try:
        import ctypes
        from ctypes import wintypes
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.GetStdHandle.argtypes = [wintypes.DWORD]
        kernel32.GetStdHandle.restype = wintypes.HANDLE
        kernel32.GetConsoleMode.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
        kernel32.SetConsoleMode.argtypes = [wintypes.HANDLE, wintypes.DWORD]
        handle = kernel32.GetStdHandle(-11 & 0xffffffff)
        mode = wintypes.DWORD()
        return bool(kernel32.GetConsoleMode(handle, ctypes.byref(mode))
                    and kernel32.SetConsoleMode(handle, mode.value | 4))
    except (OSError, AttributeError):
        return False


def bar(count, total):
    """ASCII, per-pin normalization. Nonzero buckets have at least one cell."""
    width = min(BAR_WIDTH, max(1, (count * BAR_WIDTH + total // 2) // total)) if count and total else 0
    percentage = 100.0 * count / total if total else 0.0
    return f"{'#' * width:<{BAR_WIDTH}} {count:3d} {percentage:5.1f}%"


class Monitor:
    def __init__(self, writer=None, out=None, dashboard=False):
        self.writer = writer
        self.out = out or sys.stdout
        self.dashboard = dashboard
        self.epoch = 0
        self.names = DEFAULT_NAMES.copy()
        self.in_tasks = False
        self.in_trace = False
        self.malformed = 0
        self.reset()

    def reset(self):
        self.epoch += 1
        self.samples = {p: deque(maxlen=WINDOW) for p in PINS}
        self.last_seq = {p: None for p in PINS}
        self.gaps = {p: 0 for p in PINS}
        self.fw_drops = {p: 0 for p in PINS}
        self.buttons = {}
        self.status = None

    def emit(self, text):
        print(text, file=self.out, flush=True)

    def source(self, ident):
        return f"{ident}({self.names.get(ident, 'unknown')})"

    def render(self):
        if self.status is None:
            return
        tick, cpu, hare, turtle = self.status
        cpu_label = f"{cpu}%" if 0 <= cpu <= 100 else (
            "N/A (warming up or invalid window)" if cpu == MASK32
            else f"N/A (invalid firmware value: {cpu})")
        lines = [
            "FreeRTOS | Pi 2B | UART performance monitor v2",
            f"Tick: {tick:>10d} | CPU: {cpu_label} | HARE: {hare}% TURTLE: {turtle}%",
            "-" * 76,
        ]
        summaries = {pin: summarize(self.samples[pin]) for pin in PINS}
        for pin in PINS:
            label = "HIGH" if pin == 17 else "LOW"
            summary = summaries[pin]
            if pin in self.buttons:
                level, raw, ok, run, last, source = self.buttons[pin]
                lines.append(f"GPIO{pin} [{label}] L={level} raw={raw} ok={ok} run={run}")
                lines.append(f"  Latest firmware: {last} us | src={self.source(source)}")
                seq = self.last_seq[pin]
                pending = ((run - seq) & MASK32) if seq is not None else run
                if 0 < pending < (1 << 31):
                    lines.append(f"  {pending} newer sample(s) not yet received at status snapshot")
            if summary is None:
                lines.append(f"GPIO{pin}: N=0 (waiting for samples)")
            else:
                s = summary
                lines.append(f"  N={s['n']} | Min={s['minimum']} Max={s['maximum']} "
                             f"Avg={s['average']} us")
                lines.append(f"  P50={s['p50']} P95={s['p95']} P99={s['p99']} us"
                             f" | MaxSrc={self.source(s['max_src'])}")
            lines.append(f"  FirmwareDrops={self.fw_drops[pin]} SequenceGaps={self.gaps[pin]} (may overlap)")
        lines += ["-" * 76,
                  "Latency histogram (us) | bars scaled to each GPIO's captured window",
                  f"{'Bucket':<12} {'GPIO17 HIGH':<29} {'GPIO27 LOW':<29}"]
        for index, label in enumerate(BUCKET_LABELS):
            cols = []
            for pin in PINS:
                data = summaries[pin]
                cols.append(bar(data["histogram"][index], data["n"]) if data else "-" * 27)
            lines.append(f"{label:<12} {cols[0]:<29} {cols[1]:<29}".rstrip())
        if self.malformed:
            lines.append(f"Malformed records: {self.malformed}")
        lines.append("Ctrl+C to stop. CSV retains raw received samples when enabled.")
        frame = "\n".join(lines)
        # Build the frame first and send one terminal write per refresh.
        self.emit(("\x1b[2J\x1b[H" if self.dashboard else "\n") + frame)

    def feed(self, line):
        line = line.strip()
        if not line:
            return
        if line == "TASKS_BEGIN":
            self.in_tasks = True
            self.emit("\nTask snapshot (on request):")
            return
        if line == "TASKS_END":
            self.in_tasks = False
            return
        if self.in_tasks:
            self.emit(line)
            f = line.split()
            if len(f) >= 5:
                try:
                    self.names[int(f[-1])] = f[0]
                except ValueError:
                    pass
            return
        fields = line.split(",")
        kind = fields[0]
        try:
            if kind in ("BOOT", "READY", "REPLAY"):
                if kind != "REPLAY":
                    self.names = DEFAULT_NAMES.copy()
                self.reset()
                self.emit(line)
            elif kind == "LAT":
                pin, seq, us, src = map(int, fields[1:])
                if pin not in PINS or not all(0 <= x <= MASK32 for x in (seq, us, src)):
                    raise ValueError("out of range")
                previous = self.last_seq[pin]
                if previous is not None:
                    delta = (seq - previous) & MASK32
                    if delta == 0:
                        return
                    if delta > (1 << 31):
                        raise ValueError("out-of-order sample")
                    if delta > 1:
                        self.gaps[pin] += delta - 1
                self.last_seq[pin] = seq
                self.samples[pin].append((seq, us, src))
                # A lost packet must not keep older samples outside the
                # firmware's last 256 sequence numbers in the percentile window.
                while self.samples[pin] and ((seq - self.samples[pin][0][0]) & MASK32) >= WINDOW:
                    self.samples[pin].popleft()
                if self.writer:
                    self.writer.writerow([self.epoch, pin, seq, us, src])
            elif kind == "DROP":
                pin, lost = map(int, fields[1:])
                if pin not in PINS or lost < 0:
                    raise ValueError("bad DROP")
                self.fw_drops[pin] += lost
            elif kind == "BUTTON":
                pin, level, raw, ok, run, last, src = map(int, fields[1:])
                if pin not in PINS:
                    raise ValueError("bad pin")
                self.buttons[pin] = (level, raw, ok, run, last, src)
            elif kind == "STATUS":
                tick, cpu, hare, turtle = map(int, fields[1:])
                self.status = tick, cpu, hare, turtle
                self.render()
            elif kind == "TRACE_BEGIN":
                self.in_trace = True
                self.emit(f"\nBoot trace ({fields[1]} samples):")
            elif kind == "TRACE":
                us, ident = map(int, fields[1:])
                self.emit(f"  {us:8d} us -> {self.source(ident)}")
            elif kind == "TRACE_END":
                self.in_trace = False
            else:
                self.emit(line)
        except (ValueError, KeyError, IndexError):
            self.malformed += 1


def run_live(args, monitor, csv_file):
    try:
        import serial
    except ImportError:
        raise SystemExit("Live mode requires pyserial: python -m pip install pyserial")
    with serial.Serial(args.port, 115200, bytesize=8, parity="N", stopbits=1,
                       timeout=0.25, write_timeout=2, xonxoff=False,
                       rtscts=False, dsrdtr=False) as port:
        # Replay the firmware's current window on connect. Task scan and
        # boot-trace dump are explicit options because they perturb the lab.
        commands = b"r" + (b"t" if args.tasks else b"") + (b"b" if args.trace else b"")
        port.write(commands)
        pending = bytearray()
        discard_until_newline = False
        while True:
            chunk = port.read(min(4096, port.in_waiting or 1))
            if not chunk:
                continue
            if discard_until_newline:
                _, sep, chunk = chunk.partition(b"\n")
                if not sep:
                    continue
                discard_until_newline = False
            pending.extend(chunk)
            while b"\n" in pending:
                line, _, rest = pending.partition(b"\n")
                pending = bytearray(rest)
                if len(line) > 4096:
                    monitor.malformed += 1
                else:
                    monitor.feed(line.decode("ascii", errors="replace"))
                    if line.startswith(b"READY,"):
                        # Commands sent before firmware UART init can be lost.
                        port.write(commands)
            if len(pending) > 4096:
                pending.clear()
                monitor.malformed += 1
                discard_until_newline = True
            if csv_file:
                csv_file.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--port", help="serial port, e.g. COM5 or /dev/ttyUSB0")
    source.add_argument("--input", type=Path, help="parse a saved text serial log")
    parser.add_argument("--csv", type=Path, help="new sample CSV; never overwrite an existing file")
    parser.add_argument("--scroll", action="store_true", help="append snapshots instead of refreshing one terminal screen")
    parser.add_argument("--tasks", action="store_true", help="request one kernel task/stack snapshot")
    parser.add_argument("--trace", action="store_true", help="request the saved boot scheduling trace")
    args = parser.parse_args()
    csv_file = None
    try:
        writer = None
        if args.csv:
            csv_file = args.csv.open("x", newline="", encoding="utf-8")
            writer = csv.writer(csv_file)
            writer.writerow(["capture_epoch", "gpio", "sequence", "latency_us", "interrupted_task_id"])
        dashboard = bool(args.port and not (args.scroll or args.tasks or args.trace) and enable_dashboard(sys.stdout))
        monitor = Monitor(writer, dashboard=dashboard)
        if args.input:
            with args.input.open(encoding="utf-8", errors="replace") as source_file:
                for line in source_file:
                    monitor.feed(line)
            monitor.render()
        else:
            run_live(args, monitor, csv_file)
    except KeyboardInterrupt:
        print("\nStopped.")
    except (OSError, ValueError) as exc:
        parser.exit(1, f"Error: {exc}\n")
    finally:
        if csv_file:
            csv_file.close()


if __name__ == "__main__":
    main()
