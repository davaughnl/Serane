#!/usr/bin/env python3
"""Copy each run's raw logs and its output into this folder, with private data removed.

This is how logs/ and outputs/ were made. It reads the runs' original files on the machine that ran them,
so it is not needed to check the results: analyze.py and charts.py work from logs/ and outputs/ alone.

What is removed, and nothing else: encrypted reasoning blobs, account, user and credential ids, prompt
sections about the user's other projects (Codex's memory summary, approved command list and skill
listing), the home folder path and the user name. Every other byte of each record is kept, so fx's per-record crc fields no longer match.
"""
import json
import re
import shutil
import sqlite3
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
HOME = Path.home()
USER = HOME.name
# The user name and each of its parts ("first_last" gives first, last), in any case.
NAME = re.compile("|".join(re.escape(n) for n in sorted({USER, *re.split(r"[_.-]", USER)}, key=len, reverse=True)
                           if len(n) > 2), re.I)
WT = HOME / ".codex/worktrees"

FX = ["yhR7-0Zzgs9A", "u4hym13v07qv", "o_isafRuRtgu", "7kOc9Z8retM3", "XdKP0XCei8-3", "WXUKJYFaP_14"]
# Pi names a session folder after its working directory, with "/" turned into "-".
PI = HOME / ".pi/agent/sessions" / ("--" + str(WT / "pi-test-3/ax").strip("/").replace("/", "-") + "--")

# Each run: log files to copy (name in logs/<run>/, source), and where its output is.
RUNS = {
    "codex": {
        "logs": [("rollout.jsonl", HOME / ".codex/sessions/2026/12/16/"
                  "rollout-2026-12-16T23-40-44-01a2824d-75dc-7e72-96ae-3e2cecc5b82f.jsonl")],
        "output": ("dir", WT / "pikachu-comparison-codex/ax", ["sdk", "website"]),
    },
    "pikachu": {
        "logs": [("session.jsonl", HOME / ".pikachu/sessions/20261217-054044-ae0ec98b.jsonl")],
        "usage": "4c1d4918af035fe672aedcb2deeed89b",
        "output": ("git", WT / "pikachu-test-3/ax", ["sdk", "site"], "f967820", "47569c2"),
    },
    "pikachu-run1": {
        "logs": [("session.jsonl", HOME / ".pikachu/sessions/20261217-020135-e08018c8.jsonl")],
        "usage": "707df45cfbc11a0ecd20fab8a750c684",
    },
    "pikachu-run2": {
        "logs": [("session.jsonl", HOME / ".pikachu/sessions/20261217-040109-f0263bc4.jsonl")],
        "usage": "d9c1efa7b71aca6e3f7326234f25ab82",
    },
    "pi": {
        "logs": [("session.jsonl", next(PI.glob("*.jsonl"), PI / "missing.jsonl"))],
        "output": ("dir", WT / "pi-test-3/ax", ["sdk", "site"]),
    },
    "opencode": {
        "opencode": "ses_d7bf07175ffepWr6a2iO0elVUM",
        "output": ("dir", WT / "opencode-test-3/ax", ["sdk", "site"]),
    },
    "fx": {
        "logs": [(f"{i}.jsonl", HOME / f".fx/sessions/v2/{i}/log.jsonl") for i in FX],
        "output": ("dir", WT / "fx-test-3/ax", ["sdk", "site"]),
    },
}

DROP = {"encrypted_content", "creator_user_id", "creator_account_id", "credentialID", "account_id",
        "accountId", "user_id", "email", "approved_command_prefixes", "host_skills"}
EMAIL = re.compile(r"[\w.+-]+@(?:gmail|googlemail|yahoo|outlook|hotmail|icloud|me|proton|protonmail)\.\w+")
LEAK = re.compile(r"supabase\.co|sk-[A-Za-z0-9]{20}|cred_[A-Za-z0-9]{10}|user-[A-Za-z0-9]{20}|"
                  r"@gmail|Bearer [A-Za-z0-9._-]{20}|(?i:" + NAME.pattern + ")")
TEXT = {".ts", ".js", ".mjs", ".cjs", ".json", ".md", ".html", ".css", ".svg", ".txt", ".yml", ".yaml"}
SKIP = {"node_modules", "dist", ".DS_Store", "package-lock.json"}


# Prompt sections that describe the user's other projects or installed skills: (start, end) markers,
# end None meaning the rest of the text.
SECTIONS = [("## Memory\n", None), ("MEMORY_SUMMARY", None), ("## Approved command prefixes", None),
            ("<skills_instructions>", "</skills_instructions>"), ("<available_skills>", "</available_skills>")]


def scrub(s):
    for start, end in SECTIONS:
        i = s.find(start)
        if i < 0:
            continue
        j = s.find(end, i) + len(end) if end and end in s[i:] else len(s)
        name = start.strip("#\n <>")
        s = s[:i] + f"[removed: {name} section, about other projects or installed skills]" + s[j:]
    return NAME.sub("user", EMAIL.sub("[email]", s.replace(str(HOME), "~")))


def clean(v):
    if isinstance(v, dict):
        return {k: "[removed]" if k in DROP else clean(x) for k, x in v.items()}
    if isinstance(v, list):
        return [clean(x) for x in v]
    return scrub(v) if isinstance(v, str) else v


def write_jsonl(path, records):
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w") as f:
        for r in records:
            f.write(json.dumps(clean(r), ensure_ascii=False) + "\n")


def read_jsonl(path):
    return [json.loads(line) for line in open(path) if line.strip()]


def opencode_records(session):
    db = sqlite3.connect(f"file:{HOME}/.local/share/opencode/opencode.db?mode=ro", uri=True)
    db.row_factory = sqlite3.Row
    meta = dict(db.execute("select * from session_v2 where id=?", (session,)).fetchone())
    rows = lambda table, order: [
        {"type": r["type"], "time_created": r["time_created"], "data": json.loads(r["data"])}
        for r in db.execute(f"select type, time_created, data from {table} where session_id=? order by {order}",
                            (session,))]
    return meta, rows("session_message", "seq"), rows("session_part", "time_created, ordinal")


def copy_output(run, spec):
    out = HERE / "outputs" / run
    shutil.rmtree(out, ignore_errors=True)
    kind, repo, folders = spec[0], spec[1], spec[2]
    if kind == "git":
        base, head = spec[3], spec[4]
        names = subprocess.run(["git", "-C", repo, "diff", "--name-only", base, head, "--", *folders],
                               capture_output=True, text=True, check=True).stdout.split()
        files = {n: subprocess.run(["git", "-C", repo, "show", f"{head}:{n}"], capture_output=True,
                                   text=True, check=True).stdout for n in names}
    else:
        files = {}
        for folder in folders:
            for p in sorted((repo / folder).rglob("*")):
                if p.is_file() and not SKIP & set(p.relative_to(repo).parts):
                    files[str(p.relative_to(repo))] = p.read_text(errors="replace") if p.suffix in TEXT else None
    for name, text in files.items():
        if text is None or Path(name).name in SKIP or Path(name).suffix not in TEXT:
            continue
        dest = out / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(NAME.sub("user", text.replace(str(HOME), "~")))


def collect(run, spec):
    logs = HERE / "logs" / run
    shutil.rmtree(logs, ignore_errors=True)
    for name, src in spec.get("logs", []):
        write_jsonl(logs / name, read_jsonl(src))
    if "usage" in spec:
        rows = [r for r in read_jsonl(HOME / ".pikachu/usage.jsonl") if r.get("session") == spec["usage"]]
        write_jsonl(logs / "usage.jsonl", rows)
    if "opencode" in spec:
        meta, messages, parts = opencode_records(spec["opencode"])
        write_jsonl(logs / "session.jsonl", [meta])
        write_jsonl(logs / "messages.jsonl", messages)
        write_jsonl(logs / "parts.jsonl", parts)
    if "output" in spec:
        copy_output(run, spec["output"])


def check_leaks():
    bad = []
    for p in [*(HERE / "logs").rglob("*"), *(HERE / "outputs").rglob("*")]:
        if p.is_file():
            bad += [f"{p.relative_to(HERE)}: {m}" for m in set(LEAK.findall(p.read_text()))]
    return bad


def main():
    for run, spec in RUNS.items():
        collect(run, spec)
        print("collected", run)
    bad = check_leaks()
    if bad:
        sys.exit("private data left in logs:\n" + "\n".join(bad))


if __name__ == "__main__":
    main()
