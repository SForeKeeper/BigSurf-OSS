#!/usr/bin/env python3
"""Exercise disposable macOS windows on one leased internal-panel session. Run in the console user's launchd domain."""

import argparse
from collections import Counter
import json
import os
from pathlib import Path
import random
import subprocess
import time

NS = 1_000_000_000
BUNDLES = {
    "TextEdit": "com.apple.TextEdit",
    "Preview": "com.apple.Preview",
    "Chess": "com.apple.Chess",
    "Calculator": "com.apple.calculator",
    "Dictionary": "com.apple.Dictionary",
    "Maps": "com.apple.Maps",
}
DOCUMENTS = {"TextEdit": ".txt", "Preview": ".pdf"}


def clock():
    return time.clock_gettime_ns(time.CLOCK_UPTIME_RAW)


def dump(path, value):
    tmp = path.with_name(path.name + ".new")
    tmp.write_text(json.dumps(value, sort_keys=True) + "\n")
    os.replace(tmp, path)


def command(args, limit=6):
    p = subprocess.run(list(map(str, args)), capture_output=True, timeout=limit)
    if p.returncode:
        raise ValueError((p.stdout or p.stderr).decode(errors="replace")[-350:])
    return p.stdout.decode()


class Desktop:
    def __init__(self, appctl):
        self.appctl = appctl
        self.agent = (
            Path.home() / "Applications/BigSurfGUI.app/Contents/MacOS/BigSurfGUI"
        )

    def gui(self, *args):
        r = json.loads(command([self.agent, *args], 12))
        if not r.get("ok"):
            raise ValueError(r.get("error", "GUI operation refused"))
        return r

    def apps(self):
        return {r["pid"]: r for r in self.gui("apps")["apps"]}

    def windows(self):
        return [
            w
            for w in self.gui("windows")["windows"]
            if w["layer"] == 0
            and w["onscreen"]
            and w["alpha"] > 0.1
            and w["frame"][2] >= 130
            and w["frame"][3] >= 90
        ]

    def birth(self, pid):
        return command(["/bin/ps", "-p", pid, "-o", "lstart="]).strip()

    def launch(self, name, files):
        return json.loads(command([self.appctl, "launch", BUNDLES[name], *files], 12))

    def activate(self, pid):
        command([self.appctl, "activate", pid])
        for _ in range(12):
            r = self.gui("ax", "front", "1")
            if r.get("pid") == pid:
                return
            time.sleep(0.12)
        raise ValueError("AX did not confirm requested foreground PID")

    def mode(self):
        lines = command(["/Users/Shared/bigsurf-vrr/setmode", "displays"]).splitlines()
        heads = [
            line for line in lines if line.startswith("display ") and " main " in line
        ]
        if len(heads) != 1 or "builtin 1" not in heads[0] or " main 1 " not in heads[0]:
            raise InterruptedError("expected one built-in main display")
        if "'AC Power'" not in command(["/usr/bin/pmset", "-g", "batt"]):
            raise InterruptedError("AC changed")
        s = self.gui("status")
        if s.get("locked", True) or not s.get("accessibility"):
            raise InterruptedError("console locked or accessibility unavailable")
        return tuple(s["points"])


class Workload:
    def __init__(self, directory, desktop, run):
        self.d = directory
        self.api = desktop
        self.run = run
        self.rng = random.Random(run["seed"])
        self.owned = {}
        self.counts = Counter()
        self.failures = Counter()
        self.refused_closes = set()
        self.documents = 0
        self.cycle = -1
        self.phase = "preparation"
        self.size = (1440, 960)
        self.original_front = None
        self.start = None
        self.deadline = None
        self.tail = None
        self.original_birth = None

    def state(self, status, **extra):
        dump(
            self.d / "state.json",
            dict(
                status=status,
                start_ns=self.start,
                deadline_ns=self.deadline,
                tail_end_ns=self.tail,
                tick_ns=clock(),
                cycle=self.cycle,
                phase=self.phase,
                counts=self.counts,
                failures=self.failures,
                **extra,
            ),
        )

    def event(self, action, begin, ok, **detail):
        row = dict(
            start_ns=begin,
            end_ns=clock(),
            phase=self.phase,
            cycle=self.cycle,
            action=action,
            success=ok,
            **detail,
        )
        with (self.d / "workload.jsonl").open("a") as f:
            f.write(json.dumps(row, separators=(",", ":")) + "\n")
        (self.counts if ok else self.failures)[action] += 1

    def guard(self):
        lease = json.loads(Path("/Users/Shared/bigsurf-lease.json").read_text())
        if lease != self.run["lease"] or (self.d / "cancel").exists():
            raise InterruptedError("cancelled or lease changed")
        if (
            command(["/usr/sbin/sysctl", "-n", "kern.bootsessionuuid"]).strip()
            != self.run["boot"]
        ):
            raise InterruptedError("boot changed")
        if (
            int(command(["/usr/bin/pgrep", "-x", "WindowServer"]).strip())
            != self.run["ws_pid"]
        ):
            raise InterruptedError("WindowServer changed")
        self.size = self.api.mode()

    def identity(self, pid):
        r = self.owned.get(pid)
        if not r or self.api.birth(pid) != r["birth"]:
            raise ValueError("owned process exited or identity changed")
        return r

    def store(self):
        dump(self.d / "owned.json", self.owned)

    def prune(self):
        apps = self.api.apps()
        gone = [
            p
            for p in self.owned
            if p not in apps or apps[p]["bundle_id"] != self.owned[p]["bundle"]
        ]
        for p in gone:
            self.owned.pop(p)
        if gone:
            self.store()

    def create(self, name):
        # A singleton may ignore the new-instance hint and return an owner PID.
        # Take the census before LaunchServices can change the desktop.
        prior = self.api.apps()
        if name not in ("TextEdit", "Preview", "Chess") and any(
            r["bundle_id"] == BUNDLES[name] for r in prior.values()
        ):
            raise ValueError("singleton has an existing instance")
        files = []
        if name in DOCUMENTS:
            for _ in range(2):
                self.documents += 1
                suffix = DOCUMENTS[name]
                f = (
                    self.d
                    / "documents"
                    / f"work-{self.run['nonce'][:8]}-{self.documents:04d}{suffix}"
                )
                if suffix == ".pdf":
                    f.write_bytes((self.d / "fixture.pdf").read_bytes())
                else:
                    f.write_text(
                        f"Window lifecycle sample {self.documents}\n"
                        + "A disposable document for the current observation.\n" * 30
                    )
                files.append(f)
        begun = clock()
        r = self.api.launch(name, files)
        pid = r["pid"]
        if pid in prior or pid in self.initial or r.get("bundle") != BUNDLES[name]:
            raise ValueError("LaunchServices reused an existing process")
        self.owned[pid] = dict(name=name, bundle=r["bundle"], birth=self.api.birth(pid))
        self.store()
        for _ in range(15):
            windows = [w for w in self.api.windows() if w["pid"] == pid]
            if windows:
                break
            time.sleep(0.12)
        if not windows:
            raise ValueError("new owned process has no visible window")
        self.event(
            "launch",
            begun,
            True,
            app=name,
            pid=pid,
            window_id=windows[0]["id"],
            after=[w["id"] for w in windows],
        )
        return pid

    def windows_of(self, pid):
        return [w for w in self.api.windows() if w["pid"] == pid]

    def focus(self, pid):
        app = self.identity(pid)["name"]
        a = clock()
        prior = self.api.gui("ax", "front", "1").get("pid")
        self.api.activate(pid)
        windows = self.windows_of(pid)
        if not windows:
            raise ValueError("focused owned process has no visible window")
        self.event(
            "focus",
            a,
            True,
            app=app,
            pid=pid,
            window_id=windows[0]["id"],
            before=prior,
            after=pid,
        )
        return windows[0]

    def act(self, pid, action):
        name = self.identity(pid)["name"]
        if action == "focus":
            self.focus(pid)
            return
        w = self.focus(pid)
        before = self.windows_of(pid)
        old = {v["id"] for v in before}
        a = clock()
        if action == "close":
            target = (pid, w["id"])
            # Activating an app can bring a different window forward than step() saw.
            if target in self.refused_closes:
                return
            try:
                self.api.gui("close-window", str(pid))
            except ValueError:
                self.refused_closes.add(target)
                raise
            time.sleep(0.18)
            value = [v["id"] for v in self.windows_of(pid)]
            if w["id"] in value or not old - set(value):
                self.refused_closes.add(target)
                raise ValueError("target window remained after AXCloseButton")
        elif action in ("new", "cycle"):
            # Chess's Command-N opens a Start a New Game? sheet on the board.
            if action == "new" and name != "TextEdit":
                raise ValueError("no document-window shortcut for application")
            if action == "cycle" and len(before) < 2:
                raise ValueError("only one window to cycle")
            self.api.gui(
                "--app", str(pid), "key", "45" if action == "new" else "50", "cmd"
            )
            time.sleep(0.23)
            after = self.windows_of(pid)
            value = [v["id"] for v in after]
            if action == "new" and not set(value) - old:
                raise ValueError("no new window appeared")
            if action == "cycle" and (not after or after[0]["id"] == w["id"]):
                raise ValueError("window order did not change")
        elif action in ("move", "resize"):
            x, y, width, height = w["frame"]
            sw, sh = self.size
            dx = self.rng.choice((-110, -65, 60, 100))
            dy = self.rng.choice((-60, -35, 45, 75))
            if action == "move":
                sx, sy = int(x + min(width * 0.57, width - 75)), int(y + 12)
            else:
                sx, sy = int(x + width - 3), int(y + height - 3)
            ex, ey = min(sw - 6, max(8, sx + dx)), min(sh - 8, max(28, sy + dy))

            def covers(v):
                xx, yy, ww, hh = v["frame"]
                return xx <= sx < xx + ww and yy <= sy < yy + hh

            hit = next((v for v in self.api.windows() if covers(v)), None)
            if (
                not hit
                or hit["id"] != w["id"]
                or not 5 < sx < sw - 2
                or not 24 < sy < sh - 2
            ):
                raise ValueError("window drag origin outside unobstructed target")
            self.api.gui(
                "--app", str(pid), "drag", str(sx), str(sy), str(ex), str(ey), "10", "8"
            )
            after = next((v for v in self.windows_of(pid) if v["id"] == w["id"]), None)
            if not after or after["frame"] == w["frame"]:
                raise ValueError("window geometry unchanged")
            value = after["frame"]
            old = w["frame"]
        else:
            raise ValueError("unknown action")
        self.event(
            action,
            a,
            True,
            app=name,
            pid=pid,
            window_id=w["id"],
            before=sorted(old) if isinstance(old, set) else old,
            after=value,
        )

    def attempt(self, action, fn):
        a = clock()
        try:
            fn()
            return True
        except (
            ValueError,
            RuntimeError,
            subprocess.SubprocessError,
            OSError,
            KeyError,
        ) as e:
            self.event(action, a, False, reason=str(e)[:380])
            return False

    def owned_instance(self, name):
        return next(
            (pid for pid, app in self.owned.items() if app["name"] == name), None
        )

    def matched(self):
        self.phase = "matched"
        confirmed = []
        # Record the actual tuple. A fallback can keep the desktop active, but it changes
        # the app population that a later block can legitimately be compared with.
        for name in (
            "TextEdit",
            "Preview",
            "Chess",
            "Calculator",
            "Dictionary",
            "Maps",
        ):
            if len(confirmed) == 3:
                break
            pid = self.owned_instance(name)
            if pid is None:
                self.attempt("launch", lambda: self.create(name))
                pid = self.owned_instance(name)
            if pid is not None and self.attempt(
                "matched_focus", lambda: self.focus(pid)
            ):
                confirmed.append(name)
        self.matched_names = confirmed
        self.event(
            "matched_scene",
            clock(),
            len(confirmed) == 3,
            confirmed=confirmed,
            requested=["TextEdit", "Preview", "Chess"],
            windows=[
                {
                    "app": self.owned[w["pid"]]["name"],
                    "pid": w["pid"],
                    "id": w["id"],
                    "frame": w["frame"],
                }
                for w in self.api.windows()
                if w["pid"] in self.owned
            ],
        )

    def step(self):
        self.prune()
        windows = self.api.windows()
        ids = list(self.owned)
        visible = [w["pid"] for w in windows if w["pid"] in self.owned]
        names = {v["name"] for v in self.owned.values()}
        available = [s for s in BUNDLES if s not in names]
        if len(ids) < 3 or (len(ids) < 6 and available and self.rng.random() < 0.27):
            name = self.rng.choice(available or ["TextEdit", "Preview"])
            self.attempt("launch", lambda: self.create(name))
            return
        observable = list(dict.fromkeys(visible))
        if not observable:
            if ids:
                self.attempt("quit", lambda: self.retire(ids[0]))
            else:
                self.attempt("launch", lambda: self.create("TextEdit"))
            return
        if len(visible) > 12:
            which = "close"
        else:
            weights = {
                "overlap": [12, 9, 6, 27, 23, 10, 5],
                "swap": [34, 8, 22, 12, 8, 9, 4],
                "lifecycle": [12, 19, 5, 8, 8, 27, 18],
            }[self.phase]
            which = self.rng.choices(
                ["focus", "new", "cycle", "move", "resize", "close", "quit"],
                weights=weights,
            )[0]
        pool = observable
        if which == "new":
            pool = [p for p in pool if self.owned[p]["name"] == "TextEdit"]
        elif which == "close" and self.refused_closes:
            # A close button may accept a press while its window stays open. Switch to
            # another target instead of spending each step waiting on that same window.
            front_windows = {w["pid"]: w["id"] for w in reversed(windows)}
            pool = [p for p in pool if (p, front_windows[p]) not in self.refused_closes]
        elif which == "cycle":
            pool = [p for p in pool if visible.count(p) > 1]
        elif which == "quit":
            pool = ids if len(ids) > 3 else []
        if not pool:
            which = "focus"
        if which == "focus":
            # Stage Manager can park every application except the front one. A swap may
            # target a parked owned process; focus() verifies its AX PID and CG window.
            front = self.api.gui("ax", "front", "1").get("pid")
            pool = [p for p in ids if p != front] or ids
        pid = self.rng.choice(pool)
        self.attempt(
            which, lambda: self.retire(pid) if which == "quit" else self.act(pid, which)
        )

    def retire(self, pid):
        app = self.identity(pid)["name"]
        a = clock()
        before = [w["id"] for w in self.windows_of(pid)]
        self.api.gui("quit", str(pid), "3")
        if pid in self.api.apps():
            raise ValueError("owned instance declined normal quit")
        self.owned.pop(pid)
        self.store()
        self.event("quit", a, True, app=app, pid=pid, before=before, after=[])

    def execute(self, duration, tail):
        self.guard()
        self.initial = set(self.api.apps())
        self.original_front = self.api.gui("ax", "front", "1").get("pid")
        if self.original_front in self.initial:
            self.original_birth = self.api.birth(self.original_front)
        dump(
            self.d / "initial.json",
            {
                "pids": sorted(self.initial),
                "foreground": self.original_front,
                "window_ids": [w["id"] for w in self.api.windows()],
            },
        )
        self.start = clock()
        self.deadline = self.start + int(duration * NS)
        self.tail = self.deadline + int(tail * NS)
        self.state("running")
        status = "done"
        message = ""
        try:
            while clock() < self.deadline:
                try:
                    self.guard()
                    cycle = int((clock() - self.start) // (300 * NS))
                    if cycle != self.cycle:
                        self.cycle = cycle
                        self.refused_closes.clear()
                        self.prune()
                        self.matched()
                        matched_step = 0
                    offset = (clock() - self.start) / NS - 300 * cycle
                    if offset < 48:
                        self.phase = "matched"
                        order = (
                            "TextEdit",
                            "Preview",
                            "Chess",
                            "Preview",
                            "TextEdit",
                            "Chess",
                        )
                        name = order[matched_step % len(order)]
                        matched_step += 1
                        subjects = [
                            p for p, r in self.owned.items() if r["name"] == name
                        ]
                        if not subjects and self.matched_names:
                            replacement = self.matched_names[
                                (matched_step - 1) % len(self.matched_names)
                            ]
                            subjects = [
                                p
                                for p, r in self.owned.items()
                                if r["name"] == replacement
                            ]
                        if subjects:
                            self.attempt(
                                "matched_focus", lambda: self.focus(subjects[0])
                            )
                        self.state("running", matched_step=matched_step)
                    else:
                        self.phase = ["overlap", "swap", "lifecycle"][
                            int(offset // 45) % 3
                        ]
                        self.step()
                        self.state("running")
                except InterruptedError:
                    raise
                except (
                    ValueError,
                    RuntimeError,
                    subprocess.SubprocessError,
                    OSError,
                    KeyError,
                ) as error:
                    self.event("desktop_read", clock(), False, reason=str(error)[:380])
                    self.state("running", read_error=str(error)[:200])
                left = max(0, (self.deadline - clock()) / NS)
                time.sleep(min(left, self.rng.uniform(2.8, 6.2)))
        except (Exception, KeyboardInterrupt) as e:
            status = "failed"
            message = repr(e)
        finally:
            self.phase = "cleanup"
            try:
                current = json.loads(
                    Path("/Users/Shared/bigsurf-lease.json").read_text()
                )
                if current == self.run["lease"] and not self.api.gui("status").get(
                    "locked", True
                ):
                    for p in list(self.owned):
                        self.attempt("cleanup_quit", lambda p=p: self.retire(p))
                    if (
                        self.original_front in self.api.apps()
                        and self.api.birth(self.original_front) == self.original_birth
                    ):
                        self.attempt(
                            "restore_focus",
                            lambda: self.api.activate(self.original_front),
                        )
            except Exception as e:
                self.event("cleanup", clock(), False, reason=str(e))
        self.phase = "tail"
        self.state("tail" if status == "done" else status, reason=message)
        while status == "done" and clock() < self.tail:
            if (self.d / "cancel").exists():
                status = "stopped"
                break
            time.sleep(min(3, max(0, (self.tail - clock()) / NS)))
        self.state(status, reason=message)
        return 0 if status == "done" else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("directory", type=Path)
    ap.add_argument("--app-control", type=Path, required=True)
    ap.add_argument("--duration-seconds", type=int, default=3600)
    ap.add_argument("--tail-seconds", type=int, default=300)
    ap.add_argument("--seed", type=int)
    a = ap.parse_args()
    d = a.directory.resolve()
    r = json.loads((d / "run.json").read_text())
    if not 1 <= a.duration_seconds <= 7200 or not 0 <= a.tail_seconds <= 600:
        ap.error("duration or tail out of range")
    if a.seed is not None:
        r["seed"] = a.seed
    if (d / "workload.jsonl").exists() or (d / "owned.json").exists():
        raise SystemExit("fresh run directory required")
    (d / "documents").mkdir(exist_ok=False)
    return Workload(d, Desktop(a.app_control), r).execute(
        a.duration_seconds, a.tail_seconds
    )


if __name__ == "__main__":
    raise SystemExit(main())
