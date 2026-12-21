#!/usr/bin/env python3
"""Export English PNG charts from the completed harness comparison."""

import html
import json
from pathlib import Path
import subprocess

RESULTS = Path(__file__).resolve().parent
OUTPUT = RESULTS / "charts"
DATA = json.loads((RESULTS / "summary.json").read_text(encoding="utf-8"))
TOTALS = DATA["totals"]
assert DATA["complete"]
COLORS = {
    "Pi": "#9e3f17", "Codex": "#12685e", "OpenCode": "#5044a8", "Freehand": "#a16207",
    "Claude Code": "#ad285a", "Pikachu": "#2876ab", "Oh My Pi": "#53751b",
}
NAMES = {"Pi": "Pi + OPPi"}
SOURCES = {
    "Local inicial": "Local starter",
    "Local difícil": "Local hard",
    "Terminal-Bench 4.1": "Terminal-Bench 4.1",
    "Harness Hub · TB 2.1": "Terminal-Bench 2.1",
    "Harness Hub · DeepSWE 1.1": "DeepSWE 1.1",
}
graded = sum(row["graded"] for row in TOTALS.values())
tasks = DATA["expected_per_harness"]
common = len(DATA["shared_completed_successes"])
source_line = " · ".join(f"{SOURCES[suite]} ({len(next(iter(rows.values())))})"
                         for suite, rows in DATA["suites"].items())
SUBTITLE = f"{tasks} tasks evaluated per harness"
DETAIL = f"{graded} evaluated runs across {len(TOTALS)} harnesses"


def label(x, y, value, *, size=15, anchor="start", bold=False):
    weight = ' font-weight="700"' if bold else ""
    return f'<text x="{x}" y="{y}" text-anchor="{anchor}" font-size="{size}"{weight}>{html.escape(str(value))}</text>'


def rule(x1, y1, x2, y2, color="#dce4ec", width=1):
    return f'<path d="M{x1:.2f} {y1:.2f}L{x2:.2f} {y2:.2f}" fill="none" stroke="{color}" stroke-width="{width}"/>'


def rect(x, y, width, height, color):
    return f'<rect x="{x:.2f}" y="{y:.2f}" width="{width:.2f}" height="{height:.2f}" fill="{color}"/>'


def export(filename, title, parts, note=""):
    header = [
        rect(0, 0, 1000, 565, "#ffffff"),
        label(50, 56, title, size=34, bold=True),
        label(50, 86, SUBTITLE, size=22, bold=True),
        label(50, 109, DETAIL, size=15),
        label(50, 132, source_line, size=15),
    ]
    if note:
        parts.append(label(50, 519, note, size=14))
    parts.extend([
        rule(50, 533, 950, 533),
        label(50, 553, "Model: GLM-5.3-Flash · Provider: Z.ai Coding Plan · Effort: Max", size=14, bold=True),
    ])
    svg = ('<svg xmlns="http://www.w3.org/2000/svg" width="1000" height="565" '
           'viewBox="0 0 1000 565" font-family="DejaVu Sans, sans-serif" fill="#223142">'
           + "".join(header + parts) + "</svg>")
    subprocess.run(["rsvg-convert", "--width", "1600", "--output", str(OUTPUT / filename)],
                   input=svg.encode(), check=True)


def accuracy(row):
    return row["solved"] / row["graded"]


def money(value):
    return f"${value:.2f}"


def line_chart(filename, title, x_key, x_max, x_format, x_caption, success, note):
    left, right, top, bottom = 115, 925, 172, 400
    parts = []
    for i in range(5):
        y = bottom - (bottom - top) * i / 4
        parts.extend([rule(left, y, right, y), label(left - 17, y + 5, f"{25*i}%", anchor="end")])
        x = left + (right-left)*i/4
        parts.append(label(x, bottom + 27, x_format(x_max*i/4), anchor="middle"))
    ordered = sorted(TOTALS.items(), key=lambda item: item[1][x_key])
    points = [(name, left + (right-left)*row[x_key]/x_max, bottom - (bottom-top)*success(row))
              for name, row in ordered]
    parts.extend(rule(x, y, nx, ny, "#253449", 2.5)
                 for (_, x, y), (_, nx, ny) in zip(points, points[1:]))
    for name, x, y in points:
        parts.append(f'<circle cx="{x:.2f}" cy="{y:.2f}" r="6" fill="{COLORS[name]}" stroke="white" stroke-width="1"/>')
    parts.append(label(520, 459, x_caption, anchor="middle", bold=True))
    for i, name in enumerate(sorted(TOTALS)):
        x = 70 + 128*i
        parts.extend([rect(x, 480, 10, 10, COLORS[name]), label(x + 16, 490, NAMES.get(name, name), size=14)])
    export(filename, title, parts, note)


def vertical_chart(filename, title, value_of, *, ascending, top_value, tick, annotate, note):
    left, right, top, bottom = 115, 930, 165, 433
    parts = []
    for i in range(5):
        y = bottom - (bottom-top)*i/4
        parts.extend([rule(left, y, right, y), label(left-17, y+5, tick(top_value*i/4), anchor="end")])
    ordered = sorted(TOTALS.items(), key=lambda item: value_of(item[1]), reverse=not ascending)
    step = (right-left)/len(ordered)
    for i, (name, row) in enumerate(ordered):
        x = left + step*(i+0.5)
        height = (bottom-top)*value_of(row)/top_value
        y = bottom-height
        parts.extend([rect(x-34, y, 68, height, COLORS[name]),
                      label(x, y-11, annotate(row), anchor="middle", size=14, bold=True),
                      label(x, bottom+27, NAMES.get(name, name), anchor="middle", size=14)])
    export(filename, title, parts, note)


def efficiency_chart():
    scores = {
        name: accuracy(row)/(row["median_common_success_s"]*row["usd"])
        for name, row in TOTALS.items()
    }
    parts = [label(50, 158, "Success rate ÷ (median time in seconds × estimated total cost in USD)", size=16)]
    left, right, max_value = 205, 880, 0.05
    for i in range(6):
        x = left + (right-left)*i/5
        parts.extend([rule(x, 176, x, 466), label(x, 488, f"{i/100:.2f}", anchor="middle")])
    for i, (name, value) in enumerate(sorted(scores.items(), key=lambda item: item[1], reverse=True)):
        y = 187+40*i
        width = (right-left)*value/max_value
        parts.extend([label(left-15, y+16, NAMES.get(name, name), anchor="end"),
                      rect(left, y, width, 23, COLORS[name]),
                      label(left+width+12, y+16, f"{value:.4f}", bold=True)])
    export("efficiency-ranking.png", "Efficiency ranking", parts,
           f"Higher is better · Success rate as a fraction · Median from {common} shared tasks · One Pi attempt lacks token usage")


def main():
    OUTPUT.mkdir(exist_ok=True)
    time_note = f"Timing uses the {common} tasks that all harnesses passed within the time limit."
    cost_note = "Costs are estimated from recorded tokens. One Pi attempt lacks token usage."
    line_chart("success-vs-time.png", "Task success vs. time", "median_common_success_s", 60,
               lambda v: f"{v:.0f} s", "Median time on shared tasks", accuracy, time_note)
    line_chart("success-vs-cost.png", "Task success vs. cost", "usd", 1.20, money,
               "Estimated total cost (USD)", accuracy, cost_note)
    line_chart("tool-success-vs-cost.png", "Tool-call success vs. cost", "usd", 1.20, money,
               "Estimated total cost (USD)", lambda row: row["tool_ok"]/row["tool_calls"], cost_note)
    vertical_chart("success-ranking.png", "Task success ranking", accuracy, ascending=False, top_value=1,
                   tick=lambda value: f"{value:.0%}",
                   annotate=lambda row: f"{accuracy(row):.1%} ({row['solved']}/{row['graded']})",
                   note="The success rate uses all 24 graded tasks per harness.")
    vertical_chart("time-ranking.png", "Median task time ranking",
                   lambda row: row["median_common_success_s"], ascending=True, top_value=60,
                   tick=lambda value: f"{value:.0f} s",
                   annotate=lambda row: f"{row['median_common_success_s']:.2f} s",
                   note=time_note)
    vertical_chart("cost-ranking.png", "Estimated cost ranking", lambda row: row["usd"], ascending=True,
                   top_value=1.20, tick=money, annotate=lambda row: f"${row['usd']:.4f}", note=cost_note)
    efficiency_chart()


if __name__ == "__main__":
    main()
