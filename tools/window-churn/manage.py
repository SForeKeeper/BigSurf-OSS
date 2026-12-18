#!/usr/bin/env python3
"""Start, inspect or cancel a bounded disposable-window workload in the current macOS console session."""

import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import tempfile
import threading
import time
import uuid

HERE = Path(__file__).resolve().parent
LEASE = Path("/Users/Shared/bigsurf-lease.json")
GUI = Path.home() / "Applications/BigSurfGUI.app/Contents/MacOS/BigSurfGUI"


def store(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n")


def collect_text(*args):
    return subprocess.check_output(args, text=True, timeout=12).strip()


def prepare(directory, holder, boot, pid, seed, seconds, tail, require_frame_reports=False):
    if not 1 <= seconds <= 7200 or not 0 <= tail <= 600:
        raise ValueError("active duration must be 1–7200 seconds, tail 0–600 seconds")
    lease = json.loads(LEASE.read_text())
    if lease.get("holder") != holder:
        raise ValueError("the named holder must already own the Surface lease")
    if collect_text("/usr/sbin/sysctl", "-n", "kern.bootsessionuuid") != boot:
        raise ValueError("the expected boot changed")
    if collect_text("/usr/bin/pgrep", "-x", "WindowServer") != str(pid):
        raise ValueError("the expected WindowServer changed")
    # Frame reports require the producer in this boot. Activity, CPU and memory can be measured independently.
    args = collect_text("/usr/sbin/sysctl", "-n", "kern.bootargs").split()
    stats = [t for t in args if t.partition("=")[0] == "bigsurf-gpu-stats"] == ["bigsurf-gpu-stats=1"]
    if require_frame_reports and not stats:
        raise ValueError("frame reports require bigsurf-gpu-stats=1 in the running boot; see tools/window-churn/README.md")
    gui = json.loads(collect_text(str(GUI), "status"))
    if gui.get("locked", True) or not gui.get("accessibility"):
        raise ValueError("the logged-in GUI needs its existing accessibility grant")
    directory.mkdir(parents=True, exist_ok=False, mode=0o700)
    nonce = uuid.uuid4().hex
    label = "org.bigsurf.window-churn." + nonce
    program = directory / "app-control"
    with tempfile.TemporaryDirectory(prefix="bigsurf-window-churn-") as temp:
        subprocess.run(
            [
                "/usr/bin/xcrun",
                "swiftc",
                "-O",
                str(HERE / "AppControl.swift"),
                "-o",
                str(program),
            ],
            env={**os.environ, "TMPDIR": temp},
            check=True,
        )
    subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", program], check=True)
    for name in ("run.py", "manage.py", "summary.py", "fixture.pdf"):
        shutil.copyfile(HERE / name, directory / name)
    record = dict(
        nonce=nonce,
        boot=boot,
        ws_pid=pid,
        lease_holder=holder,
        lease=lease,
        label=label,
        seed=seed,
        gpu_stats_armed=stats,
        active_seconds=seconds,
        tail_seconds=tail,
        created_utc=datetime.now(timezone.utc).isoformat(),
    )
    store(directory / "run.json", record)
    plist = directory / "workload.plist"
    plist.write_bytes(
        plistlib.dumps(
            {
                "Label": label,
                "ProgramArguments": [
                    "/usr/bin/python3",
                    "-I",
                    str(directory / "manage.py"),
                    "run",
                    str(directory),
                ],
                "RunAtLoad": True,
                "LimitLoadToSessionType": "Aqua",
                "WorkingDirectory": str(directory),
                "StandardOutPath": str(directory / "driver.out"),
                "StandardErrorPath": str(directory / "driver.err"),
            }
        )
    )
    return record


def sidecar_ready(directory, record, required=False):
    path = directory / "sidecar/ready.json"
    if not required and not path.exists():
        return False
    ready = json.loads(path.read_bytes())
    for field in ("boot", "ws_pid", "nonce"):
        if record[field] != ready[field]:
            raise ValueError(f"sidecar has a different {field}")
    return True


def begin(directory, require_sidecar=False):
    record = json.loads((directory / "run.json").read_bytes())
    if json.loads(LEASE.read_bytes()) != record["lease"]:
        raise ValueError("lease changed after staging")
    sidecar_ready(directory, record, require_sidecar)
    if (directory / "state.json").exists() or (directory / "cancel").exists():
        raise ValueError("staged workload already started or cancelled")
    subprocess.run(
        [
            "/bin/launchctl",
            "bootstrap",
            "gui/" + str(os.getuid()),
            directory / "workload.plist",
        ],
        check=True,
    )


def xe_memory(xml):
    counters = plistlib.loads(xml)[0]["BigSurfXeUapi"]
    return {
        "nmxpage_bytes": counters["malloc-inuse"]["nmxpage"],
        "ttm_pages_live": counters["ttm-pages-live"],
        "bo_live": counters["bo-live"],
        "bo_bytes_live": counters["bo-bytes-live"],
    }


class MetalLog:
    """Read this PID's completed #428/#1031 lines, including both sides of a log rotation."""

    def __init__(self, path, pid):
        self.path = path
        self.prefix = f"pid {pid} NVMTL: ".encode()
        self.stream = None
        self.started = False

    def close(self):
        if self.stream:
            self.stream.close()
            self.stream = None

    def drain(self, output):
        if self.stream is None:
            self.stream = self.path.open("rb")
            if not self.started:
                self.stream.seek(0, os.SEEK_END)
            self.started = True
        while True:
            offset = self.stream.tell()
            lines = []
            for _ in range(2048):
                line_start = self.stream.tell()
                line = self.stream.readline()
                if not line.endswith(b"\n"):
                    self.stream.seek(line_start)
                    break
                if line.startswith((self.prefix + b"#428", self.prefix + b"#1031")):
                    lines.append(line.decode(errors="replace").rstrip())
            if lines:
                row = dict(
                    tick=time.clock_gettime_ns(time.CLOCK_UPTIME_RAW),
                    inode=os.fstat(self.stream.fileno()).st_ino,
                    offset=offset,
                    end_offset=self.stream.tell(),
                    lines=lines,
                )
                print(json.dumps(row, separators=(",", ":")), file=output, flush=True)
            if self.stream.tell() == offset or not line.endswith(b"\n"):
                break
        current = self.path.stat()
        history = os.fstat(self.stream.fileno())
        if (current.st_dev, current.st_ino) != (
            history.st_dev,
            history.st_ino,
        ) or current.st_size < self.stream.tell():
            self.close()
            self.drain(output)


def observe(directory, record, stop):
    # A receipt uses the same uptime clock as each window action. An optional receipted
    # ring collector supplies its own richer sampling, so only one observer runs.
    metal = MetalLog(Path("/tmp/nvmtl.log"), record["ws_pid"])
    with (
        (directory / "basic-telemetry.jsonl").open("x") as output,
        (directory / "windowserver.jsonl").open("x") as log,
    ):
        while not stop.is_set():
            row = dict(
                tick_ns=time.clock_gettime_ns(time.CLOCK_UPTIME_RAW),
                boot=record["boot"],
                ws_pid=record["ws_pid"],
            )
            try:
                metal.drain(log)
            except OSError as error:
                row["metal_log_error"] = str(error)
            state = directory / "state.json"
            if state.exists():
                current = json.loads(state.read_bytes())
                row.update(
                    status=current["status"],
                    cycle=current["cycle"],
                    phase=current["phase"],
                )
            try:
                sample = collect_text(
                    "/bin/ps", "-p", str(record["ws_pid"]), "-o", "pcpu=,time=,rss="
                ).split()
                cpu, cumulative, rss = sample
                row.update(
                    ws_cpu_percent=float(cpu),
                    ws_cpu_time=cumulative,
                    ws_rss_kib=int(rss),
                )
            except (ValueError, OSError, subprocess.SubprocessError) as error:
                row["ws_error"] = str(error)
            try:
                xml = subprocess.check_output(
                    ["/usr/sbin/ioreg", "-a", "-r", "-c", "BigSurfXe"], timeout=10
                )
                row.update(xe_memory(xml))
            except (
                ValueError,
                KeyError,
                IndexError,
                OSError,
                subprocess.SubprocessError,
                plistlib.InvalidFileException,
            ) as error:
                row["xe_error"] = str(error)
            print(json.dumps(row, separators=(",", ":")), file=output, flush=True)
            stop.wait(30)
        try:
            metal.drain(log)
        except OSError as error:
            print(json.dumps(dict(metal_log_error=str(error))), file=output)
        finally:
            metal.close()


def run(directory):
    record = json.loads((directory / "run.json").read_bytes())
    if json.loads(LEASE.read_bytes()) != record["lease"]:
        raise ValueError("lease changed after staging")
    duration = record["active_seconds"]
    tail = record["tail_seconds"]
    # A synthetic focus change does not consistently reset HID idle. Scope the display assertion
    # to this process and give it an independent timeout in case launchd kills the workload.
    assertion = subprocess.Popen(
        ["/usr/bin/caffeinate", "-d", "-t", str(duration + tail + 180)]
    )
    stop = threading.Event()
    watcher = None
    try:
        if not sidecar_ready(directory, record):
            watcher = threading.Thread(
                target=observe, args=(directory, record, stop), daemon=True
            )
            watcher.start()
        store(
            directory / "awake.json",
            dict(pid=assertion.pid, cap_seconds=duration + tail + 180),
        )
        return subprocess.run(
            [
                "/usr/bin/python3",
                "-I",
                directory / "run.py",
                directory,
                "--app-control",
                directory / "app-control",
                "--duration-seconds",
                str(duration),
                "--tail-seconds",
                str(tail),
            ],
            check=False,
        ).returncode
    finally:
        stop.set()
        if watcher is not None:
            watcher.join(timeout=25)
        if assertion.poll() is None:
            assertion.terminate()
            assertion.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    subs = parser.add_subparsers(dest="action", required=True)
    start = subs.add_parser(
        "start",
        help="stage a fresh directory and launch the workload under the existing lease",
    )
    start.add_argument("directory", type=Path)
    start.add_argument("--lease-holder", required=True)
    start.add_argument("--boot", required=True)
    start.add_argument("--windowserver-pid", type=int, required=True)
    start.add_argument(
        "--stage-only",
        action="store_true",
        help="prepare run.json and the GUI job, then wait for an explicit begin",
    )
    begin_parser = subs.add_parser("begin", help="launch an already staged workload")
    begin_parser.add_argument("directory", type=Path)
    begin_parser.add_argument(
        "--require-sidecar",
        action="store_true",
        help="verify the collector startup nonce, boot, and WindowServer PID",
    )
    start.add_argument("--require-frame-reports", action="store_true",
                       help="require GPU stats in the actual boot before staging a frame-report run")
    start.add_argument("--seed", type=int, default=103124)
    start.add_argument("--duration-seconds", type=int, default=3600)
    start.add_argument("--tail-seconds", type=int, default=300)
    for name, help_text in (
        ("status", "read the latest checkpoint"),
        ("cancel", "stop after the current action and clean up owned windows"),
        ("run", "launchd entry point"),
    ):
        subs.add_parser(name, help=help_text).add_argument("directory", type=Path)
    args = parser.parse_args()
    directory = args.directory.resolve()
    if args.action == "start":
        record = prepare(
            directory,
            args.lease_holder,
            args.boot,
            args.windowserver_pid,
            args.seed,
            args.duration_seconds,
            args.tail_seconds,
            args.require_frame_reports,
        )
        if not args.stage_only:
            begin(directory)
        print(json.dumps(record, indent=2))
    elif args.action == "begin":
        begin(directory, args.require_sidecar)
    elif args.action == "run":
        return run(directory)
    elif args.action == "cancel":
        if not (directory / "run.json").is_file():
            raise ValueError("no recorded workload in this directory")
        (directory / "cancel").touch(exist_ok=True)
    else:
        print((directory / "state.json").read_text(), end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
