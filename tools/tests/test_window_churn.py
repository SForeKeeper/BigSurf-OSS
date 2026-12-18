"""The GUI workload can manipulate only a process it launched and has identified again."""

from pathlib import Path
import runpy
import tempfile
import unittest
from unittest.mock import Mock


SOURCE = Path(__file__).resolve().parents[1] / "window-churn" / "run.py"
DRIVER = runpy.run_path(str(SOURCE))
WindowWorkload = DRIVER["Workload"]


class WindowOwnershipTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.desktop = Mock()
        self.work = WindowWorkload(
            Path(temp.name), self.desktop, {"seed": 32, "nonce": "aabbccdd"}
        )
        self.work.initial = {101}

    def test_launchservices_returned_original_instance(self):
        self.desktop.apps.return_value = {101: {"bundle_id": "com.apple.Chess"}}
        self.desktop.launch.return_value = {"pid": 101, "bundle": "com.apple.Chess"}
        with self.assertRaisesRegex(ValueError, "existing process"):
            self.work.create("Chess")
        self.assertFalse(self.work.owned)
        self.desktop.activate.assert_not_called()
        self.desktop.gui.assert_not_called()

    def test_reused_pid_cannot_receive_quit_or_window_shortcut(self):
        self.work.owned[114] = {
            "birth": "first",
            "name": "Chess",
            "bundle": "com.apple.Chess",
        }
        self.desktop.birth.return_value = "another process"
        for operation in (
            lambda: self.work.retire(114),
            lambda: self.work.act(114, "new"),
        ):
            with self.assertRaisesRegex(ValueError, "identity changed"):
                operation()
        self.desktop.gui.assert_not_called()
        self.desktop.activate.assert_not_called()

    def test_chess_new_game_sheet_is_not_a_document_window(self):
        self.work.owned[17290] = {"name": "Chess", "bundle": "com.apple.Chess", "birth": "original"}
        self.desktop.birth.return_value = "original"
        self.work.focus = Mock(return_value={"pid": 17290, "id": 999})
        self.desktop.windows.return_value = [{"pid": 17290, "id": 999}]
        with self.assertRaisesRegex(ValueError, "document-window shortcut"):
            self.work.act(17290, "new")
        self.desktop.gui.assert_not_called()

    def test_new_textedit_document_still_requires_a_new_window(self):
        self.work.owned[12247] = {"name": "TextEdit", "bundle": "com.apple.TextEdit", "birth": "original"}
        self.desktop.birth.return_value = "original"
        self.work.focus = Mock(return_value={"pid": 12247, "id": 658})
        previous = [{"pid": 12247, "id": n} for n in (658, 654, 655)]
        self.desktop.windows.side_effect = [previous, [{"pid": 12247, "id": 716}] + previous]
        self.work.act(12247, "new")
        self.desktop.gui.assert_called_once_with("--app", "12247", "key", "45", "cmd")

    def test_refused_close_rotates_to_another_owned_target(self):
        for pid, (name, bundle) in enumerate(DRIVER["BUNDLES"].items(), start=110):
            self.work.owned[pid] = {"name": name, "bundle": bundle, "birth": str(pid)}
        self.desktop.apps.return_value = {
            pid: {"bundle_id": app["bundle"]} for pid, app in self.work.owned.items()
        }
        self.desktop.birth.side_effect = str
        self.desktop.windows.return_value = [{"pid": 112, "id": n} for n in range(13)]
        self.work.focus = Mock(return_value={"pid": 112, "id": 0})
        self.desktop.gui.side_effect = ValueError("window still open after its close button")
        with self.assertRaises(ValueError):
            self.work.act(112, "close")
        self.work.act(112, "close")
        self.desktop.gui.assert_called_once_with("close-window", "112")

        self.desktop.gui.side_effect = None
        self.desktop.gui.return_value = {"pid": 112}
        self.work.act = Mock()
        self.work.step()
        parked, action = self.work.act.call_args.args
        self.assertNotEqual(parked, 112)
        self.assertEqual(action, "focus")
        self.desktop.windows.return_value.append({"pid": parked, "id": 20})
        self.work.step()
        self.work.act.assert_called_with(parked, "close")

        self.desktop.windows.return_value = [{"pid": 112, "id": n} for n in range(1, 14)]
        self.work.step()
        self.work.act.assert_called_with(112, "close")

    def test_original_singleton_stays_untouched(self):
        self.desktop.apps.return_value = {101: {"bundle_id": "com.apple.calculator"}}
        with self.assertRaisesRegex(ValueError, "existing instance"):
            self.work.create("Calculator")
        self.desktop.launch.assert_not_called()
        self.desktop.gui.assert_not_called()


if __name__ == "__main__":
    unittest.main()
