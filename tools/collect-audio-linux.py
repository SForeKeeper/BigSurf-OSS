#!/usr/bin/env python3
"""Collect #862 evidence on a Linux live boot. Playback requires an explicit opt-in."""

import argparse
import concurrent.futures
import json
import math
import os
from pathlib import Path
import pwd
import re
import struct
import subprocess
import sys
import time
import wave


ASOUND = Path("/proc/asound")
DEBUG = Path("/sys/kernel/debug")
SOUNDWIRE = Path("/sys/bus/soundwire/devices")
REGMAP = DEBUG / "regmap"
SOUND_CLASS = Path("/sys/class/sound")
RATE = 48000
FRAMES = RATE * 2
REGISTER_LAYOUT_LIMIT = 65536
RT1320_TARGETS = {
    0x41081480: "SAPU29 Protection_Mode",
    0x41081488: "SAPU29 Protection_Status",
    0x41001988: "PDE23 requested power state",
    0x41081980: "PDE23 actual power state",
    0x41000189: "FU21 left mute",
    0x4100018A: "FU21 right mute",
    0x41000191: "FU21 left volume (MBQ)",
    0x41000192: "FU21 right volume (MBQ)",
    0x41080200: "PPU21 RX posture",
    0x41081080: "CS21 sample rate",
    0x41080000: "AF04 function status",
    **dict.fromkeys((0xC01B, 0xC5D1, 0xC5D8, 0xC5F7, 0xC5F6, 0xC065, 0xC06B, 0xD172, 0xC5D6), "VC analog tail"),
    **dict.fromkeys((0xC900, 0xC901, 0xD478, 0xD540, 0xE801, 0x1000CC46, 0x3FC2BFC0), "VC/OEM preset"),
    **dict.fromkeys(range(0xDD08, 0xDD0C), "advance gain"),
    **dict.fromkeys(range(0x1000DB00, 0x1000DB24), "analog parameters"),
}
MBQ_TARGETS = {0x41000191, 0x41000192}
# A single child does only aligned preads. Run it with a subprocess deadline so
# a slow debugfs read does not extend the active-stream collection.
READ_SPANS = (
    "import json, os, sys; "
    "fd = os.open(sys.argv[1], os.O_RDONLY); "
    "sys.stdout.buffer.write(b''.join(os.pread(fd, size, offset) "
    "for offset, size in json.loads(sys.argv[2])))"
)

# drivers/soundwire/sysfs_slave.c and sysfs_slave_dpn.c.
SLAVE_STATE = {"modalias", "status", "device_number"}
SLAVE_PROPERTIES = set("""
    mipi_revision wake_capable test_mode_capable clk_stop_mode1 simple_clk_stop_capable
    clk_stop_timeout ch_prep_timeout reset_behave high_PHY_capable paging_support
    bank_delay_support p15_behave master_count source_ports sink_ports
""".split())
SLAVE_DP0 = set("""
    max_word min_word words BRA_flow_controlled simple_ch_prep_sm imp_def_interrupts
""".split())
SLAVE_DPN = SLAVE_DP0 | set("""
    type max_grouping ch_prep_timeout min_ch max_ch channels ch_combinations
    max_async_buffer block_pack_mode port_encoding
""".split())
# sound/soc/sof/debug.c exports these read-only firmware profile attributes.
SOF_PROFILE = {"fw_path", "fw_lib_path", "tplg_path", "fw_name", "tplg_name", "ipc_type"}


class Evidence:
    def __init__(self, out):
        self.out = out
        self.failures = []

    def command(self, name, argv, timeout=12):
        path = self.out / name
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("wb") as output, path.with_suffix(path.suffix + ".err").open("wb") as errors:
            try:
                return subprocess.run(argv, stdout=output, stderr=errors, timeout=timeout).returncode == 0
            except (OSError, subprocess.TimeoutExpired) as error:
                errors.write(f"{error}\n".encode())
                return False

    def require(self, condition, label):
        if not condition:
            self.failures.append(label)
        return condition

    def read(self, source, name, limit=65536, timeout=5):
        if source.is_symlink() or not source.is_file():
            return False
        ok = self.command(name, ["head", "-c", str(limit + 1), "--", str(source)], timeout=timeout)
        path = self.out / name
        if path.stat().st_size > limit:
            with path.open("r+b") as output:
                output.truncate(limit)
            path.with_suffix(path.suffix + ".err").write_text(f"Capture exceeded {limit} bytes\n")
            return False
        return ok

def soundwire_sysfs(path):
    parts = path.parts
    return (
        len(parts) == 1 and parts[0] in SLAVE_STATE
        or len(parts) == 2 and parts[0] == "dev-properties" and parts[1] in SLAVE_PROPERTIES
        or len(parts) == 2 and parts[0] == "dp0" and parts[1] in SLAVE_DP0
        or len(parts) == 2 and re.fullmatch(r"dp\d+_(src|sink)", parts[0]) is not None
        and parts[1] in SLAVE_DPN
    )


def soundwire_debugfs(path):
    # drivers/soundwire/debugfs.c, cadence_master.c and intel_ace2x_debugfs.c.
    parts = path.parts
    if not re.fullmatch(r"master-\d+-\d+", parts[0]):
        return False
    return (
        len(parts) == 2 and parts[1] in {"cdns-registers", "intel-registers"}
        or len(parts) == 3 and parts[1].startswith("sdw:") and parts[2] == "registers"
    )


def sof_debugfs(path):
    return len(path.parts) == 2 and path.parts[0] == "fw_profile" and path.name in SOF_PROFILE


def tree(evidence, root, label, allowed):
    if not root.is_dir():
        evidence.require(False, f"missing {root}")
        return
    paths = sorted(
        (path.relative_to(root) for path in root.rglob("*")),
        key=str,
    )
    listing = evidence.out / (label + "-paths.txt")
    listing.parent.mkdir(parents=True, exist_ok=True)
    listing.write_text(
        "".join(f"{path}\n" for path in paths)
    )
    captured = 0
    for path in paths:
        if allowed(path):
            captured += 1
            evidence.require(evidence.read(root / path, f"{label}/{path}"), f"{label}/{path}")
    return captured


def internal_cards():
    return {
        int(path.name[4:]) for path in SOUND_CLASS.glob("card[0-9]*")
        if path.name[4:].isdigit()
        and {"0000:00:1f.3", "sof_sdw"} <= set((path / "device").resolve().parts)
    }


def pcm_state(evidence, phase, card, require_stream=True):
    paths = sorted(ASOUND.glob(f"card{card}/pcm*/sub0/hw_params"))
    running = False
    complete = bool(paths)
    for path in paths:
        label = f"{phase}/{path.relative_to(ASOUND)}"
        if not evidence.read(path, label) or not evidence.read(path.with_name("status"), label + ".status"):
            complete = False
            continue
        stream = "p" if phase == "playback" else "c"
        status = (evidence.out / (label + ".status")).read_text(errors="replace")
        running |= path.parent.parent.name.endswith(stream) and "state: RUNNING" in status
    return complete and (running or not require_stream)


def pipewire_link(graph, phase, target, pid=None):
    nodes = {
        item["id"]: item["info"].get("props", {})
        for item in graph if item.get("type") == "PipeWire:Interface:Node" and item.get("info")
    }
    clients = {
        item["id"]: item["info"].get("props", {})
        for item in graph if item.get("type") == "PipeWire:Interface:Client" and item.get("info")
    }
    if phase == "playback":
        endpoints = ("output-node-id", "input-node-id")
        stream_class, device_class = "Stream/Output/Audio", "Audio/Sink"
        executables = {"aplay"}
    else:
        endpoints = ("input-node-id", "output-node-id")
        stream_class, device_class = "Stream/Input/Audio", "Audio/Source"
        # Ubuntu's arecord runs the same binary as aplay. Its node class and
        # link direction still have to identify it as an input stream.
        executables = {"arecord", "aplay"}
    for item in graph:
        if item.get("type") != "PipeWire:Interface:Link":
            continue
        link = item.get("info", {})
        stream = nodes.get(link.get(endpoints[0]), {})
        device = nodes.get(link.get(endpoints[1]), {})
        client = clients.get(stream.get("client.id"), {})
        if (link.get("state") == "active"
                and stream.get("media.class") == stream_class
                and device.get("media.class") == device_class
                and device.get("node.name") == target
                and client.get("application.process.binary") in executables
                and (pid is None or str(client.get("pipewire.sec.pid")) == str(pid))):
            return True
    return False


def inspect_link(evidence, phase, user_command, target):
    name = f"{phase}-pipewire.json"
    if not evidence.command(name, [*user_command, "pw-dump"], timeout=1):
        return False
    try:
        graph = json.loads((evidence.out / name).read_text())
        log = (evidence.out / f"{phase}.log").read_text(errors="replace")
    except (ValueError, OSError):
        return False
    pid = re.search(r"^BigSurf PCM client pid: (\d+)$", log, re.M)
    return pid is not None and pipewire_link(graph, phase, target, pid[1])


def begin_stream(evidence, phase, argv, user_command, target, card, registers=(), stdin=subprocess.DEVNULL):
    # Save the mixer/route checks separately. This process inherits no terminal
    # input and is bounded even if a PCM endpoint blocks.
    with (evidence.out / (phase + ".log")).open("wb") as output:
        child = subprocess.Popen(
            ["timeout", "--kill-after=1s", "4s", *user_command, "env", f"PIPEWIRE_NODE={target}",
             "sh", "-c", 'printf "BigSurf PCM client pid: %s\\n" "$$" >&2; exec "$@"', "collector", *argv],
            stdin=stdin, stdout=subprocess.PIPE if phase == "capture" else output, stderr=output
        )
        try:
            deadline = time.monotonic() + 1
            running = False
            while child.poll() is None:
                running = pcm_state(evidence, phase, card)
                if running:
                    break
                if time.monotonic() >= deadline:
                    break
                time.sleep(0.04)
            if running and child.poll() is None:
                with concurrent.futures.ThreadPoolExecutor(max_workers=len(registers) + 1) as pool:
                    pending = [
                        pool.submit(read_registers, evidence, phase, plan)
                        for plan in registers
                    ]
                    link = pool.submit(inspect_link, evidence, phase, user_command, target)
                    # Drain capture stdout while the link still exists.
                    samples = child.stdout.read(FRAMES * 2 + 2) if child.stdout else b""
                    child_running_at_end = all(
                        result.result() and child.poll() is None for result in pending
                    )
                    evidence.require(link.result(), f"{phase} PipeWire stream link to {target} unverified")
                evidence.require(child_running_at_end, "an active register read failed or extended past aplay")
            else:
                samples = child.stdout.read(FRAMES * 2 + 2) if child.stdout else b""
                evidence.require(False, f"{phase} active stream evidence could not start")
            evidence.require(running, f"no card{card} PCM reported RUNNING during {phase}")
            if phase == "capture":
                capture_levels(evidence, samples)
        finally:
            if child.stdout:
                child.stdout.close()
            evidence.require(child.wait() == 0, f"{phase} command failed")


def capture_levels(evidence, samples):
    frames = len(samples) // 2
    evidence.require(len(samples) == FRAMES * 2, "capture did not return exactly 96000 mono S16_LE samples")
    values = [sample[0] for sample in struct.iter_unpack("<h", samples[:frames * 2])]
    peak = max(map(abs, values), default=0)
    rms = math.sqrt(sum(value * value for value in values) / frames) if frames else 0
    (evidence.out / "capture-levels.txt").write_text(
        f"channels=1 rate={RATE} frames={frames} bytes={len(samples)} peak={peak} rms={rms:.3f}\n"
    )
    evidence.require(peak > 0, "internal microphone captured only zero-valued samples")


def make_tone(path):
    # Signed 16-bit PCM, floor amplitude so the samples never exceed -40 dBFS.
    peak = int(32767 * 0.01)
    cycle = [round(peak * math.sin(2 * math.pi * i / 48)) for i in range(48)]
    frames = struct.pack("<48h", *cycle) * (FRAMES // len(cycle))
    with wave.open(str(path), "wb") as wav:
        wav.setparams((1, 2, RATE, 0, "NONE", "not compressed"))
        wav.writeframes(frames)


def register_spans(layout, targets, line_bytes):
    # RT1320's two regmaps use an address stride of one. The debugfs range file
    # lists inclusive contiguous printable blocks in file order, without values.
    spans = []
    expected = []
    cursor = 0
    previous = -1
    for line in layout.splitlines():
        match = re.fullmatch(r"([0-9a-f]+)-([0-9a-f]+)", line)
        if match is None:
            raise ValueError(f"bad debugfs range: {line!r}")
        first, last = (int(value, 16) for value in match.groups())
        if not previous < first <= last:
            raise ValueError(f"unordered debugfs range: {line!r}")
        for addr in sorted(targets):
            if first <= addr <= last:
                offset = cursor + (addr - first) * line_bytes
                if spans and sum(spans[-1]) == offset:
                    spans[-1][1] += line_bytes
                else:
                    spans.append([offset, line_bytes])
                expected.append(addr)
        cursor += (last - first + 1) * line_bytes
        previous = last
    return spans, expected


def prepare_registers(evidence):
    maps = []
    for path in sorted(REGMAP.glob("sdw:*:025d:1320:*/registers")):
        device = path.parent.name.removesuffix("-sdw-mbq")
        try:
            attached = (SOUNDWIRE / device / "status").read_text().strip() == "Attached"
        except OSError:
            continue
        if attached:
            maps.append(path)
    evidence.require(bool(maps), "attached RT1320 register maps")
    evidence.require({path.parent.name.endswith("-sdw-mbq") for path in maps} == {False, True},
                     "attached RT1320 byte and MBQ maps")

    def load(path):
        name = f"regmap-layout/{path.parent.name}/range"
        width = 15 if path.parent.name.endswith("-sdw-mbq") else 13
        targets = MBQ_TARGETS if width == 15 else RT1320_TARGETS.keys() - MBQ_TARGETS
        # On the first access stock regmap can build its offset cache by scanning
        # up to max_register (~0x41081980). Do this before any audio stream.
        if not evidence.read(path.with_name("range"), name, REGISTER_LAYOUT_LIMIT, timeout=90):
            return None
        try:
            spans, addresses = register_spans((evidence.out / name).read_text(), targets, width)
        except (OSError, ValueError):
            return None
        required = MBQ_TARGETS if width == 15 else {0x41081480, 0x41081488, 0x41081980, 0xD540}
        if not required <= set(addresses):
            return None
        (evidence.out / name).with_name("pread-plan.json").write_text(json.dumps({
            "line_bytes": width, "spans": spans, "addresses": addresses,
        }, indent=2) + "\n")
        return path, spans, addresses

    if not maps:
        return []
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(maps)) as pool:
        plans = list(pool.map(load, maps))
    for path, plan in zip(maps, plans):
        evidence.require(plan is not None, f"{path.parent.name} printable register range map")
    return [plan for plan in plans if plan is not None]


def register_values(path):
    rows = []
    for line in path.read_text(errors="replace").splitlines():
        match = re.fullmatch(r"([0-9a-f]{8}): ([0-9a-f]{2}|[0-9a-f]{4}|XX|XXXX)", line)
        if match:
            rows.append((int(match[1], 16), match[2]))
    return rows


def read_registers(evidence, phase, plan):
    path, spans, expected = plan
    name = f"regmap-{phase}/{path.parent.name}/registers"
    if not evidence.command(name, [sys.executable, "-I", "-c", READ_SPANS, str(path), json.dumps(spans)],
                            timeout=1.25 if phase == "playback" else 6):
        return False
    rows = register_values(evidence.out / name)
    return [address for address, _ in rows] == expected and all("X" not in value for _, value in rows)


def extract_rt1320(evidence, phase, registers):
    rows = []
    for source, _, exposed in registers:
        path = evidence.out / f"regmap-{phase}/{source.parent.name}/registers"
        values = dict(register_values(path)) if path.is_file() else {}
        targets = MBQ_TARGETS if source.parent.name.endswith("-sdw-mbq") else RT1320_TARGETS.keys() - MBQ_TARGETS
        for address in sorted(targets):
            value = values.get(address, "not captured") if address in exposed else "not exposed by this regmap"
            rows.append(f"{source.parent.name} {address:08x} {RT1320_TARGETS[address]}: {value}")
    (evidence.out / f"rt1320-{phase}.txt").write_text(
        "\n".join(rows) + "\n" if rows else "No RT1320-named register maps found.\n"
    )


def default_route(evidence, user_command, name, kind, expected):
    path = f"{name}.txt"
    if not evidence.command(path, [*user_command, "wpctl", "inspect", f"@DEFAULT_AUDIO_{kind.upper()}@"]):
        return False
    text = (evidence.out / path).read_text()
    names = re.findall(r'^\s*\*?\s*node\.name\s*=\s*"([^"]+)"', text, re.M)
    media_class = re.search(rf'^\s*\*?\s*media\.class\s*=\s*"Audio/{kind.title()}"', text, re.M)
    return names == [expected] and media_class is not None and not expected.endswith(".monitor")


def pipewire_cards(path, sink, source):
    devices = {}
    for item in json.loads(path.read_text()):
        if item.get("type") != "PipeWire:Interface:Node":
            continue
        props = item.get("info", {}).get("props", {})
        name = props.get("node.name")
        if name in (sink, source) and name not in devices:
            card = str(props.get("api.alsa.pcm.card", props.get("alsa.card", "")))
            expected = "Audio/Sink" if name == sink else "Audio/Source"
            if card.isdecimal() and props.get("media.class") == expected:
                devices[name] = int(card)
    return devices


def collect(evidence, desktop, sink, source):
    for filename, command in (
        ("cmdline.txt", ["cat", "/proc/cmdline"]),
        ("lspci-audio.txt", ["lspci", "-nnvv", "-xxxx", "-s", "00:1f.3"]),
        ("dmesg.txt", ["dmesg"]),
        ("asound-cards.txt", ["cat", str(ASOUND / "cards")]),
        ("acpidump.txt", ["acpidump"]),
        ("rt1320-firmware.txt", ["ls", "-la", "/lib/firmware/realtek/rt1320/"]),
    ):
        evidence.require(evidence.command(filename, command), filename)

    firmware_roots = ("intel", "updates/intel")
    firmware = sorted({
        path for root in firmware_roots for folder in (Path("/lib/firmware") / root).glob("sof*")
        for path in folder.rglob("*") if path.is_file()
    })
    evidence.require(bool(firmware) and evidence.command(
        "sof-firmware-sha256.txt", ["sha256sum", "--", *(str(path) for path in firmware)], timeout=60
    ), "SOF and topology firmware hashes")
    devices = sorted(SOUNDWIRE.glob("*"))
    evidence.require(bool(devices), "SoundWire bus devices")
    for device in devices:
        tree(evidence, device.resolve(), f"soundwire-devices/{device.name}", soundwire_sysfs)
    evidence.require(tree(evidence, DEBUG / "soundwire", "soundwire-debug", soundwire_debugfs),
                     "SoundWire debugfs passive register files")
    evidence.require(tree(evidence, DEBUG / "sof", "sof-debug", sof_debugfs), "SOF debugfs firmware profile")
    registers = prepare_registers(evidence)
    register_modes = {path.parent.name.endswith("-sdw-mbq") for path, _, _ in registers}
    for plan in registers:
        evidence.require(read_registers(evidence, "idle", plan), f"{plan[0].parent.name} idle register values")
    extract_rt1320(evidence, "idle", registers)
    cards = internal_cards()
    evidence.require(len(cards) == 1, "one ALSA card on the internal sof_sdw platform")
    card = next(iter(cards)) if len(cards) == 1 else None
    if card is not None:
        (evidence.out / "internal-card.txt").write_text(f"{card}\n")
        evidence.require(evidence.command("amixer.txt", ["amixer", "-c", str(card), "contents"]), "amixer.txt")
        evidence.require(evidence.command("alsaucm.txt", ["alsaucm", "-c", f"hw:{card}", "dump", "text"]), "alsaucm.txt")
        evidence.require(pcm_state(evidence, "idle", card, require_stream=False), f"card{card} PCM hw_params paths")

    if desktop is None:
        evidence.require(False, "quiet playback and capture were not requested")
        return

    uid = desktop.pw_uid
    runtime = f"/run/user/{uid}"
    user_command = [
        "sudo", "-u", desktop.pw_name, "--", "env", f"XDG_RUNTIME_DIR={runtime}",
        f"DBUS_SESSION_BUS_ADDRESS=unix:path={runtime}/bus"
    ]
    tone = evidence.out / "quiet-1khz.wav"
    make_tone(tone)
    evidence.require(evidence.command(
        "alsa-playback-pcms.txt", [*user_command, "aplay", "-L"]
    ), "ALSA playback PCM list")
    plugins = (evidence.out / "alsa-playback-pcms.txt").read_text(errors="replace")
    volume_ok = evidence.command("speaker-volume.txt", [
        *user_command, "wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@"
    ])
    sink_ok = default_route(evidence, user_command, "speaker-sink", "sink", sink)
    source_ok = default_route(evidence, user_command, "microphone-source", "source", source)
    route_cards = {}
    if evidence.command("pipewire-before.json", [*user_command, "pw-dump"]):
        try:
            route_cards = pipewire_cards(evidence.out / "pipewire-before.json", sink, source)
        except (ValueError, OSError):
            pass
    volume = (evidence.out / "speaker-volume.txt").read_text().strip()
    if not evidence.require(
        register_modes == {False, True} and card is not None and route_cards == {sink: card, source: card} and
        volume_ok and volume == "Volume: 0.30" and sink_ok and source_ok and
        re.search(r"^pipewire\s*$", plugins, re.M) is not None,
        "streams skipped: confirm both register maps, the defaults on the same internal ALSA card, "
        "unmuted speaker volume 30%, and the pipewire PCM",
    ):
        return

    # Pass the fixed WAV via stdin so the live user cannot traverse the private
    # root-owned evidence directory. The named PipeWire PCM uses desktop volume.
    # The capture probe retains only runtime parameters and aggregate levels.
    with tone.open("rb") as wav:
        begin_stream(evidence, "playback", [
            "aplay", "-D", "pipewire", "-t", "wav"
        ], user_command, sink, card, registers, stdin=wav)
    extract_rt1320(evidence, "playback", registers)
    begin_stream(evidence, "capture", [
        "arecord", "-D", "pipewire", "-d", "2", "-t", "raw", "-c", "1", "-f", "S16_LE", "-r", str(RATE), "-"
    ], user_command, source, card)
    evidence.require(evidence.command("dmesg-after-streams.txt", ["dmesg"]), "post-stream dmesg")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="new private evidence directory")
    parser.add_argument("--desktop-user", help="non-root logged-in Linux desktop account")
    parser.add_argument("--speaker-sink", help="observed PipeWire node.name for the internal speakers")
    parser.add_argument("--microphone-source", help="observed PipeWire node.name for the internal microphone")
    parser.add_argument("--warm-regmaps", action="store_true", help="collect the debugfs offset layouts only, without PCM activity")
    args = parser.parse_args()
    if sys.platform != "linux" or os.geteuid() != 0:
        parser.error("run as root on the Linux live boot")
    selection = (args.desktop_user, args.speaker_sink, args.microphone_source)
    if any(selection) and not all(selection):
        parser.error("--desktop-user, --speaker-sink and --microphone-source must be given together")
    if args.warm_regmaps and any(selection):
        parser.error("--warm-regmaps is capture-only metadata preparation")
    desktop = pwd.getpwnam(args.desktop_user) if args.desktop_user else None
    if desktop is not None and desktop.pw_uid == 0:
        parser.error("specify the live desktop user, not root")
    os.umask(0o077)
    args.output.mkdir()
    evidence = Evidence(args.output)
    if args.warm_regmaps:
        prepare_registers(evidence)
    else:
        collect(evidence, desktop, args.speaker_sink, args.microphone_source)
    summary = "\n".join(f"INCOMPLETE: {item}" for item in evidence.failures) or "All requested snapshots captured."
    (args.output / "summary.txt").write_text(summary + "\n")
    print(summary)
    return bool(evidence.failures)


if __name__ == "__main__":
    sys.exit(main())
