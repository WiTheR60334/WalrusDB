#!/usr/bin/env python3
"""Turns results.csv into charts and tables. Needs nothing but Python 3.

  bench/plot.py bench/results/laptop-2026-12-23             charts and results.md in that folder
  bench/plot.py bench/results/laptop-2026-12-23 --readme    also puts them in README.md
  bench/plot.py bench/results/cloud-vm-2026-12-24 --second  also puts a short table in
                                                            README.md, as the second machine

run_bench.sh calls the first form. In README.md everything between the "results"
comments, or the "second machine" comments, is replaced, so no number there is typed
by hand.
"""
import csv
import os
import re
import statistics
import sys
from html import escape

INK, MUTED, GRID, AXIS, SURFACE = "#191919", "#666666", "#e7e7e7", "#c2c2c2", "#ffffff"
FONT = "system-ui, -apple-system, 'Segoe UI', sans-serif"

# A name and a color for each engine, the same in every chart.
ENGINES = {
    "sqlite": ("SQLite", "#f47230"),
    "leveldb": ("LevelDB", "#00b894"),
    "walrusdb": ("walrusdb", "#257de0"),
}
OFF = "#8a8a8a"  # walrusdb with something turned off
MAIN = [
    ("readheavy", "Read-heavy", "95% reads, 5% writes"),
    ("balanced", "Balanced", "50% reads, 50% writes"),
    ("scan", "Scans", "95% scans of 10 to 100 keys"),
    ("transfer", "Transfers", "two keys in a transaction"),
    ("bulkload-sorted", "Bulk load, sorted", "10,000 rows per commit"),
    ("bulkload-random", "Bulk load, random", "10,000 rows per commit"),
]


# ---------- numbers ----------

def compact(v):
    for limit, unit in ((1e6, "M"), (1e3, "K")):
        if v >= limit * 0.9995:
            v /= limit
            return f"{v:.0f}{unit}" if v >= 99.95 else f"{v:.1f}{unit}".replace(".0", "")
    return f"{v:.0f}" if v >= 10 or v == int(v) else f"{v:.1f}"


def latency(us):
    return f"{us / 1000:.0f} ms" if us >= 99500 else f"{us / 1000:.1f} ms" if us >= 950 else f"{us:.0f} µs"


def seconds(s):
    return "0" if s == 0 else f"{s:.1f} s" if s >= 0.9995 else f"{s * 1000:.0f} ms" if s >= 0.00995 else f"{s * 1000:.1f} ms"


def nice_step(top, count=4):
    """The smallest of 1, 2, 2.5, 5 times a power of ten that covers top in count steps."""
    power = 10.0 ** (len(str(int(top))) - 3)
    while True:
        for m in (1, 2, 2.5, 5):
            if m * power * count >= top:
                return m * power
        power *= 10


class Results:
    def __init__(self, path):
        """The median run of every test. Runs with errors do not count."""
        tests = {}
        with open(path, newline="") as f:
            for r in csv.DictReader(f):
                if r["run"] == "median" or r["errors"] != "0" or r["check"].isupper():
                    continue
                updates = r["ops"] if r["workload"] == "recovery" else ""
                key = [r[k] for k in ("experiment", "engine", "workload", "threads", "keys", "cache_mb")]
                tests.setdefault((*key, updates), []).append(r)
        self.rows = [sorted(runs, key=ops)[len(runs) // 2] for runs in tests.values()]
        self.mark_odd()

    def mark_odd(self):
        """Mark the results for which the disk was not as fast as usual.

        Every sync is timed. If the syncs of an engine took less than half or more than
        twice as long as they usually do for it, its result says more about the disk.
        Less than a millisecond does not count: many threads on few cores cost that too.
        """
        timed = [r for r in self.rows if r.get("sync_us")]
        for r in timed:
            r["sync_ms"] = (float(r["sync_us"]) - int(r["sync_delay_us"])) / 1000
        for test in {(r["engine"], r["sync_delay_us"]) for r in timed}:
            mine = [r for r in timed if (r["engine"], r["sync_delay_us"]) == test]
            usual = statistics.median(r["sync_ms"] for r in mine)
            for r in mine:
                r["odd"] = abs(r["sync_ms"] - usual) > 1 and not usual / 2 <= r["sync_ms"] <= usual * 2

    def has(self, experiment):
        return any(r["experiment"] == experiment for r in self.rows)

    def values(self, experiment, column):
        """The settings an experiment went through, in order."""
        return sorted({int(r[column]) for r in self.rows if r["experiment"] == experiment})

    def get(self, experiment, engine, workload, **setting):
        for r in self.rows:
            if (r["experiment"], r["engine"], r["workload"]) == (experiment, engine, workload) and all(
                int(r[k]) == v for k, v in setting.items()
            ):
                return r
        return None


def ops(row):
    return float(row["ops_per_sec"])


def per_sync(row):
    return int(row["commits"]) / max(1, int(row["syncs"]))


# ---------- drawing ----------

class Svg:
    def __init__(self, width, height, title, subtitle):
        self.width, self.height, self.parts = width, height, []
        self.label = f"{title}. {subtitle}"
        self.text(24, 34, title, size=17, weight=600)
        self.text(24, 55, subtitle, color=MUTED)

    def text(self, x, y, s, size=12.5, color=INK, anchor="start", weight=400):
        self.parts.append(
            f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" fill="{color}" '
            f'text-anchor="{anchor}" font-weight="{weight}">{escape(s)}</text>'
        )

    def line(self, x1, y1, x2, y2, color):
        self.parts.append(f'<path d="M{x1:.1f} {y1:.1f}L{x2:.1f} {y2:.1f}" stroke="{color}"/>')

    def bar(self, x, y, w, h, color):
        """Square at the baseline, rounded at the end."""
        r = min(4, w / 2)
        self.parts.append(
            f'<path fill="{color}" d="M{x:.1f} {y:.1f}h{w - r:.1f}q{r:.1f} 0 {r:.1f} {r:.1f}'
            f'v{h - 2 * r:.1f}q0 {r:.1f} {-r:.1f} {r:.1f}h{r - w:.1f}z"/>'
        )

    def curve(self, points, color):
        if not points:
            return
        d = "L".join(f"{x:.1f} {y:.1f}" for x, y in points)
        self.parts.append(
            f'<path d="M{d}" fill="none" stroke="{color}" stroke-width="2" '
            'stroke-linejoin="round" stroke-linecap="round"/>'
        )
        for x, y in points:
            self.parts.append(
                f'<circle cx="{x:.1f}" cy="{y:.1f}" r="4" fill="{color}" stroke="{SURFACE}" stroke-width="2"/>'
            )

    def legend(self, y, entries):
        x = 24
        for name, color in entries:
            self.parts.append(f'<rect x="{x}" y="{y - 9}" width="10" height="10" rx="3" fill="{color}"/>')
            self.text(x + 16, y, name)
            x += 16 + 7.2 * len(name) + 22

    def save(self, path):
        with open(path, "w") as f:
            f.write(
                f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {self.width} {self.height}" '
                f'width="{self.width}" height="{self.height}" role="img" aria-label="{escape(self.label)}" '
                f'font-family="{FONT}">\n<rect width="100%" height="100%" fill="{SURFACE}"/>\n'
                + "\n".join(self.parts)
                + "\n</svg>\n"
            )


def line_panel(svg, box, title, note, ticks, xlabel, series, fmt=compact):
    """series: (color, values), one value per tick or None."""
    x0, y0, w, h = box
    svg.text(x0, y0, title, size=14, weight=600)
    svg.text(x0, y0 + 18, note, color=MUTED)
    left, right, top, bottom = x0 + 40, x0 + w - 44, y0 + 36, y0 + h - 40
    step = nice_step(max((v for _, vs in series for v in vs if v is not None), default=1))

    def at(i, v):
        return left + 10 + (right - left - 20) * i / max(1, len(ticks) - 1), bottom - (bottom - top) * v / (4 * step)

    for k in range(5):
        y = at(0, k * step)[1]
        svg.line(left, y, right, y, AXIS if k == 0 else GRID)
        svg.text(left - 7, y + 4, fmt(k * step), color=MUTED, anchor="end")
    for i, t in enumerate(ticks):
        svg.text(at(i, 0)[0], bottom + 18, t, color=MUTED, anchor="middle")
    svg.text((left + right) / 2, bottom + 36, xlabel, color=MUTED, anchor="middle")
    used = []
    for color, values in series:
        svg.curve([at(i, v) for i, v in enumerate(values) if v is not None], color)
    # The value at the right end, unless it would run into another one. The last
    # series is the one the chart is about, so it goes first.
    for color, values in reversed(series):
        if values[-1] is None:
            continue
        x, y = at(len(values) - 1, values[-1])
        if all(abs(y - u) >= 13 for u in used):
            svg.text(x + 9, y + 4, fmt(values[-1]))
            used.append(y)


# ---------- charts ----------

def chart_main(res, out):
    svg = Svg(880, 412, "Throughput by workload", "Operations per second with 4 threads, and rows per second for bulk loads. Longer is better.")
    for n, (workload, title, note) in enumerate(MAIN):
        x, y = 24 + n % 3 * 286, 92 + n // 3 * 162
        svg.text(x, y, title, size=14, weight=600)
        svg.text(x, y + 18, note, color=MUTED)
        rows = [(e, res.get("main", e, workload)) for e in ENGINES]
        top = max((ops(r) for _, r in rows if r), default=1)
        svg.line(x + 62, y + 30, x + 62, y + 114, AXIS)
        for i, (engine, r) in enumerate(rows):
            name, color = ENGINES[engine]
            mid = y + 44 + i * 28
            svg.text(x + 54, mid + 4, name, color=MUTED, anchor="end")
            if r:
                w = 142 * ops(r) / top
                svg.bar(x + 62, mid - 9, w, 18, color)
                svg.text(x + 62 + w + 6, mid + 4, compact(ops(r)))
    svg.save(f"{out}/throughput.svg")


def chart_threads(res, out):
    panels = [("threads", "readheavy", "Read-heavy", "95% reads"),
              ("threads", "balanced", "Balanced", "50% reads"),
              ("threads", "transfer", "Transfers", "two keys in a transaction"),
              ("slowdisk", "balanced", "Balanced, slower disk", "every sync takes 1 ms longer")]
    panels = [p for p in panels if res.has(p[0])]
    svg = Svg(880, 104 + 274 * ((len(panels) + 1) // 2), "Throughput by number of threads",
              "Operations per second")
    svg.legend(82, ENGINES.values())
    for n, (experiment, workload, title, note) in enumerate(panels):
        threads = res.values(experiment, "threads")
        series = [(color, [ops(r) if (r := res.get(experiment, e, workload, threads=t)) else None for t in threads])
                  for e, (_, color) in ENGINES.items()]
        line_panel(svg, (24 + n % 2 * 424, 118 + n // 2 * 274, 408, 240), title, note, threads_text(threads),
                   "threads", series)
    svg.save(f"{out}/threads.svg")


def threads_text(threads):
    return [str(t) for t in threads]


def chart_group_commit(res, out):
    threads = res.values("slowdisk", "threads")
    svg = Svg(880, 372, "What group commit does", "walrusdb, balanced workload: half reads, half durable writes")
    svg.legend(82, [("group commit on", ENGINES["walrusdb"][1]), ("off", OFF)])

    def series(experiment, value):
        return [(color, [value(r) if (r := res.get(experiment, e, "balanced", threads=t)) else None for t in threads])
                for e, color in (("walrusdb-nogroup", OFF), ("walrusdb", ENGINES["walrusdb"][1]))]

    for n, (title, note, data) in enumerate([
        ("This disk", "operations per second", series("threads", ops)),
        ("Slower disk", "the same, 1 ms more per sync", series("slowdisk", ops)),
        ("Commits per sync", "on the slower disk", series("slowdisk", per_sync)),
    ]):
        line_panel(svg, (24 + n * 286, 118, 284, 240), title, note, threads_text(threads), "threads", data)
    svg.save(f"{out}/group-commit.svg")


def chart_size(res, out):
    keys = res.values("cache", "keys")[0]
    data = f"{compact(keys)} keys, {compact(keys * 116 / 1e6)} MB of data"
    svg = Svg(880, 372, "Cache size and data size", "Read-heavy workload, operations per second, 4 threads")
    svg.legend(82, ENGINES.values())
    for n, (experiment, column, title, note, xlabel) in enumerate([
        ("cache", "cache_mb", "Cache size", data, "MB of cache"),
        ("size", "keys", "Data size", "16 MB of cache", "keys"),
    ]):
        steps = res.values(experiment, column)
        series = [(color, [ops(r) if (r := res.get(experiment, e, "readheavy", **{column: s})) else None
                           for s in steps]) for e, (_, color) in ENGINES.items()]
        line_panel(svg, (24 + n * 424, 118, 408, 240), title, note, [compact(s) for s in steps], xlabel, series)
    svg.save(f"{out}/size.svg")


def chart_recovery(res, out):
    steps = res.values("recovery", "ops")
    svg = Svg(880, 372, "Opening again after kill -9", "walrusdb, by the number of updates before the crash. Lower is better.")
    svg.legend(82, [("with checkpoints", ENGINES["walrusdb"][1]), ("without", OFF)])
    for n, (title, note, value, fmt) in enumerate([
        ("Time to open", "until the first read has returned", lambda r: float(r["p50_us"]) / 1e6, seconds),
        ("Log to read", "MB", lambda r: float(r["log_mb"] or 0), compact),
    ]):
        series = [(color, [value(r) if (r := res.get("recovery", e, "recovery", ops=s)) else None for s in steps])
                  for e, color in (("walrusdb-nockpt", OFF), ("walrusdb", ENGINES["walrusdb"][1]))]
        line_panel(svg, (24 + n * 424, 118, 408, 240), title, note, [compact(s) for s in steps], "updates", series, fmt)
    svg.save(f"{out}/recovery.svg")


# ---------- tables ----------

def table(head, rows):
    lines = ["| " + " | ".join(head) + " |", "|" + "---|" * len(head)]
    return "\n".join(lines + ["| " + " | ".join(r) + " |" for r in rows])


def cell(row, best=0.0):
    if not row:
        return "-"
    text = compact(ops(row))
    if best and ops(row) >= 0.95 * best and not row.get("odd"):
        text = f"**{text}**"
    if row.get("odd"):
        text += "†"
    return f"{text}, {latency(float(row['p99_us']))}"


def compare(rows):
    """One cell per row, in bold the fastest and any within 5% of it."""
    best = max((ops(r) for r in rows if r and not r.get("odd")), default=0)
    return [cell(r, best) for r in rows]


def table_main(res):
    return table(["Workload"] + [n for n, _ in ENGINES.values()],
                 [[title] + compare([res.get("main", e, w) for e in ENGINES]) for w, title, _ in MAIN])


def table_second(res):
    """The short table for a second machine: every workload, and those with many threads."""
    rows = [[title, "1" if w.startswith("bulkload") else "4"] + compare([res.get("main", e, w) for e in ENGINES])
            for w, title, _ in MAIN]
    rows += [[title, "32"] + compare([res.get("threads", e, w, threads=32) for e in ENGINES])
             for w, title, _ in MAIN if w in ("readheavy", "balanced", "transfer")]
    return table(["Workload", "Threads"] + [n for n, _ in ENGINES.values()], rows)


def table_threads(res, experiment, workload):
    engines = list(ENGINES) + ["walrusdb-nogroup"]
    rows = []
    for t in res.values(experiment, "threads"):
        found = [res.get(experiment, e, workload, threads=t) for e in engines]
        rows.append([str(t)] + compare(found[:3]) + [cell(found[3]), f"{per_sync(found[2]):.1f}" if found[2] else "-"])
    return table(["Threads", "SQLite", "LevelDB", "walrusdb", "without group commit", "commits per sync"], rows)


def table_group(res):
    rows = []
    for t in res.values("slowdisk", "threads"):
        row = [str(t)]
        for experiment in ("threads", "slowdisk"):
            row += [cell(res.get(experiment, e, "balanced", threads=t)) for e in ("walrusdb-nogroup", "walrusdb")]
        on = res.get("slowdisk", "walrusdb", "balanced", threads=t)
        rows.append(row + [f"{per_sync(on):.1f}" if on else "-"])
    return table(["Threads", "This disk, off", "on", "Slower disk, off", "on", "Commits per sync"], rows)


def table_steps(res, experiment, column, head, extra):
    engines = list(ENGINES) + extra
    return table([head, "SQLite", "LevelDB", "walrusdb"] + ["walrusdb with LRU"] * len(extra),
                 [[compact(s)] + compare([res.get(experiment, e, "readheavy", **{column: s}) for e in engines])
                  for s in res.values(experiment, column)])


def table_recovery(res):
    rows = []
    for s in res.values("recovery", "ops"):
        def r(engine):
            return res.get("recovery", engine, "recovery", ops=s)

        def with_log(row):
            return f"{seconds(float(row['p50_us']) / 1e6)} ({float(row['log_mb'] or 0):.0f} MB)" if row else "-"

        rows.append([compact(s), with_log(r("walrusdb")), with_log(r("walrusdb-nockpt"))]
                    + [seconds(float(r(e)["p50_us"]) / 1e6) if r(e) else "-" for e in ("sqlite", "leveldb")])
    return table(["Updates before the crash", "walrusdb (log to read)", "without checkpoints", "SQLite", "LevelDB"], rows)


CELLS = "Operations per second, then 99th percentile latency."
BOLD = CELLS + " The fastest is in bold, with any within 5% of it."


ODD = ("† During this test the disk was more than twice as fast or as slow as usual, so the number says more about "
       "the disk than about the engine. It is not compared with the others.")


def with_note(text):
    return f"{text}\n\n{ODD}" if "†" in text else text


def sections(res):
    """(chart file, function, title, table text, in the README?)"""
    s = []
    if res.has("main"):
        s.append(("throughput.svg", chart_main, "Throughput by workload",
                  BOLD + " Bulk loads: rows per second, and latency of a batch of 10,000. 4 threads, except for "
                  "bulk loads, which have one.\n\n" + table_main(res), True))
    if res.has("threads"):
        text = "\n\n".join(f"**{t}**\n\n{table_threads(res, 'threads', w)}" for w, t, _ in MAIN
                           if w in ("readheavy", "balanced", "transfer"))
        if res.has("slowdisk"):
            text += "\n\n**Balanced, with 1 ms added to every sync**\n\n" + table_threads(res, "slowdisk", "balanced")
        s.append(("threads.svg", chart_threads, "Threads", BOLD + "\n\n" + text, False))
    if res.has("threads") and res.has("slowdisk"):
        s.append(("group-commit.svg", chart_group_commit, "Group commit",
                  CELLS + " On the slower disk every sync takes 1 ms longer.\n\n" + table_group(res), True))
    if res.has("cache") and res.has("size"):
        s.append(("size.svg", chart_size, "Cache size and data size",
                  BOLD + "\n\n" + table_steps(res, "cache", "cache_mb", "MB of cache", ["walrusdb-lru"]) + "\n\n"
                  + table_steps(res, "size", "keys", "Keys", []), False))
    if res.has("recovery"):
        s.append(("recovery.svg", chart_recovery, "Recovery", table_recovery(res), True))
    return [(name, chart, title, with_note(text), in_readme) for name, chart, title, text, in_readme in s]


def replace_in_readme(root, start, end, block):
    readme = f"{root}/README.md"
    old = open(readme).read()
    new, n = re.subn(rf"(<!-- {start}:.*?-->\n).*?(<!-- {end} -->)",
                     lambda m: m[1] + "\n" + block + "\n\n" + m[2], old, flags=re.S)
    if n != 1:
        sys.exit("README.md has no place for these results")
    with open(readme, "w") as f:
        f.write(new)
    print("updated README.md")


def main():
    args = [a for a in sys.argv[1:] if a not in ("--readme", "--second")]
    if len(args) != 1:
        sys.exit(__doc__)
    out = args[0].rstrip("/")
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    res = Results(f"{out}/results.csv")
    machine = open(f"{out}/machine.txt").read().strip()
    found = sections(res)
    page = [f"# Benchmark results: {os.path.basename(out)}", "",
            "Written by `bench/plot.py` from `results.csv`. Every value is the median of three runs"
            " unless `machine.txt` says otherwise.", "", "```", machine, "```"]
    for name, chart, title, text, _ in found:
        chart(res, out)
        page += ["", f"## {title}", "", f"![{title}]({name})", "", text]
    with open(f"{out}/results.md", "w") as f:
        f.write("\n".join(page) + "\n")
    print(f"wrote {out}/results.md and {len(found)} charts")

    where = os.path.relpath(os.path.abspath(out), root)
    facts = dict(line.split(":", 1) for line in machine.splitlines() if ":" in line)
    cpus = facts.get("cpu threads") or facts["cores"]  # what older files call it
    block = (f"Measured on: {facts['cpu'].strip()}, {cpus.strip()} CPU threads, {facts['memory'].strip()} of "
             f"memory, {facts['filesystem'].split()[0]}. [All results]({where}/results.md) also cover 1 to 32 "
             "threads, cache sizes, and 100 thousand to 10 million keys.\n\n")
    if "--second" in sys.argv:
        replace_in_readme(root, "second machine", "end of second machine",
                          block + with_note(BOLD + "\n\n" + table_second(res)))
    if "--readme" in sys.argv:
        block += "\n\n".join(f"### {title}\n\n![{title}]({where}/{name})\n\n{text}"
                            for name, _, title, text, in_readme in found if in_readme)
        replace_in_readme(root, "results", "end of results", block)


if __name__ == "__main__":
    main()
