#!/usr/bin/env python3
"""Summarize confirmed window transitions by monotonic block, preserving partial runs and focus evidence."""

import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path

NS = 1_000_000_000


def load(path):
    return json.loads(path.read_bytes())


def summary(directory, confirmed_jsonl=None):
    state = load(directory / "state.json")
    first = state["start_ns"]
    deadline = state["deadline_ns"]
    lower = min(deadline, state["tick_ns"])
    rows = [
        json.loads(line)
        for line in (directory / "workload.jsonl").read_text().splitlines()
        if line
    ]
    events = [
        row
        for row in rows
        if first <= row["start_ns"] < deadline and row.get("phase") != "cleanup"
    ]
    verified = []
    failures = Counter()
    switches = []
    relaunches = []
    closed = defaultdict(set)
    acquired = {}
    by_action = Counter()
    apps = defaultdict(Counter)
    matched = []
    for row in events:
        action = row["action"]
        if not row["success"]:
            failures[action] += 1
            if action == "matched_scene":
                matched.append(
                    {
                        "cycle": row["cycle"],
                        "confirmed": row.get("confirmed", []),
                        "complete": False,
                    }
                )
            continue
        if action == "matched_scene":
            matched.append(
                {
                    "cycle": row["cycle"],
                    "confirmed": row.get("confirmed", []),
                    "complete": True,
                    "windows": row.get("windows", []),
                }
            )
            continue
        name = row.get("app")
        pid = row.get("pid")
        before, after = row.get("before"), row.get("after")
        if action == "focus":
            if (
                not isinstance(before, int)
                or before <= 0
                or before == after
                or after != pid
            ):
                continue
            switches.append(
                {
                    "tick_ns": row["end_ns"],
                    "from_pid": before,
                    "to_pid": after,
                    "window": row.get("window_id"),
                    "app": name,
                    "cycle": row["cycle"],
                }
            )
        elif action == "quit":
            if before is None or after != []:
                continue
            closed[name].add(pid)
        elif action == "launch":
            if not after:
                continue
            if closed[name] and pid not in closed[name]:
                relaunches.append(
                    {
                        "tick_ns": row["end_ns"],
                        "app": name,
                        "new_pid": pid,
                        "previously_quit_pids": sorted(closed[name]),
                    }
                )
                closed[name].clear()
            acquired[pid] = name
        elif action == "close" and (not before or not set(before) - set(after)):
            continue
        elif action == "new" and (not after or not set(after) - set(before)):
            continue
        elif action == "cycle" and (not after or after[0] == row.get("window_id")):
            continue
        elif action in ("move", "resize") and before == after:
            continue
        verified.append(row)
        by_action[action] += 1
        apps[name][action] += 1
    # A span between two receipts is not evidence that the intervening time contained a successful action.
    # Minute and block coverage expose long gaps without equating process lifetime with productive time.
    mins = Counter((r["end_ns"] - first) // (60 * NS) for r in verified)
    blocks = []
    for i in range(max(0, (lower - first) // (300 * NS)) + 1):
        group = [r for r in verified if i == (r["end_ns"] - first) // (300 * NS)]
        blocks.append(
            {
                "cycle": i,
                "confirmed": len(group),
                "actions": dict(Counter(r["action"] for r in group)),
                "apps": sorted({r["app"] for r in group}),
            }
        )
    points = sorted(
        [first, lower, *(r["end_ns"] for r in verified if r["end_ns"] <= lower)]
    )
    maximum_gap = max(((b - a) / NS for a, b in zip(points, points[1:])), default=0)
    cleanup = [
        r
        for r in rows
        if r["phase"] == "cleanup" and r["action"] == "quit" and r["success"]
    ]
    answer = dict(
        status=state["status"],
        reason=state.get("reason"),
        start_ns=first,
        deadline_ns=deadline,
        programmed_active_seconds=(deadline - first) / NS,
        elapsed_active_seconds=(lower - first) / NS,
        tail_seconds=(state["tail_end_ns"] - deadline) / NS,
        verified_transition_span_s=(verified[-1]["end_ns"] - verified[0]["start_ns"])
        / NS
        if verified
        else 0,
        verified_action_seconds=sum(
            (r["end_ns"] - r["start_ns"]) / NS for r in verified
        ),
        largest_gap_between_confirmed_transitions_s=maximum_gap,
        minutes_with_confirmed_transitions=len(mins),
        minutes=dict(sorted(mins.items())),
        completed_events=dict(by_action),
        attempt_refusals=dict(failures),
        processes_started=len(acquired),
        per_app={app: dict(counts) for app, counts in apps.items()},
        explicit_cross_pid_focus=len(switches),
        relaunches=relaunches,
        matched=matched,
        blocks=blocks,
        cleanup_quits=len(cleanup),
        remaining_owned=load(directory / "owned.json"),
    )
    if confirmed_jsonl is not None:
        # Keep each real operation's bounds for joining sampled display or import data.
        # Multiple identifiers or a differing frame can distinguish two nominally equal scenes.
        with confirmed_jsonl.open("w") as output:
            for row in verified:
                print(json.dumps(row, separators=(",", ":")), file=output)
    return answer


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument(
        "--confirmed-jsonl",
        type=Path,
        help="export verified changes with native monotonic bounds",
    )
    args = parser.parse_args()
    print(json.dumps(summary(args.directory, args.confirmed_jsonl), indent=2))
