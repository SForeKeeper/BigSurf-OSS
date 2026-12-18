#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline contract tests; reads a captured kernel when BIGSURF_BOOT_KC is set, never loads code from it."""
import copy
import json
import os
from pathlib import Path
import runpy
import unittest

ROOT = Path(__file__).resolve().parents[3]
PREFLIGHT = runpy.run_path(str(ROOT / "tools/preflight-package-diag.py"))
KERNEL_PATH = Path(os.environ["BIGSURF_BOOT_KC"]) if os.environ.get("BIGSURF_BOOT_KC") else None


@unittest.skipUnless(KERNEL_PATH and KERNEL_PATH.is_file(),
                     "requires BIGSURF_BOOT_KC pointing to captured BootKernelExtensions.kc")
class PreflightTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.data = KERNEL_PATH.read_bytes()
        cls.profile = json.loads((ROOT / "diagnostics/PackageMapDiag/kernel-profile.json").read_text())

    def test_matching_kernel(self):
        image = PREFLIGHT["verify"](self.data, self.profile)
        self.assertEqual(image.uuid, self.profile["uuid"])
        self.assertIn("enum Symbol", PREFLIGHT["header"](self.profile))

    def test_corruption_and_truncation(self):
        for data in (b"", self.data[:32], self.data[:-1], b"BAD!" + self.data[4:]):
            with self.assertRaises(ValueError):
                PREFLIGHT["verify"](data, self.profile)

    def test_uuid_and_missing_symbol(self):
        profile = copy.deepcopy(self.profile)
        profile["uuid"] = "00000000-0000-0000-0000-000000000000"
        with self.assertRaises(ValueError):
            PREFLIGHT["verify"](self.data, profile)
        profile = copy.deepcopy(self.profile)
        profile["symbols"][0]["name"] = "_definitely_not_a_kernel_symbol"
        with self.assertRaises(ValueError):
            PREFLIGHT["verify"](self.data, profile)

    def test_field_offsets_and_reference(self):
        for field in ("package_offset", "idle_offset"):
            profile = copy.deepcopy(self.profile)
            profile[field] += 1
            with self.assertRaises(ValueError):
                PREFLIGHT["verify"](self.data, profile)
        profile = copy.deepcopy(self.profile)
        profile["references"][0]["target"] = "_real_ncpus"
        with self.assertRaises(ValueError):
            PREFLIGHT["verify"](self.data, profile)

    def test_instruction_contract(self):
        profile = copy.deepcopy(self.profile)
        spec = next(s for s in profile["symbols"] if s.get("checks"))
        spec["checks"][0]["bytes"] = "00"
        with self.assertRaises(ValueError):
            PREFLIGHT["verify"](self.data, profile)


if __name__ == "__main__":
    unittest.main()
