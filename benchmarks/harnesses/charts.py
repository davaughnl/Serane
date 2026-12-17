#!/usr/bin/env python3
"""Draw the comparison table and charts in charts/ from results.json. Standard library only."""
import json
import math
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE / "charts"

ORDER = ["pikachu", "codex", "pi", "opencode", "fx"]
OURS = "pikachu"
FONT = "Inter, 'Helvetica Neue', Helvetica, Arial, sans-serif"
BG, CARD, LINE, TEXT, MUTED = "#000", "#0b0b0b", "#333", "#fff", "#a3a3a3"
BLUE, BLUE_CELL, GRAY, GRAY_CELL = "#6a9cf2", "#223b72", "#5e5e5e", "#333"


def esc(s):
    return str(s).replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")


def text(x, y, s, size=16, weight=400, fill=TEXT, anchor="start", italic=False):
    style = ' font-style="italic"' if italic else ""
    return (f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" font-weight="{weight}" fill="{fill}" '
            f'text-anchor="{anchor}"{style}>{esc(s)}</text>')


def svg(w, h, body, card=False):
    frame = (f'<rect x="1" y="1" width="{w - 2}" height="{h - 2}" rx="16" fill="{CARD}" stroke="{LINE}"/>'
             if card else f'<rect width="{w}" height="{h}" fill="{BG}"/>')
    return (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}" '
            f'font-family="{FONT}">{frame}{"".join(body)}</svg>\n')


def money(r):
    return ("~" if r.get("cost_estimated") else "") + f"${r['cost']:.2f}"


def tokens(n):
    return f"{n / 1e6:.2f}M" if n >= 1e6 else f"{n / 1e3:.0f}K" if n >= 1e5 else f"{n / 1e3:.1f}K"


# Table rows: title, subtitle, value, sub-value, key to rank by (lower wins) or None.
ROWS = [
    ("Cost per run", "Same rates for every harness", money,
     lambda r: (f"est. ${r['cost_range'][0]:.2f}–{r['cost_range'][1]:.2f}" if r.get("cost_estimated")
                else f"{r['cached_share'] * 100:.0f}% of input cached"), "cost"),
    ("Time", "Prompt to final answer", lambda r: f"{r['minutes']:.1f} min",
     lambda r: f"{r['agents']} agents" if r["agents"] > 1 else "1 agent", "minutes"),
    ("Model requests", "Round trips to the model", lambda r: str(r["requests"]),
     lambda r: f"largest context {tokens(r['max_context'])}", "requests"),
    ("Input tokens", "Sent to the model", lambda r: tokens(r["input"]),
     lambda r: "cache not logged" if r.get("cost_estimated") else f"{tokens(r['uncached'])} uncached", "input"),
    ("Output tokens", "Written by the model", lambda r: tokens(r["output"]),
     lambda r: f"{r['reasoning']:,} reasoning" if r["reasoning"] else "reasoning not logged", "output"),
    ("Code and docs written", "SDK and site text files", lambda r: f"{r['output_bytes'] / 1e3:.0f} KB",
     lambda r: f"{r['output'] / (r['output_bytes'] / 1e3):.0f} output tokens per KB", None),
]


def table(runs):
    first, col, head, row = 330, 190, 72, 100
    w, h = first + col * len(runs) + 30, head + row * len(ROWS) + 20
    body = [text(40, 46, "Harness", 18, 600)]
    for i, r in enumerate(runs):
        body.append(text(first + col * i + 24, 46, r["label"], 18, 600))
    body.append(f'<line x1="24" y1="{head}" x2="{w - 6}" y2="{head}" stroke="{LINE}"/>')
    for j, (title, sub, value, small, key) in enumerate(ROWS):
        y = head + row * j
        best = min(runs, key=lambda r: r[key])["id"] if key else None
        for i, r in enumerate(runs):
            x = first + col * i
            if r["id"] == best:
                body.append(f'<rect x="{x}" y="{y}" width="{col}" height="{row}" '
                            f'fill="{BLUE_CELL if best == OURS else GRAY_CELL}"/>')
            body.append(text(x + 24, y + 44, value(r), 19, 600 if r["id"] == best else 400))
            body.append(text(x + 24, y + 72, small(r), 13, 400, TEXT if r["id"] == best else MUTED, italic=True))
        body.append(text(40, y + 44, title, 19, 600))
        body.append(text(40, y + 72, sub, 14, 400, MUTED, italic=True))
        body.append(f'<line x1="24" y1="{y + row}" x2="{w - 6}" y2="{y + row}" stroke="{LINE}"/>')
    return svg(w, h, body)


def headline(runs, key, noun):
    ours = next(r for r in runs if r["id"] == OURS)
    others = sorted(r[key] for r in runs if r["id"] != OURS)
    if ours[key] <= others[0]:
        return f"{(1 - ours[key] / others[0]) * 100:.0f}% {noun}"
    rank = 1 + sum(1 for v in others if v < ours[key])
    return f"{['', '1st', '2nd', '3rd', '4th', '5th'][rank]} of {len(runs)}"


def bars(x0, y0, w, h, runs, key, title, label, head):
    body = [text(x0, y0, title, 20, 600), text(x0, y0 + 28, "Lower is better", 14, 400, TEXT, italic=True),
            text(x0 + w, y0, head, 22, 600, anchor="end")]
    top, base = y0 + 90, y0 + h
    peak = max(r[key] for r in runs)
    slot = w / len(runs)
    bw = slot * 0.74
    for i, r in enumerate(runs):
        bh = (base - top) * r[key] / peak
        x = x0 + slot * i + (slot - bw) / 2
        fill = BLUE if r["id"] == OURS else GRAY
        dash = ' stroke-dasharray="6 4"' if key == "cost" and r.get("cost_estimated") else ""
        body.append(f'<rect x="{x:.1f}" y="{base - bh:.1f}" width="{bw:.1f}" height="{bh:.1f}" rx="3" '
                    f'fill="{fill}" stroke="#fff" stroke-width="1.5"{dash}/>')
        body.append(text(x + bw / 2, base - bh - 10, label(r), 15, 400, anchor="middle"))
        body.append(text(x + bw / 2, base + 28, r["label"], 15, 400, anchor="middle"))
    body.append(f'<line x1="{x0}" y1="{base}" x2="{x0 + w}" y2="{base}" stroke="#fff" stroke-width="1.5"/>')
    return body


def pair(runs, left, right, title):
    w, h = 1200, 600
    body = [text(40, 52, title, 24, 600), text(40, 80, "gpt-6.3-astra, medium effort, same prompt", 16, 400, MUTED)]
    for x0, (key, name, label, noun) in ((40, left), (640, right)):
        body += bars(x0, 140, 520, 360, runs, key, name, label, headline(runs, key, noun))
    return svg(w, h, body, card=True)


def star(cx, cy, r, fill):
    pts = []
    for k in range(10):
        a = -math.pi / 2 + k * math.pi / 5
        rr = r if k % 2 == 0 else r * 0.45
        pts.append(f"{cx + rr * math.cos(a):.1f},{cy + rr * math.sin(a):.1f}")
    return f'<polygon points="{" ".join(pts)}" fill="{fill}"/>'


def mark(shape, cx, cy, fill, r=9):
    if shape == "star":
        return star(cx, cy, r * 1.4, fill)
    if shape == "square":
        return f'<rect x="{cx - r * 0.8}" y="{cy - r * 0.8}" width="{r * 1.6}" height="{r * 1.6}" fill="{fill}"/>'
    if shape == "triangle":
        return f'<polygon points="{cx},{cy - r} {cx - r},{cy + r * 0.8} {cx + r},{cy + r * 0.8}" fill="{fill}"/>'
    if shape == "diamond":
        return f'<polygon points="{cx},{cy - r} {cx + r},{cy} {cx},{cy + r} {cx - r},{cy}" fill="{fill}"/>'
    t = r * 0.35  # plus
    return (f'<path d="M{cx - t},{cy - r}h{2 * t}v{r - t}h{r - t}v{2 * t}h{t - r}v{r - t}h{-2 * t}v{t - r}'
            f'h{t - r}v{-2 * t}h{r - t}z" fill="{fill}"/>')


SHAPES = {"codex": "plus", "pi": "triangle", "opencode": "square", "fx": "diamond"}


def scatter(all_runs):
    w, h = 980, 820
    L, R, T, B = 130, 920, 200, 700
    xmin, xmax, ymin, ymax = 1.2, 5.5, 6, 17
    X = lambda c: L + (math.log(c) - math.log(xmin)) / (math.log(xmax) - math.log(xmin)) * (R - L)
    Y = lambda m: T + (m - ymin) / (ymax - ymin) * (B - T)  # faster runs sit higher
    by = {r["id"]: r for r in all_runs}
    body = [text(40, 56, "Cost and time per run", 24, 600),
            text(40, 84, "Higher is faster, further left is cheaper", 15, 400, MUTED)]
    legend = [("Pikachu (run 3)", "star", BLUE), ("Pikachu, earlier builds", "star", "#3d63b8"),
              ("Codex", "plus", "#8a8a8a"), ("Pi", "triangle", "#8a8a8a"), ("opencode", "square", "#8a8a8a"), ("fx", "diamond", "#8a8a8a")]
    for i, (name, shape, fill) in enumerate(legend):
        lx, ly = 40 + (i % 3) * 250, 124 + (i // 3) * 30
        body += [mark(shape, lx + 8, ly - 5, fill, 7), text(lx + 26, ly, name, 15, 400, "#ddd")]
    for m in range(6, 18, 2):
        body += [f'<line x1="{L - 6}" y1="{Y(m)}" x2="{L}" y2="{Y(m)}" stroke="#fff"/>',
                 text(L - 14, Y(m) + 5, f"{m} min", 14, 400, "#ddd", "end")]
    for c in (1.5, 2, 3, 4, 5):
        body += [f'<line x1="{X(c)}" y1="{B}" x2="{X(c)}" y2="{B + 6}" stroke="#fff"/>',
                 text(X(c), B + 28, f"${c:g}" if c != 1.5 else "$1.50", 14, 400, "#ddd", "middle")]
    body += [f'<line x1="{L}" y1="{T - 10}" x2="{L}" y2="{B}" stroke="#fff"/>',
             f'<line x1="{L}" y1="{B}" x2="{R}" y2="{B}" stroke="#fff"/>',
             text((L + R) / 2, B + 62, "Cost per run", 16, 400, anchor="middle"),
             f'<text transform="translate(44 {(T + B) / 2}) rotate(-90)" font-size="16" fill="{TEXT}" '
             f'text-anchor="middle">Time</text>']
    path = [by[k] for k in ("pikachu-run1", "pikachu-run2", "pikachu")]
    body.append(f'<polyline points="{" ".join(f"{X(r["cost"]):.1f},{Y(r["minutes"]):.1f}" for r in path)}" '
                f'fill="none" stroke="{BLUE}" stroke-width="2" stroke-dasharray="6 5"/>')
    for r, name in zip(path, ("run 1", "run 2", "run 3")):
        fill = BLUE if r["id"] == OURS else "#3d63b8"
        body += [mark("star", X(r["cost"]), Y(r["minutes"]), fill),
                 text(X(r["cost"]) + 18, Y(r["minutes"]) + 5, f"Pikachu {name}", 14, 600 if r["id"] == OURS else 400,
                      "#ddd")]
    for k, shape in SHAPES.items():
        r = by[k]
        body += [mark(shape, X(r["cost"]), Y(r["minutes"]), "#8a8a8a"),
                 text(X(r["cost"]) + 16, Y(r["minutes"]) + 5, r["label"] + (" (est.)" if r.get("cost_estimated") else ""),
                      14, 400, "#ddd")]
    return svg(w, h, body, card=True)


def main():
    data = json.loads((HERE / "results.json").read_text())["runs"]
    by = {r["id"]: r for r in data}
    runs = [by[k] for k in ORDER]
    OUT.mkdir(exist_ok=True)
    charts = {
        "table.svg": table(runs),
        "cost-and-input.svg": pair(runs, ("cost", "Cost per run", money, "cheaper"),
                                   ("input", "Input tokens", lambda r: tokens(r["input"]), "less input"),
                                   "Cost and input"),
        "time-and-requests.svg": pair(runs, ("minutes", "Time", lambda r: f"{r['minutes']:.1f} min", "faster"),
                                      ("requests", "Model requests", lambda r: str(r["requests"]), "fewer"),
                                      "Time and round trips"),
        "cost-vs-time.svg": scatter(data),
    }
    for name, body in charts.items():
        (OUT / name).write_text(body)
        print("wrote", OUT.relative_to(HERE) / name)


if __name__ == "__main__":
    main()
