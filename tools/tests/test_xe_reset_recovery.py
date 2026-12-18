"""Compile fork-edited production xe reset paths against deterministic hardware doubles."""
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
KEXT = ROOT / "kexts/BigSurfXe"
XE = "vendor/linux-6.14/drivers/gpu/drm/xe/"
BASE = KEXT / "tests/tdr"

spec = importlib.util.spec_from_file_location("fork_xe", ROOT / "tools/fork-xe.py")
fx = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fx)


def edited(rel):
    text = (KEXT / rel).read_text()
    for edit in fx.load(KEXT / "fork_edits.py"):
        if edit.path == rel:
            text, _ = fx._apply_one(text, edit)
    return text


def cut(text, start, end):
    begin = text.index(start)
    return text[begin:text.index(end, begin)]


def build(directory):
    guc = edited(XE + "xe_guc_submit.c")
    gt = edited(XE + "xe_gt.c")
    parts = {
        "// ACTUAL_RESET_HANDLER": cut(guc, "int xe_guc_exec_queue_reset_handler(", "/*\n * xe_guc_error_capture_handler"),
        "// ACTUAL_RESET_FAILURE_HANDLER": cut(guc, "int xe_guc_exec_queue_reset_failure_handler(",
                                                 "static void\nguc_exec_queue_wq_snapshot_capture"),
        "// ACTUAL_GT_RESET": cut(gt, "static int gt_reset(struct xe_gt *gt)", "static void gt_reset_worker("),
        "// ACTUAL_QUEUE_STOP": cut(guc, "static void guc_exec_queue_stop(", "int xe_guc_submit_reset_prepare("),
        "// ACTUAL_QUEUE_START": cut(guc, "static void guc_exec_queue_start(", "int xe_guc_submit_start("),
    }
    text = (BASE / "ResetRecoveryTests.c").read_text()
    for marker, source in parts.items():
        if marker not in text:
            raise AssertionError(marker)
        text = text.replace(marker, source)
    src = Path(directory) / "reset-recovery.c"
    src.write_text(text)
    exe = Path(directory) / "reset-recovery"
    result = subprocess.run([
        "xcrun", "clang", "-std=gnu11", "-g", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-function", "-Wno-unused-parameter", "-fsanitize=address,undefined",
        "-fno-sanitize-recover=all", str(src), "-o", str(exe),
    ], capture_output=True, text=True)
    if result.returncode:
        raise AssertionError(result.stderr[-5000:])
    return exe


class ResetRecovery(unittest.TestCase):
    def test_production_reset_paths(self):
        with tempfile.TemporaryDirectory(prefix="xe-reset-recovery-") as directory:
            exe = build(directory)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60,
                                    env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))
            self.assertEqual(result.returncode, 0, result.stderr[-3000:])
            self.assertEqual(result.stdout.strip(), "reset recovery production paths: pass")


if __name__ == "__main__":
    unittest.main()
