#!/usr/bin/env python3
"""Show what congestion control did to a TCP connection over time.

Reads one or more recordings, prints one line of totals for each connection
and, with -o, draws cwnd, ssthresh and the round trip time as an SVG with one
column per recording. A recording is either

  - the CSV file written by --netdev user,tcp-trace=FILE, or
  - samples of Linux's own TCP, taken with ss, each one after its time in ms:

      while sleep 0.05; do date +@%s%3N; ss -tinH sport = :7000; done > FILE

ss samples miss what happens between two of them, so the totals of the two
kinds are comparable, their number of events is not.
"""
import argparse
import csv
import re
import sys
from dataclasses import dataclass, field
from html import escape

# ss prints this value of ssthresh, or nothing, until something has been lost
NO_THRESHOLD = 0x7FFFFFFF

SURFACE, INK, INK_2, GRID = "#ffffff", "#191919", "#666666", "#e4e4e4"
BLUE, ORANGE = "#257de0", "#f47230"
COL_W, ROW_H, LEFT, TOP, GAP_X, GAP_Y = 380, 170, 64, 74, 24, 46


@dataclass
class Connection:
    name: str
    # (ms, acked bytes, cwnd bytes, ssthresh bytes or None, RTT in ms)
    points: list = field(default_factory=list)
    recoveries: int = 0
    timeouts: list = field(default_factory=list)
    retransmitted: str = "-"

    def seconds(self):
        return (self.points[-1][0] - self.points[0][0]) / 1000

    def acked(self):
        return self.points[-1][1]


def read_trace(lines):
    conns = {}
    for row in csv.DictReader(lines):
        c = conns.setdefault(row["connection"], Connection(row["connection"]))
        ssthresh = int(row["ssthresh"])
        ms = int(row["ms"])
        c.points.append((ms, int(row["acked"]), int(row["cwnd"]),
                         ssthresh if ssthresh < NO_THRESHOLD else None, float(row["srtt_ms"])))
        c.recoveries += row["event"] == "recovery"
        if row["event"] == "timeout":
            c.timeouts.append((ms, int(row["cwnd"])))
    return conns


def read_ss(lines):
    conns, ms, name = {}, None, None
    for line in lines:
        if line.startswith("@"):
            ms = int(line[1:])
        elif not line[0].isspace():
            local, peer = line.split()[3:5]
            name = f"{local}-{peer}"
        elif ms is not None and name:
            values = dict(re.findall(r"(\w+):([\d.]+)", line))
            if "mss" not in values or "cwnd" not in values:
                continue
            mss = int(values["mss"])
            ssthresh = int(values.get("ssthresh", NO_THRESHOLD))
            c = conns.setdefault(name, Connection(name))
            c.points.append((ms, int(values.get("bytes_acked", 0)), int(values["cwnd"]) * mss,
                             ssthresh * mss if ssthresh < NO_THRESHOLD else None,
                             float(values.get("rtt", 0))))
            total = re.search(r"retrans:\d+/(\d+)", line)
            c.retransmitted = total.group(1) if total else "0"
    return conns


def read_recording(path):
    with open(path, encoding="ascii", errors="replace") as f:
        lines = [line for line in f if line.strip()]
    if not lines:
        sys.exit(f"{path}: empty recording")
    return read_ss(lines) if lines[0].startswith("@") else read_trace(lines)


def mean_cwnd(c):
    """Average over time, not over samples: a trace has more of them when more is acknowledged."""
    area = sum((b[0] - a[0]) * a[2] for a, b in zip(c.points, c.points[1:]))
    return area / max(1, c.points[-1][0] - c.points[0][0])


def print_totals(name, c):
    rate = c.acked() * 8 / 1e6 / c.seconds() if c.seconds() else 0
    rtts = sorted(p[4] for p in c.points)
    print(f"{name}: {c.name} acked {c.acked()} bytes in {c.seconds():.2f} s ({rate:.1f} Mbit/s), "
          f"mean cwnd {mean_cwnd(c) / 1000:.1f} kB, median rtt {rtts[len(rtts) // 2]:.1f} ms, "
          f"recoveries {c.recoveries}, timeouts {len(c.timeouts)}, retransmitted {c.retransmitted}")


# ---------------------------------------------------------------- drawing

def ticks(top):
    """About four round numbers from 0 to the first one that covers top."""
    step = 1.0
    while step * 5 < top:
        step *= 10
    while step * 2 > top and step > 1e-6:
        step /= 10
    step = next(s for s in (step, 2 * step, 5 * step, 10 * step) if s * 5 >= top)
    return [i * step for i in range(int(top / step - 1e-9) + 2)]


class Panel:
    def __init__(self, column, row, seconds, values):
        self.x0 = LEFT + column * (COL_W + GAP_X)
        self.y0 = TOP + row * (ROW_H + GAP_Y)
        self.seconds, self.values = seconds, values

    def x(self, s):
        return self.x0 + COL_W * s / self.seconds

    def y(self, v):
        return self.y0 + ROW_H * (1 - v / self.values[-1])

    def frame(self, first_column):
        out = []
        for v in self.values:
            y = self.y(v)
            out.append(f'<path d="M{self.x0} {y:.1f}h{COL_W}" stroke="{GRID}"/>')
            if first_column:
                out.append(f'<text x="{self.x0 - 8}" y="{y + 4:.1f}" text-anchor="end">{v:g}</text>')
        for s in ticks(self.seconds)[:-1]:
            out.append(f'<text x="{self.x(s):.1f}" y="{self.y0 + ROW_H + 16}" '
                       f'text-anchor="middle">{s:g}</text>')
        return out

    def line(self, points, color):
        """Values hold until the next event. None interrupts the line. Steps nobody can see are left out."""
        path, prev = [], None
        for s, v in points:
            if v is None:
                prev = None
                continue
            y = self.y(v)
            if prev is None:
                path.append(f"M{self.x(s):.1f} {y:.1f}")
            elif abs(y - prev) < 0.5:
                continue
            else:
                path.append(f"H{self.x(s):.1f}V{y:.1f}")
            prev = y
        if prev is not None:
            path.append(f"H{self.x(points[-1][0]):.1f}")
        return f'<path d="{"".join(path)}" stroke="{color}" stroke-width="2" fill="none"/>'


def legend():
    items = (("cwnd", BLUE, "line"), ("ssthresh", ORANGE, "line"), ("timeout", INK, "dot"))
    x, out = LEFT, []
    for text, color, kind in items:
        out.append(f'<path d="M{x} 20h16" stroke="{color}" stroke-width="2"/>' if kind == "line" else
                   f'<circle cx="{x + 8}" cy="20" r="4" fill="{color}"/>')
        out.append(f'<text x="{x + 22}" y="24">{text}</text>')
        x += 100
    return out


def draw(runs):
    seconds = max(c.seconds() for _, c in runs) or 1
    # ssthresh starts at a value that says "no limit yet"; do not let it squeeze the rest
    top = max(p[2] for _, c in runs for p in c.points) * 1.05 / 1000
    window = ticks(top)
    rtt = ticks(max(p[4] for _, c in runs for p in c.points) * 1.05 or 1)
    width = LEFT + len(runs) * (COL_W + GAP_X)
    height = TOP + 2 * ROW_H + GAP_Y + 40
    out = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" '
           f'width="{width}" height="{height}" font-family="sans-serif" font-size="12" '
           f'fill="{INK_2}" stroke-linejoin="round">',
           f'<rect width="{width}" height="{height}" fill="{SURFACE}"/>', *legend()]
    for column, (name, c) in enumerate(runs):
        start = c.points[0][0]
        at = [((p[0] - start) / 1000, p) for p in c.points]
        upper, lower = Panel(column, 0, seconds, window), Panel(column, 1, seconds, rtt)
        out.append(f'<text x="{upper.x0}" y="{TOP - 28}" font-size="14" fill="{INK}">'
                   f'{escape(name)}</text>')
        for panel, title in ((upper, "window, kB"), (lower, "smoothed round trip time, ms")):
            out.append(f'<text x="{panel.x0}" y="{panel.y0 - 10}">{title}</text>')
            out += panel.frame(column == 0)
        cap = window[-1]
        out.append(upper.line([(s, None if p[3] is None else min(p[3] / 1000, cap))
                               for s, p in at], ORANGE))
        out.append(upper.line([(s, p[2] / 1000) for s, p in at], BLUE))
        out += [f'<circle cx="{upper.x((ms - start) / 1000):.1f}" cy="{upper.y(cwnd / 1000):.1f}" '
                f'r="4" fill="{INK}" stroke="{SURFACE}" stroke-width="2"/>' for ms, cwnd in c.timeouts]
        out.append(lower.line([(s, p[4]) for s, p in at], BLUE))
    out.append(f'<text x="{LEFT}" y="{height - 8}">seconds since the first sample</text></svg>')
    return "\n".join(out) + "\n"


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("recording", nargs="+", metavar="[NAME=]FILE")
    p.add_argument("--connection", metavar="TEXT", default="",
                   help="use the connection whose name contains TEXT; default: the one that "
                        "acknowledged the most, for the drawing, and all of them for the totals")
    p.add_argument("-o", "--output", metavar="SVG", help="draw at most three recordings")
    args = p.parse_args()
    runs = []
    for spec in args.recording:
        name, eq, path = spec.partition("=")
        name, path = (name, path) if eq else (spec, spec)
        conns = [c for c in read_recording(path).values() if args.connection in c.name]
        if not conns:
            sys.exit(f"{path}: no connection matches {args.connection!r}")
        for c in conns:
            print_totals(name, c)
        runs.append((name, max(conns, key=Connection.acked)))
    if not args.output:
        return
    if len(runs) > 3:
        p.error("cannot draw more than three recordings side by side")
    with open(args.output, "w", encoding="ascii", errors="xmlcharrefreplace") as f:
        f.write(draw(runs))


if __name__ == "__main__":
    main()
