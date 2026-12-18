"""Exercise production parsing/capture guard only; never opens or submits to xe."""
import ctypes
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class ClientGuards(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="xe-timeout-guards-")
        lib = Path(cls.tmp.name) / "guard.dylib"
        subprocess.run(["xcrun", "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-dynamiclib", str(ROOT / "tools/xe-timeout-client/guard.c"),
                        "-o", str(lib)], check=True)
        cls.lib = ctypes.CDLL(str(lib))
        cls.lib.client_parse.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_char_p)]
        cls.lib.client_parse.restype = ctypes.c_int
        cls.lib.client_capture_empty.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_size_t]
        cls.lib.client_capture_empty.restype = ctypes.c_int

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def parse(self, *args):
        argv = (ctypes.c_char_p * (len(args) + 1))(b"xe-timeout-client", *args)
        return self.lib.client_parse(len(argv), argv)

    def test_exactly_one_mode(self):
        self.assertEqual(self.parse(b"--wait"), 2)
        self.assertEqual(self.parse(b"--die"), 3)
        self.assertEqual(self.parse(b"--help"), 1)
        for args in [(), (b"--wait", b"--die"), (b"--die", b"--wait"),
                     (b"--wait", b"--wait"), (b"--die", b"--die"),
                     (b"--count=1",), (b"--wait=1",), (b"--loop",),
                     (b"--help", b"--wait"), (b"",)]:
            with self.subTest(args=args):
                self.assertEqual(self.parse(*args), 0)

    def test_empty_is_exact_sysctl_string(self):
        self.assertEqual(self.lib.client_capture_empty(0, b"\0", 1), 1)
        for data, size in [(b"", 0), (b"\n\0", 2), (b" \0", 2),
                           (b"tdr-capture seq=1\0", 18), (b"\0\0", 2),
                           (b"x", 1), (None, 1)]:
            with self.subTest(data=data, size=size):
                self.assertEqual(self.lib.client_capture_empty(0, data, size), 0)

    def test_failed_read_is_closed_even_with_empty_buffer(self):
        for error in [-1, 1, 2, 12]:
            self.assertEqual(self.lib.client_capture_empty(error, b"\0", 1), 0)


if __name__ == "__main__":
    unittest.main()
