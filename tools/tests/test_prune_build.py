"""prune-build keep rules against a temporary build/ and private/ tree."""
import contextlib, importlib.util, io, json, os, tempfile, unittest
from pathlib import Path
spec = importlib.util.spec_from_file_location("prune_build", Path(__file__).resolve().parents[1] / "prune-build.py")
pb = importlib.util.module_from_spec(spec); spec.loader.exec_module(pb)
NOW = 2_000_000_000.0


def mk(root, name, age_days, **files):
    """build/NAME, AGE_DAYS old, holding FILES (kit_json=... is kit.json; values are written as JSON)."""
    p = root / "build" / name
    p.mkdir(parents=True)
    for f, value in files.items():
        (p / f.replace("_", ".")).write_text(json.dumps(value))
    t = NOW - age_days * 86400
    os.utime(p, (t, t))
    return p


class PruneTests(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory(); self.root = Path(self.t.name)
        for d in ("tools", "config", "private/deploys", "private/helper-receipts", "private/platform"):
            (self.root / d).mkdir(parents=True)
        (self.root / "tools/build-x.py").write_text("DEPS = ROOT / 'build/mydeps'\nK = ROOT / 'build/kdk-25G241-x'\n")
        (self.root / "config/components.json").write_text(json.dumps({"components": {"audio": {}, "audio-auxkc": {}}}))
    def tearDown(self): self.t.cleanup()

    def plan(self, commits=""):
        return pb.plan(self.root, keep=3, now=NOW, commits=commits)

    def test_the_newest_three_of_a_component_stay(self):
        # One component for every xe-<issue>-<n> name: 91 xe directories were 91 "families" of one before.
        for i, name in enumerate(("xe-741-001", "xe-741-002", "xe-839-001", "xe-1121e-001", "xe-868-001")):
            mk(self.root, name, 10 - i)
        for i, name in enumerate(("va-001", "va-enc780-001", "va-enc780-helper-001", "va-enc780-helper-002")):
            mk(self.root, name, 10 - i)
        delete, why = self.plan()
        self.assertEqual(delete, {"xe-741-001": "xe", "xe-741-002": "xe", "va-001": "va"})
        self.assertEqual(why["xe-868-001"], {"newest"})

    def test_a_component_id_with_a_dash_is_its_own_component(self):
        for i in range(1, 5):
            mk(self.root, f"audio-{i:03d}", 20 - i); mk(self.root, f"audio-auxkc-{i:03d}", 10 - i)
        delete, _ = self.plan()
        self.assertEqual(delete, {"audio-001": "audio", "audio-auxkc-001": "audio-auxkc"})

    def test_inputs_and_commit_named_directories_stay(self):
        for i in range(1, 6): mk(self.root, f"xe-{i:03d}", 10 - i)
        mk(self.root, "mydeps", 90); mk(self.root, "kdk-25G241-x", 90); mk(self.root, "kdk-25G241-y", 91)
        mk(self.root, "kdk-25G241-z", 92); mk(self.root, "kdk-25G241-w", 93)   # more than three of the component
        delete, why = self.plan(commits="fix: build/xe-001 passed\n")
        self.assertEqual(set(delete), {"xe-002"})
        self.assertEqual(why["xe-001"], {"commit"})
        self.assertEqual((why["mydeps"], why["kdk-25G241-w"]), ({"input", "newest"}, {"input"}))

    def test_the_installed_kit_and_the_fallback_kits_keep_their_builds(self):
        for i in range(1, 9):                                             # xe-006..008 are the newest three
            mk(self.root, f"xe-{i:03d}", 20 - i, **({"kit_json": {"name": "kit9"}} if i == 5 else {}))  # 5: kit9 itself
        deploys = self.root / "private/deploys"
        for name, text in (("20261101T000000-kit7", "from build/xe-001"),     # a kit no slot holds any more
                           ("20261102T000000-kit8", "from build/xe-002"),     # fallback 2
                           ("20261103T000000-kit9", "from build/xe-003"),     # fallback 1, made from kit8
                           ("20261104T000000-kit10", "from build/xe-004.")):  # the newest record: the installed kit
            (deploys / name).mkdir()
            (deploys / name / "summary.txt").write_text(text)
            (deploys / name / "kit.json").write_text(json.dumps({"name": name.split("-", 1)[1]}))
        (deploys / "20261104T000000-kit10/fallbacks.json").write_text(json.dumps(
            {"after": {"1": "2026-11-03 00:00 kit9", "2": "2026-11-02 00:00 kit8"}}))
        mk(self.root, "ace-aaaa-mac", 60)
        for i in range(1, 4): mk(self.root, f"ace-{i:03d}", 5 - i)
        (self.root / "private/bigsurf-installs.json").write_text(json.dumps(
            {"ace": {"provision_build": "build/ace-aaaa-mac", "provisioned": "20261104-000000"}}))
        delete, why = self.plan()
        self.assertEqual(set(delete), {"xe-001"})
        self.assertEqual((why["xe-002"], why["xe-003"], why["xe-005"]), ({"fallback"},) * 3)
        self.assertEqual((why["xe-004"], why["ace-aaaa-mac"]), ({"installed"}, {"installed"}))

    def test_a_kit_manifest_keeps_the_builds_it_names(self):
        named = {1: {"kit_json": {"base": {"path": "build/dep-001/EFI"}}},
                 2: {"kit_json": {"name": "k2", "base": {"path": "build/dep-000/EFI"}}},
                 7: {"manifest_json": {"inputs": {"build/kit-002/a.kext": "h"}}}}
        for i in range(1, 8): mk(self.root, f"kit-{i:03d}", 20 - i, **named.get(i, {}))   # kit-005..007 are the newest
        for i in range(1, 5): mk(self.root, f"dep-{i:03d}", 40 - i)       # dep-002..004 stay as the newest
        mk(self.root, "dep-000", 50)
        (self.root / "private/platform/provision-manifest.local.json").write_text('{"x": "build/kit-003/pkg"}')
        delete, why = self.plan()
        self.assertEqual(set(delete), {"kit-001", "kit-004", "dep-001"})   # kit-001 goes, so what it names goes
        self.assertEqual((why["kit-002"], why["dep-000"], why["kit-003"]), ({"manifest"},) * 3)

    def test_a_helper_receipt_keeps_the_directory_of_its_script_and_log(self):
        for i in range(1, 7): mk(self.root, f"helpers-{i:03d}", 20 - i)
        (self.root / "private/helper-receipts/aa.json").write_text(json.dumps(
            {"sha256": "aa", "script": str(self.root / "build/helpers-001/h.sh"),
             "host_run_log": str(self.root / "build/helpers-002/host.log"), "log": "ran build/helpers-003/x"}))
        delete, why = self.plan()
        self.assertEqual(set(delete), {"helpers-003"})
        self.assertEqual((why["helpers-001"], why["helpers-002"]), ({"receipt"}, {"receipt"}))

    def test_work_failed_age(self):
        mk(self.root, "a-001.work", 0.5); mk(self.root, "b-001.work", 3)
        mk(self.root, "c-001.failed", 3); mk(self.root, "d-001.failed", 3)
        delete, _ = self.plan(commits="build/d-001.failed")
        self.assertEqual(set(delete), {"b-001.work", "c-001.failed"})

    def run_main(self, *args):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            pb.main(["--root", str(self.root), "--keep", "3", *args])
        return out.getvalue()

    def test_without_apply_nothing_is_deleted_and_apply_removes_only_the_listed(self):
        for i in range(1, 6): mk(self.root, f"q-{i:03d}", 10 - i, f="x")
        (self.root / "build/q-009.log").write_text("a file, not a build directory")
        run = self.root / "private/coord/run-1"; run.mkdir(parents=True); (run / "trace.ktrace").write_text("x" * 4096)
        listed = self.run_main()
        self.assertIn("would delete build/q-001", listed); self.assertIn("would delete build/q-002", listed)
        self.assertIn("private/ is not pruned", listed)
        self.assertEqual(len(list((self.root / "build").iterdir())), 6)
        self.run_main("--apply")
        self.assertEqual(sorted(p.name for p in (self.root / "build").iterdir()), ["q-003", "q-004", "q-005", "q-009.log"])
        self.assertTrue((run / "trace.ktrace").is_file())

if __name__ == "__main__": unittest.main()
