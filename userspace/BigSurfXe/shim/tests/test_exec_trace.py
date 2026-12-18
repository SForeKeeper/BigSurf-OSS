"""Exercise ANV trace ownership on refused xe execs through the built ICD and ioctl shim."""
import importlib.util
from pathlib import Path
import tempfile
import unittest


runner = Path(__file__).resolve().parents[4] / "tools/tests/test_xe_drm_shim.py"
spec = importlib.util.spec_from_file_location("xe_shim_runner", runner)
shim = importlib.util.module_from_spec(spec)
spec.loader.exec_module(shim)
setUpModule = shim.setUpModule
tearDownModule = shim.tearDownModule


class TracedExec(unittest.TestCase):
    def probe(self, refusal, *args):
        with tempfile.TemporaryDirectory() as directory:
            env = {"MESA_GPU_TRACES": "print", "MESA_GPU_TRACEFILE": str(Path(directory) / "trace"),
                   "BSXE_XE_SHIM_ENOMEM_AT": refusal}
            rc, probe, stderr, report = shim.run_probe(
                "xe", extra_env=env, args=("--family", "any", "--enomem-once", *args))
        self.assertEqual(rc, 0, stderr[-1500:])
        self.assertEqual(report["features"].get("wait-capped", 0), 0)
        self.assertEqual(shim.command(report, "SYNCOBJ_WAIT")["errnos"], {})
        dispatch = shim.device(probe)["dispatch"]
        self.assertEqual(dispatch["device_wait_idle"], 0)
        return dispatch, report

    def test_first_exec_preserves_one_time_timestamps_for_retry(self):
        dispatch, report = self.probe("2:1")
        self.assertEqual(dispatch["queue_submit"], shim.VK_ERROR_OUT_OF_DEVICE_MEMORY)
        self.assertEqual(dispatch["queue_submit_again"], 0)
        self.assertEqual(dispatch["wait_fence"], 0)
        self.assertEqual(report["exec_attempts"], 3)

    def test_rejected_timestamp_copy_has_no_trace_waiter(self):
        # --recover records a reusable dispatch. Its timestamp copy follows the main exec.
        dispatch, report = self.probe("3:1", "--recover")
        self.assertEqual(dispatch["queue_submit"], shim.VK_ERROR_DEVICE_LOST)
        self.assertEqual(dispatch["replace_queues"], 0)
        self.assertEqual(report["jobs_with_batch"], 3)
        self.assertEqual(report["exec_attempts"], 4)


if __name__ == "__main__":
    unittest.main()
