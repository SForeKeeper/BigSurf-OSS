#!/usr/bin/env python3
"""Join complete WindowServer frame reports to verified transitions from window-churn/summary.py."""

import argparse
import json
from pathlib import Path
import re

NS = 1_000_000_000
FRAME_BUDGET_MS = 8.33
HEADER = re.compile(
    r"#428 frame stats ([\d.]+) s: commits (\d+) .*? enc ms [\d.]+ max ([\d.]+);"
    r".*? imports (\d+) ms ([\d.]+) max ([\d.]+) again (\d+)"
)


def records(path):
    """A live copy may stop inside an append. Consume only complete source lines."""
    with path.open(errors="replace") as stream:
        for line in stream:
            if line.endswith("\n") and line.strip():
                yield line.rstrip()


def metal_rows(path, pid):
    prefix = f"pid {pid} NVMTL: "
    previous = None
    for line in records(path):
        if line.startswith("{"):
            batch = json.loads(line)
            current = batch["inode"], batch["offset"]
            if previous and (current[0] != previous[0] or current[1] < previous[1]):
                yield None
            previous = current[0], batch["end_offset"]
            lines = batch["lines"]
        else:
            lines = (line,)
        for raw in lines:
            if raw.startswith(prefix):
                yield raw[len(prefix):]


def windows(path, pid):
    row = None
    for body in metal_rows(path, pid):
        if body is None:
            row = None
            continue
        match = HEADER.match(body)
        if match:
            seconds, commits, enc_max, count, total, maximum, again = match.groups()
            row = dict(elapsed_s=float(seconds), commits=int(commits), imports=int(count),
                       import_total_ms=float(total), import_max_ms=float(maximum),
                       again=int(again), max_encode_ms=float(enc_max), encode_surfaces_ms=None,
                       imports_in_slowest_encode=None)
            row["import_mean_ms"] = float(total) / int(count) if int(count) else None
        elif row is None:
            continue
        elif body.startswith("#1031 moderate #428 window:"):
            stamp = re.search(r"start_tick=(\d+) end_tick=(\d+)", body)
            if stamp:
                row.update(start_ns=int(stamp[1]), end_ns=int(stamp[2]), clock="exact Metal window")
        elif body.startswith("#428 frame stats nir:") and "end_ns" not in row:
            stamp = re.search(r"tick=(\d+)", body)
            if stamp:
                # This Intel target's Mach timebase is 1:1. The report tick follows
                # the header; its printed elapsed time is rounded to 0.1 second.
                end = int(stamp[1])
                row.update(start_ns=end - round(row["elapsed_s"] * NS), end_ns=end,
                           clock="NIR report tick and rounded elapsed time")
        elif body.startswith("#428 frame stats slowest encode:"):
            surface = re.search(r" surfaces ([\d.]+) \((\d+) imports\)", body)
            if surface:
                row.update(encode_surfaces_ms=float(surface[1]), imports_in_slowest_encode=int(surface[2]))
        elif body.startswith("#428 frame stats sampler variants:"):
            # This line closes the report after the optional encode attribution.
            if "end_ns" in row:
                yield row
            row = None


def describe(rows):
    nonzero = [r for r in rows if r["imports"]]
    n = sum(r["imports"] for r in nonzero)
    surfaces = [r["encode_surfaces_ms"] for r in nonzero if r["encode_surfaces_ms"] is not None]
    return dict(complete_windows=len(rows), zero_import_windows=len(rows) - len(nonzero),
                nonzero_import_windows=len(nonzero), imports=n,
                import_mean_ms=sum(r["import_total_ms"] for r in nonzero) / n if n else None,
                import_max_ms=max((r["import_max_ms"] for r in nonzero), default=None),
                windows_mean_above_1ms=sum(r["import_mean_ms"] > 1 for r in nonzero),
                windows_max_above_5ms=sum(r["import_max_ms"] > 5 for r in nonzero),
                max_encode_ms=max((r["max_encode_ms"] for r in rows), default=None),
                windows_encode_above_budget=sum(r["max_encode_ms"] > FRAME_BUDGET_MS for r in rows),
                nonzero_windows_max_encode_surfaces_ms=max(surfaces, default=None),
                nonzero_windows_surfaces_above_budget=sum(v > FRAME_BUDGET_MS for v in surfaces),
                nonzero_windows_missing_surface_time=len(nonzero) - len(surfaces))


def reduce(directory, metal, confirmed):
    run = json.loads((directory / "run.json").read_text())
    state = json.loads((directory / "state.json").read_text())
    start = state["start_ns"]
    end = min(state["deadline_ns"], state["tick_ns"])
    actions = [json.loads(line) for line in records(confirmed)]
    rows = []
    for row in windows(metal, run["ws_pid"]):
        if not start <= row["start_ns"] <= row["end_ns"] <= end:
            continue
        overlapping = [a for a in actions if a["start_ns"] < row["end_ns"] and a["end_ns"] > row["start_ns"]]
        row.update(verified_actions=len(overlapping),
                   verified_apps=sorted({a["app"] for a in overlapping if a.get("app")}),
                   use_start_s=(row["start_ns"] - start) / NS, use_end_s=(row["end_ns"] - start) / NS)
        rows.append(row)
    return dict(boot=run["boot"], windowserver_pid=run["ws_pid"], start_ns=start, end_ns=end,
                frame_budget_ms=FRAME_BUDGET_MS, all_complete=describe(rows),
                verified_overlap=describe([r for r in rows if r["verified_actions"]]), windows=rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--metal", type=Path, required=True)
    parser.add_argument("--confirmed-jsonl", type=Path, required=True)
    args = parser.parse_args()
    print(json.dumps(reduce(args.directory, args.metal, args.confirmed_jsonl), indent=2))


if __name__ == "__main__":
    main()
