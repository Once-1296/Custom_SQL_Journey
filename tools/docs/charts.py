"""The documentation site's charts, made from the benchmark results (docs/results/*.json) when
the site is built (tools/docs/hooks.py puts them where a page says <!-- chart NAME -->).

Every chart is plain HTML and CSS (docs/stylesheets/extra.css, the .viz classes): rows of a
label, a track and a value, with positions on a logarithmic scale computed here, so the text
stays readable on a phone and nothing needs a charting library. Each one has a table of its
numbers below it, and docs/javascripts/charts.js shows a tooltip for a row or mark that has
data-tip. The colours (validated for colour-blind readers in both themes) are CSS variables:
--viz-good/--viz-bad for which engine is faster, --viz-1..3 for the layouts, --viz-seq-1..3
for table sizes.
"""

import html
import json
import math
import pathlib
from dataclasses import dataclass

RESULTS = pathlib.Path(__file__).resolve().parents[2] / "docs/results"
CURRENT = "3.0.0"
PREVIOUS = "2.2.0"
MILLION = 1_000_000

SUITES = {
    "main": "Main suite: a ten-column sales table",
    "wide": "Wide suite: a 48-column orders table",
    "timeseries": "Timeseries suite: events in time order",
}

# Shorter names for the charts' rows (the tables below each chart keep the measured names).
SHORT = {
    "bulk load (one transaction)": "bulk load, one transaction",
    "bulk load, batches of 1,000 (MapSQL's batch call)": "bulk load, batches of 1,000",
    "ingest, a batch of 1,000 a commit (MapSQL's batch call)": "ingest, batches of 1,000",
    "time window, zone map or index": "time window, zone map / index",
    "a quarter's events, peak and energy": "a quarter's count, peak, energy",
    "retention: delete the oldest tenth": "retention: delete oldest tenth",
}


def esc(text: object) -> str:
    return html.escape(str(text), quote=True)


def short(workload: str) -> str:
    return SHORT.get(workload, workload)


@dataclass(frozen=True)
class Measure:
    suite: str
    rows: int
    engine: str
    workload: str
    unit: str
    rate: float


class Results:
    def __init__(self, version: str):
        records = json.loads((RESULTS / f"benchmark-{version}.json").read_text(encoding="utf-8"))
        self.version = version
        self.measures = [Measure(r.get("suite", "main"), r["rows"], r["engine"], r["workload"],
                                 r["unit"], r["rate"]) for r in records]

    def workloads(self, suite: str) -> list[str]:
        seen: dict[str, None] = {}
        for m in self.measures:
            if m.suite == suite:
                seen.setdefault(m.workload, None)
        return list(seen)

    def find(self, suite: str, rows: int, workload: str, engine: str) -> Measure | None:
        for m in self.measures:
            if (m.suite, m.rows, m.workload, m.engine) == (suite, rows, workload, engine):
                return m
        return None

    def sqlite(self, suite: str, rows: int, workload: str) -> Measure | None:
        for m in self.measures:
            if (m.suite, m.rows, m.workload) == (suite, rows, workload) and \
                    m.engine.startswith("SQLite"):
                return m
        return None

    def mapsql(self, suite: str, rows: int, workload: str) -> list[Measure]:
        return [m for m in self.measures if (m.suite, m.rows, m.workload) == (suite, rows, workload)
                and m.engine.startswith("MapSQL")]

    def best(self, suite: str, rows: int, workload: str) -> Measure | None:
        candidates = self.mapsql(suite, rows, workload)
        return max(candidates, key=lambda m: m.rate) if candidates else None

    def size(self, suite: str, wanted: int = MILLION) -> int:
        """`wanted` rows if the suite ran at that size, else its largest (3.0 ran wide at 100k)."""
        sizes = {m.rows for m in self.measures if m.suite == suite}
        return wanted if wanted in sizes or not sizes else max(sizes)

    def layouts(self, suite: str) -> list[str]:
        seen: dict[str, None] = {}
        for m in self.measures:
            if m.suite == suite and m.engine.startswith("MapSQL"):
                seen.setdefault(m.engine.removeprefix("MapSQL "), None)
        return list(seen)

    def sqlite_name(self) -> str:
        return next(m.engine for m in self.measures if m.engine.startswith("SQLite"))


# ----- Numbers -----------------------------------------------------------------------------


def rate_text(rate: float) -> str:
    for size, suffix in ((1e9, " G"), (1e6, " M"), (1e3, " k")):
        if rate >= size:
            value = rate / size
            return f"{value:.3g}{suffix}" if value < 100 else f"{value:.0f}{suffix}"
    return f"{rate:.3g}"


def times(ratio: float) -> str:
    """1.4×, 10.5×, 54×, 8,500×."""
    if ratio >= 100:
        return f"{ratio:,.0f}×"
    if ratio >= 20:
        return f"{ratio:.0f}×"
    return f"{ratio:.1f}×"


def multiple(ratio: float) -> str:
    """A multiple of SQLite's rate as the axes write it: 7.0×, or 1/5.5 for a fifth and a half."""
    return times(ratio) if ratio >= 1 else f"1/{1 / ratio:.1f}"


def versus(ratio: float) -> str:
    """How a MapSQL rate compares with SQLite's, from MapSQL's side."""
    return f"{times(ratio)} faster" if ratio >= 1 else f"{times(1 / ratio)} slower"


class LogScale:
    """Maps values in [low, high] to percentages of a track, logarithmically."""

    def __init__(self, low: float, high: float, start: float = 0.0, end: float = 100.0):
        self.low, self.high, self.start, self.end = math.log(low), math.log(high), start, end

    def __call__(self, value: float) -> float:
        share = (math.log(value) - self.low) / (self.high - self.low)
        return self.start + (self.end - self.start) * min(max(share, 0.0), 1.0)


def nice_ceiling(value: float, steps=(1, 2, 3, 5)) -> float:
    """The smallest of 1, 2, 3, 5 × 10^k at or above `value`."""
    power = 10 ** math.floor(math.log10(value))
    for step in (*steps, 10):
        if step * power >= value * 0.999:
            return step * power
    return 10 * power


def nice_floor(value: float) -> float:
    return 1 / nice_ceiling(1 / value)


def tick_values(low: float, high: float) -> list[float]:
    """1, 3, 10, 30, ... (and their reciprocals) inside [low, high]; only the powers of ten
    when the scale spans more than two of them, so the labels don't crowd."""
    steps = (1, 3) if math.log10(high / low) <= 2.05 else (1,)
    ticks = []
    for power in range(-6, 7):
        for step in steps:
            value = step * 10.0 ** power
            if low * 0.999 <= value <= high * 1.001:
                ticks.append(value)
    return ticks


def tick_text(value: float) -> str:
    if value >= 1:
        return f"{value:,.0f}×"
    return f"1/{1 / value:,.0f}"


# ----- Pieces ------------------------------------------------------------------------------


def tip(head: str, lines: list[tuple[str, str]]) -> str:
    """The data-tip attributes: a heading, then lines of (value, label)."""
    # Lines and their two parts are split by newlines and tabs, written as character references
    # so the whole chart stays on one line of HTML.
    body = "&#10;".join(f"{esc(value)}&#9;{esc(label)}" for value, label in lines)
    return f'data-tip-head="{esc(head)}" data-tip="{body}"'


def figure(name: str, title: str, subtitle: str, body: str, table: str, legend: str = "",
           note: str = "") -> str:
    parts = [f'<figure class="viz viz--{name}" aria-label="{esc(title)}">',
             '<figcaption class="viz-head">',
             f'<span class="viz-title">{esc(title)}</span>',
             f'<span class="viz-sub">{subtitle}</span>',
             "</figcaption>"]
    if legend:
        parts.append(f'<div class="viz-legend">{legend}</div>')
    parts.append(body)
    if note:
        parts.append(f'<p class="viz-note">{note}</p>')
    parts.append('<details class="viz-table"><summary>The numbers</summary>'
                 f"{table}</details>")
    parts.append("</figure>")
    # One line: Markdown leaves a raw HTML block alone only until its first blank line.
    return "".join(parts)


def key(kind: str, label: str) -> str:
    return f'<span class="viz-key"><span class="viz-swatch viz-swatch--{kind}"></span>{esc(label)}</span>'


def axis(ticks: list[float], scale: LogScale, label=tick_text, first_column: bool = True) -> str:
    marks = "".join(
        f'<span class="viz-tick{" viz-tick--one" if abs(t - 1) < 1e-9 else ""}" '
        f'style="left:{scale(t):.2f}%">{esc(label(t))}</span>' for t in ticks)
    spacer = '<span class="viz-label"></span>' if first_column else ""
    return (f'<div class="viz-row viz-row--axis" aria-hidden="true">{spacer}'
            f'<span class="viz-track">{marks}</span><span class="viz-value"></span></div>')


def gridlines(ticks: list[float], scale: LogScale) -> str:
    return "".join(
        f'<span class="viz-grid{" viz-grid--one" if abs(t - 1) < 1e-9 else ""}" '
        f'style="left:{scale(t):.2f}%"></span>' for t in ticks)


def table(headers: list[str], rows: list[list[str]], numeric_from: int = 1) -> str:
    head = "".join(f'<th{" class=num" if i >= numeric_from else ""}>{esc(h)}</th>'
                   for i, h in enumerate(headers))
    body = "".join(
        "<tr>" + "".join(f'<td{" class=num" if i >= numeric_from else ""}>{esc(cell)}</td>'
                         for i, cell in enumerate(row)) + "</tr>" for row in rows)
    return f"<table><thead><tr>{head}</tr></thead><tbody>{body}</tbody></table>"


# ----- The charts --------------------------------------------------------------------------


def versus_sqlite(results: Results, suites=("main", "wide", "timeseries"), wanted: int = MILLION,
                  only: list[str] | None = None, title: str | None = None) -> str:
    """Diverging bars: MapSQL's best layout against SQLite, per workload, on a log scale
    centred on 1× (blue to the right: MapSQL faster; red to the left: SQLite faster)."""
    entries = []
    for suite in suites:
        group = []
        rows = results.size(suite, wanted)
        for workload in results.workloads(suite):
            if only is not None and workload not in only:
                continue
            best, sqlite = results.best(suite, rows, workload), results.sqlite(suite, rows, workload)
            if best is None or sqlite is None:
                continue
            group.append((best.rate / sqlite.rate, workload, best, sqlite))
        group.sort(key=lambda entry: -entry[0])
        entries.append((suite, group))
    ratios = [ratio for _, group in entries for ratio, *_ in group]
    limit = nice_ceiling(max(max(ratios), 1 / min(ratios)), steps=(1, 3))
    # The bars may take 40% each side of the centre; the rest is room for their values.
    scale = LogScale(1 / limit, limit, 8.0, 92.0)
    ticks = tick_values(1 / limit, limit)
    sqlite_name = results.sqlite_name()
    rows_html = [axis(ticks, scale, label=lambda t: f"{t:,.0f}×" if t >= 1 else f"{1 / t:,.0f}×")]
    table_rows = []
    for suite, group in entries:
        if len(suites) > 1:
            rows_html.append(f'<div class="viz-group">{esc(SUITES[suite])}</div>')
        for ratio, workload, best, sqlite in group:
            layout = best.engine.removeprefix("MapSQL ")
            end = scale(ratio)
            centre = scale(1.0)
            good = ratio >= 1
            if good:
                bar = (f'<span class="viz-bar viz-bar--good" style="left:{centre:.2f}%;'
                       f'width:{end - centre:.2f}%"></span>'
                       f'<span class="viz-tip-label" style="left:{end:.2f}%">{times(ratio)}</span>')
            else:
                bar = (f'<span class="viz-bar viz-bar--bad" style="right:{100 - centre:.2f}%;'
                       f'width:{centre - end:.2f}%"></span>'
                       f'<span class="viz-tip-label viz-tip-label--left" '
                       f'style="right:{100 - end:.2f}%">{times(1 / ratio)}</span>')
            tooltip = tip(short(workload), [
                (versus(ratio), "MapSQL against SQLite"),
                (f"{rate_text(best.rate)} {best.unit}", f"MapSQL ({layout} layout)"),
                (f"{rate_text(sqlite.rate)} {sqlite.unit}", sqlite_name)])
            rows_html.append(
                f'<div class="viz-row" tabindex="0" {tooltip}>'
                f'<span class="viz-label">{esc(short(workload))}</span>'
                f'<span class="viz-track">{gridlines(ticks, scale)}{bar}</span>'
                f'<span class="viz-value">{esc(layout)}</span></div>')
            table_rows.append([short(workload), f"{rate_text(best.rate)} ({layout})",
                               rate_text(sqlite.rate), best.unit, versus(ratio)])
    legend = key("good", "MapSQL faster") + key("bad", "SQLite faster")
    body = f'<div class="viz-rows viz-rows--diverging">{"".join(rows_html)}</div>'
    sizes = ", ".join(f"{SUITES[suite].split(':')[0].removesuffix(' suite').lower()} "
                      f"{results.size(suite, wanted):,}" for suite in suites)
    subtitle = (f"rows: {sizes} · MapSQL's best layout (named on the right) against "
                f"{esc(sqlite_name)}, both syncing every commit · log scale")
    return figure("versus", title or "Where each engine is faster", subtitle, body,
                  table(["Workload", "MapSQL (layout)", sqlite_name, "Unit", "MapSQL"],
                        table_rows),
                  legend)


def layouts(results: Results, suite: str, wanted: int = MILLION) -> str:
    """A dot plot: each layout's rate as a multiple of SQLite's, per workload."""
    rows = results.size(suite, wanted)
    names = results.layouts(suite)
    sqlite_name = results.sqlite_name()
    data = []
    for workload in results.workloads(suite):
        sqlite = results.sqlite(suite, rows, workload)
        points = [(name, results.find(suite, rows, workload, f"MapSQL {name}")) for name in names]
        points = [(name, m) for name, m in points if m is not None]
        if sqlite is None or not points:
            continue
        data.append((workload, sqlite, [(name, m, m.rate / sqlite.rate) for name, m in points]))
    ratios = [ratio for *_, points in data for _, _, ratio in points]
    low, high = nice_floor(min(min(ratios), 1.0)), nice_ceiling(max(max(ratios), 1.0))
    scale = LogScale(low, high, 3.0, 97.0)
    ticks = tick_values(low, high)
    rows_html = [axis(ticks, scale)]
    table_rows = []
    for workload, sqlite, points in data:
        dots = []
        for index, (name, measure, ratio) in enumerate(points):
            slot = names.index(name) + 1
            dots.append(
                f'<span class="viz-dot viz-dot--{slot}" style="left:{scale(ratio):.2f}%" '
                f'{tip(f"{short(workload)}: {name} layout", [(versus(ratio), "against SQLite"), (f"{rate_text(measure.rate)} {measure.unit}", f"MapSQL {name}"), (f"{rate_text(sqlite.rate)} {sqlite.unit}", sqlite_name)])}>'
                "</span>")
        best_name, best, best_ratio = max(points, key=lambda point: point[2])
        row_tip = tip(short(workload), [(versus(ratio), f"{name} layout")
                                        for name, _, ratio in points])
        rows_html.append(
            f'<div class="viz-row" tabindex="0" {row_tip}>'
            f'<span class="viz-label">{esc(short(workload))}</span>'
            f'<span class="viz-track">{gridlines(ticks, scale)}{"".join(dots)}</span>'
            f'<span class="viz-value">{esc(multiple(best_ratio))}</span></div>')
        table_rows.append([short(workload), *[f"{rate_text(m.rate)} ({times(r)})" for _, m, r in points],
                           f"{rate_text(sqlite.rate)} {sqlite.unit}"])
    legend = "".join(key(f"dot-{i + 1}", f"{name} layout") for i, name in enumerate(names))
    legend += key("one", f"{sqlite_name} = 1×")
    body = f'<div class="viz-rows viz-rows--dots">{"".join(rows_html)}</div>'
    subtitle = (f"{rows:,} rows · each layout's rate as a multiple of {esc(sqlite_name)}'s "
                "(1/4: a quarter of it); right of the line is faster · the value is the best "
                "layout's · log scale")
    return figure(f"layouts-{suite}", f"{SUITES[suite].split(':')[0]}: every layout against SQLite",
                  subtitle, body,
                  table(["Workload", *[f"MapSQL {n} (× SQLite)" for n in names], sqlite_name],
                        table_rows), legend)


def feature_gains(results: Results) -> str:
    """Grouped bars: what each feature buys at each table size, the same engine with and without
    it (log scale)."""
    sizes = [size for size in (10_000, 100_000, MILLION)
             if any(m.rows == size for m in results.measures)]

    def ratio(suite, rows, workload_a, engine_a, workload_b, engine_b):
        a = results.find(suite, rows, workload_a, engine_a)
        b = results.find(suite, rows, workload_b, engine_b)
        return a.rate / b.rate if a and b else None

    features = [
        ("B+tree index: a lookup instead of a scan", "main",
         ("lookup, with an index", "MapSQL row"), ("lookup, no index (scan)", "MapSQL row")),
        ("Zone map: a 10-day window instead of a scan", "main",
         ("time window, zone map or index", "MapSQL row"), ("time window, no index", "MapSQL row")),
        ("One transaction instead of a commit per row", "main",
         ("insert, one commit for all", "MapSQL row"), ("insert, a commit each", "MapSQL row")),
        ("Column layout: a scan of one column", "main",
         ("lookup, no index (scan)", "MapSQL column"), ("lookup, no index (scan)", "MapSQL row")),
        ("Hybrid layout: revenue over a 48-column table", "wide",
         ("revenue by region", "MapSQL hybrid"), ("revenue by region", "MapSQL row")),
        ("Column layout: aggregate by group", "main",
         ("aggregate by group", "MapSQL column"), ("aggregate by group", "MapSQL row")),
    ]
    data = []
    for title, suite, (wa, ea), (wb, eb) in features:
        values = [(rows, ratio(suite, rows, wa, ea, wb, eb)) for rows in sizes]
        data.append((title, [(rows, value) for rows, value in values if value is not None]))
    high = nice_ceiling(max(value for _, values in data for _, value in values), steps=(1, 3))
    scale = LogScale(1.0, high, 0.0, 88.0)
    ticks = tick_values(1.0, high)
    rows_html = [axis(ticks, scale)]
    table_rows = []
    for title, values in data:
        bars = []
        for rows, value in values:
            step = sizes.index(rows) + 1
            bars.append(
                f'<span class="viz-subrow" {tip(title, [(times(value), f"{rows:,} rows")])}>'
                f'<span class="viz-bar viz-bar--seq-{step}" style="left:0;width:{scale(value):.2f}%">'
                f'</span><span class="viz-tip-label" style="left:{scale(value):.2f}%">'
                f"{times(value)}</span></span>")
        rows_html.append(
            f'<div class="viz-row viz-row--grouped" tabindex="0" '
            f'{tip(title, [(times(v), f"{r:,} rows") for r, v in values])}>'
            f'<span class="viz-label">{esc(title)}</span>'
            f'<span class="viz-track">{gridlines(ticks, scale)}{"".join(bars)}</span>'
            f'<span class="viz-value"></span></div>')
        by_size = dict(values)
        table_rows.append([title, *[times(by_size[s]) if s in by_size else "" for s in sizes]])
    legend = "".join(key(f"seq-{i + 1}", f"{s:,} rows") for i, s in enumerate(sizes))
    body = f'<div class="viz-rows viz-rows--grouped">{"".join(rows_html)}</div>'
    return figure("features", "What each feature buys, as the table grows",
                  "MapSQL with the feature against MapSQL without it, at each table size · "
                  "log scale", body,
                  table(["Feature", *[f"{s:,} rows" for s in sizes]], table_rows), legend)


def progress(current: Results, previous: Results, rows: int = MILLION) -> str:
    """Dumbbells: each workload's MapSQL/SQLite ratio in the previous release and now."""
    data = []
    for workload in current.workloads("main"):
        now_best, now_sqlite = current.best("main", rows, workload), current.sqlite("main", rows, workload)
        then_best, then_sqlite = previous.best("main", rows, workload), previous.sqlite("main", rows, workload)
        if not (now_best and now_sqlite and then_best and then_sqlite):
            continue
        data.append((workload, then_best.rate / then_sqlite.rate, now_best.rate / now_sqlite.rate,
                     then_best, now_best))
    data.sort(key=lambda entry: entry[2] / entry[1], reverse=True)
    values = [v for _, then, now, *_ in data for v in (then, now)]
    low, high = nice_floor(min(min(values), 1.0)), nice_ceiling(max(max(values), 1.0))
    scale = LogScale(low, high, 3.0, 97.0)
    ticks = tick_values(low, high)
    rows_html = [axis(ticks, scale)]
    table_rows = []
    for workload, then, now, then_best, now_best in data:
        a, b = sorted((scale(then), scale(now)))
        moved = now / then
        tooltip = tip(short(workload), [
            (versus(then), f"in {previous.version} ({then_best.engine.removeprefix('MapSQL ')})"),
            (versus(now), f"in {current.version} ({now_best.engine.removeprefix('MapSQL ')})"),
            (f"{rate_text(then_best.rate)} → {rate_text(now_best.rate)} {now_best.unit}",
             "MapSQL's best layout")])
        rows_html.append(
            f'<div class="viz-row" tabindex="0" {tooltip}>'
            f'<span class="viz-label">{esc(short(workload))}</span>'
            f'<span class="viz-track">{gridlines(ticks, scale)}'
            f'<span class="viz-link" style="left:{a:.2f}%;width:{b - a:.2f}%"></span>'
            f'<span class="viz-dot viz-dot--then" style="left:{scale(then):.2f}%"></span>'
            f'<span class="viz-dot viz-dot--now" style="left:{scale(now):.2f}%"></span></span>'
            f'<span class="viz-value">{esc(times(moved) if moved >= 1 else "–")}</span></div>')
        table_rows.append([short(workload), versus(then), versus(now), times(moved)])
    legend = key("then", previous.version) + key("now", current.version) + key("one", "SQLite = 1×")
    body = f'<div class="viz-rows viz-rows--dots">{"".join(rows_html)}</div>'
    return figure("progress", f"From {previous.version} to {current.version}: closing the gap",
                  f"{rows:,} rows · MapSQL's best layout as a multiple of SQLite's rate, in each "
                  "release's own run on the same machine; the value is how far it moved · log scale",
                  body,
                  table(["Workload", previous.version, current.version, "Moved"], table_rows),
                  legend)


class LinearScale:
    """Maps values in [0, high] to percentages of a track."""

    def __init__(self, high: float, end: float = 100.0):
        self.high, self.end = high, end

    def __call__(self, value: float) -> float:
        return self.end * min(max(value / self.high, 0.0), 1.0)


def linear_ticks(high: float) -> list[float]:
    step = nice_ceiling(high / 5)
    return [step * i for i in range(int(high / step + 1e-9) + 1)]


def server_commits(path: pathlib.Path) -> str:
    """Grouped bars: synced one-row commits a second through a server, by number of clients,
    with group commit, with a sync per commit, and SQLite with a thread per client."""
    records = json.loads(path.read_text(encoding="utf-8"))
    commits = [r for r in records if r["unit"] == "commits/s"]
    workloads = list(dict.fromkeys(r["workload"] for r in commits))
    engines = list(dict.fromkeys(r["engine"] for r in commits))
    rate = {(r["workload"], r["engine"]): r["rate"] for r in commits}
    high = nice_ceiling(max(rate.values()))
    scale = LinearScale(high, 88.0)
    ticks = linear_ticks(high)
    rows_html = [axis([], scale)]
    rows_html[0] = ('<div class="viz-row viz-row--axis" aria-hidden="true"><span class="viz-label">'
                    '</span><span class="viz-track">' + "".join(
                        f'<span class="viz-tick" style="left:{scale(v):.2f}%">{rate_text(v) if v else "0"}</span>'
                        for v in ticks) + '</span><span class="viz-value"></span></div>')
    table_rows = []
    for workload in workloads:
        bars = []
        for index, engine in enumerate(engines):
            value = rate.get((workload, engine))
            if value is None:
                continue
            bars.append(
                f'<span class="viz-subrow" {tip(workload, [(f"{rate_text(value)} commits/s", engine)])}>'
                f'<span class="viz-bar viz-bar--cat-{index + 1}" style="left:0;width:{scale(value):.2f}%">'
                f'</span><span class="viz-tip-label" style="left:{scale(value):.2f}%">'
                f"{rate_text(value)}</span></span>")
        grid = "".join(f'<span class="viz-grid" style="left:{scale(v):.2f}%"></span>' for v in ticks)
        rows_html.append(
            f'<div class="viz-row viz-row--grouped" tabindex="0" '
            f'{tip(workload, [(rate_text(rate[(workload, e)]), e) for e in engines if (workload, e) in rate])}>'
            f'<span class="viz-label">{esc(workload.split(",")[0])}</span>'
            f'<span class="viz-track">{grid}{"".join(bars)}</span><span class="viz-value"></span></div>')
        table_rows.append([workload, *[rate_text(rate[(workload, e)]) if (workload, e) in rate else ""
                                       for e in engines]])
    legend = "".join(key(f"cat-{i + 1}", engine) for i, engine in enumerate(engines))
    body = f'<div class="viz-rows viz-rows--grouped">{"".join(rows_html)}</div>'
    return figure("server-commits", "Synced commits through a server, by number of clients",
                  "one row per commit, each synced to the disk before its answer · commits a "
                  "second in all", body, table(["Clients", *engines], table_rows), legend)


def server_loading(path: pathlib.Path) -> str:
    """Bars: loading rows through a server, a statement per row and in batches."""
    records = [r for r in json.loads(path.read_text(encoding="utf-8")) if r["unit"] == "rows/s"]
    # Bars start at zero, so the scale is linear: a log scale would make their lengths lie.
    high = nice_ceiling(max(r["rate"] for r in records))
    scale = LinearScale(high, 88.0)
    ticks = linear_ticks(high)
    rows_html = [axis(ticks, scale, label=lambda v: rate_text(v) if v else "0")]
    table_rows = []
    for r in records:
        how = "a statement per row" if "statement per row" in r["workload"] else "batches of 1,000"
        label = f'{r["engine"].replace("MapSQL ", "")}: {how}'
        rows_html.append(
            f'<div class="viz-row" tabindex="0" {tip(label, [(f"{rate_text(r["rate"])} rows/s", r["workload"])])}>'
            f'<span class="viz-label">{esc(label)}</span>'
            f'<span class="viz-track">{gridlines(ticks, scale)}'
            f'<span class="viz-bar viz-bar--good" style="left:0;width:{scale(r["rate"]):.2f}%"></span>'
            f'<span class="viz-tip-label" style="left:{scale(r["rate"]):.2f}%">{rate_text(r["rate"])}</span>'
            f'</span><span class="viz-value"></span></div>')
        table_rows.append([r["engine"], r["workload"], rate_text(r["rate"])])
    body = f'<div class="viz-rows">{"".join(rows_html)}</div>'
    return figure("server-loading", "Loading rows through a server",
                  f'{records[0]["rows"]:,} rows of three columns · rows a second', body,
                  table(["Engine", "Workload", "Rows/s"], table_rows))


def headlines(results: Results) -> str:
    """Stat tiles for the home page: the biggest wins against SQLite at a million rows."""
    picks = [
        ("timeseries", "a quarter's events, peak and energy",
         "a quarter's summary of time-ordered events"),
        ("wide", "revenue by region", "a report over a 48-column table"),
        ("main", "aggregate by group", "aggregation by group"),
        ("timeseries", "retention: delete the oldest tenth", "retention deletes"),
        ("main", "insert, a commit each", "synced commits, one row each"),
    ]
    tiles = []
    for suite, workload, label in picks:
        rows = results.size(suite)
        best, sqlite = results.best(suite, rows, workload), results.sqlite(suite, rows, workload)
        if best is None or sqlite is None:
            continue
        layout = best.engine.removeprefix("MapSQL ")
        tiles.append(
            f'<div class="kpi" {tip(label, [(f"{rate_text(best.rate)} {best.unit}", f"MapSQL ({layout})"), (f"{rate_text(sqlite.rate)} {sqlite.unit}", results.sqlite_name())])} tabindex="0">'
            f'<span class="kpi-value">{times(best.rate / sqlite.rate)}</span>'
            f'<span class="kpi-label">faster at {esc(label)}</span>'
            f'<span class="kpi-note">{esc(layout)} layout, {rows:,} rows</span></div>')
    return f'<div class="kpi-row">{"".join(tiles)}</div>'


def render(name: str) -> str:
    """The HTML for <!-- chart NAME -->."""
    current = Results(CURRENT)
    charts = {
        "versus": lambda: versus_sqlite(current),
        "versus-home": lambda: versus_sqlite(
            current, suites=("main", "wide", "timeseries"),
            only=["aggregate by group", "filtered aggregate", "insert, a commit each",
                  "lookup by primary key", "bulk load, batches of 1,000 (MapSQL's batch call)",
                  "revenue by region", "fetch an order's hot columns",
                  "a quarter's events, peak and energy", "retention: delete the oldest tenth"],
            title="Against SQLite, a selection"),
        "layouts-main": lambda: layouts(current, "main"),
        "layouts-wide": lambda: layouts(current, "wide"),
        "layouts-timeseries": lambda: layouts(current, "timeseries"),
        "features": lambda: feature_gains(current),
        "progress": lambda: progress(current, Results(PREVIOUS)),
        "headlines": lambda: headlines(current),
        "server-commits": lambda: server_commits(RESULTS / "benchmark-server-2.2.0.json"),
        "server-loading": lambda: server_loading(RESULTS / "benchmark-server-2.2.0.json"),
    }
    if name not in charts:
        raise KeyError(f"there is no chart {name} (there are {', '.join(charts)})")
    return charts[name]()
