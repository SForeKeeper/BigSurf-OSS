# BE201 Wi-Fi boot parsing

Run `python3 -I tools/test-probes.py` on macOS with Apple Clang and C++17. BootCoreTests uses synthetic inputs. The runner supplies no firmware or hardware access.

The [BSD-3-Clause](LICENSE) parser uses [Linux iwlwifi](https://github.com/torvalds/linux/tree/c03c1a14507dfaf8b856c2608f9ac216021fc222/drivers/net/wireless/intel/iwlwifi) as a protocol reference. See the [radio guide](../../docs/RADIO.md) for device requirements.
