# SPDX-License-Identifier: BSD-3-Clause
"""Run the WPA2 process fixture from tools/test-be201-wpa2-process.py through one AP outage."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("process_build", type=Path, help="output directory of the WPA2 process fixture")
    args = parser.parse_args()
    binary = args.process_build.resolve() / "source/wpa_supplicant/wpa_supplicant"
    with tempfile.TemporaryDirectory() as directory:
        config = Path(directory) / "station.conf"
        config.write_text('network={\n ssid="lab"\n psk="test-passphrase"\n key_mgmt=WPA-PSK\n'
                          ' proto=RSN\n pairwise=CCMP\n group=CCMP\n}\n')
        env = dict(os.environ, BIGSURF_TEST_PURE_BEACON_LOSS="1", ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
                   UBSAN_OPTIONS="halt_on_error=1")
        # The AP ends the station event loop after it verifies fresh keys and
        # data. A stranded station stays in its event loop and times out.
        result = subprocess.run([binary, "-D", "bigsurf", "-i", "en7", "-c", config], env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)
        sys.stdout.write(result.stdout)
        result.check_returncode()
        if "PASS pure beacon loss, empty scan and authorized rejoin" not in result.stdout.splitlines():
            raise SystemExit("AP did not verify the second authorized connection")


if __name__ == "__main__":
    main()
