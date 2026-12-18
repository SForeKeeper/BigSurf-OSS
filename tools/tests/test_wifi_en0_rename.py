"""#553 rename mapping (tools/wifi-en0-rename.py plan) against the captured Surface files (python3 -I, offline).

Fixtures: NetworkInterfaces-2entries.plist and preferences.plist are the 2026-11-11 captures
(.before-111, byte for byte); NetworkInterfaces-3entries.plist adds the Studio Display XDR's hidden
NCM entry exactly as listed in goal10 run-20261113T175316Z/inert/rename.txt.
"""
import copy
import importlib.util
from pathlib import Path
import plistlib
import unittest

TOOLS = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('wifi_en0_rename', TOOLS / 'wifi-en0-rename.py')
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)

FIX = Path(__file__).resolve().parent / 'fixtures/wifi-en0-rename'
WIFI = bytes.fromhex('9c65ebf5a7c1')
ADAPTER = bytes.fromhex('00e04c5c5938')
XDR = bytes.fromhex('0e1e55bc3f7d')
PREFS = (FIX / 'preferences.plist').read_bytes()
TWO = (FIX / 'NetworkInterfaces-2entries.plist').read_bytes()
THREE = (FIX / 'NetworkInterfaces-3entries.plist').read_bytes()
BE201_SERVICE, ADAPTER_SERVICE = 'A9077B2D-63A3-4486-98D7-D2AEDEAA9198', 'F5E02A94-3BFA-4E5E-826A-5ACC3102DAD8'


def by_mac(ni):
    return {e['IOMACAddress']: e for e in plistlib.loads(ni)['Interfaces']}


def edit(ni, change):
    data = plistlib.loads(ni)
    change(data)
    return plistlib.dumps(data, sort_keys=True)


class Mapping(unittest.TestCase):
    def check_renamed(self, before, after_ni, after_prefs, expected):
        old, new = by_mac(before), by_mac(after_ni)
        self.assertEqual(set(old), set(new))
        for mac, name in expected.items():
            e, o = new[mac], old[mac]
            self.assertEqual((e['BSD Name'], e['IOInterfaceUnit']), (name, int(name[2:])))
            self.assertEqual(e['IOPathMatch'], o['IOPathMatch'].rsplit('/', 1)[0] + '/' + name)
            # nothing else in the entry changes
            rest = lambda x: {k: v for k, v in x.items() if k not in ('BSD Name', 'IOInterfaceUnit', 'IOPathMatch')}
            self.assertEqual(rest(e), rest(o))
        self.assertEqual([e['IOInterfaceUnit'] for e in plistlib.loads(after_ni)['Interfaces']],
                         sorted(int(n[2:]) for n in expected.values()))
        p, q = plistlib.loads(PREFS), plistlib.loads(after_prefs)
        self.assertEqual(q['NetworkServices'][BE201_SERVICE]['Interface']['DeviceName'], 'en0')
        self.assertEqual(q['NetworkServices'][ADAPTER_SERVICE]['Interface']['DeviceName'], expected[ADAPTER])
        # service order (wired first) and everything but the two DeviceNames unchanged
        for s in (BE201_SERVICE, ADAPTER_SERVICE):
            p['NetworkServices'][s]['Interface'].pop('DeviceName'); q['NetworkServices'][s]['Interface'].pop('DeviceName')
        self.assertEqual(p, q)

    def test_two_entries(self):
        ni, prefs, renames, _ = tool.plan(TWO, PREFS, WIFI, live={'en0': ADAPTER, 'en1': WIFI})
        self.assertEqual(renames, {'en1': 'en0', 'en0': 'en1'})
        self.check_renamed(TWO, ni, prefs, {WIFI: 'en0', ADAPTER: 'en1'})

    def test_files_written_under_a_macbookpro_model(self):
        # Platform ID3: configd stamps Model with hw.model; after the identity switch the files carry the new model
        # and the mapping is the same, Model untouched.
        set_model = lambda d: d.update(Model='MacBookPro16,2')
        two, prefs = edit(TWO, set_model), edit(PREFS, set_model)
        ni, new_prefs, renames, _ = tool.plan(two, prefs, WIFI, live={'en0': ADAPTER, 'en1': WIFI})
        self.assertEqual(renames, {'en1': 'en0', 'en0': 'en1'})
        self.assertEqual(by_mac(ni)[WIFI]['BSD Name'], 'en0')
        self.assertEqual((plistlib.loads(ni)['Model'], plistlib.loads(new_prefs)['Model']),
                         ('MacBookPro16,2', 'MacBookPro16,2'))

    def test_three_entries_with_hidden_xdr(self):
        ni, prefs, renames, _ = tool.plan(THREE, PREFS, WIFI, live={'en0': ADAPTER, 'en1': WIFI, 'en2': XDR, 'lo0': b''})
        self.assertEqual(renames, {'en1': 'en0', 'en0': 'en1'})
        self.check_renamed(THREE, ni, prefs, {WIFI: 'en0', ADAPTER: 'en1', XDR: 'en2'})
        self.assertTrue(by_mac(ni)[XDR]['HiddenInterface'])

    def test_xdr_unplugged_now(self):
        # the XDR entry stays in the file while the display is unplugged; only live interfaces are checked
        ni, _, renames, _ = tool.plan(THREE, PREFS, WIFI, live={'en0': ADAPTER, 'en1': WIFI})
        self.assertEqual(by_mac(ni)[XDR]['BSD Name'], 'en2')

    def test_xdr_numbered_before_the_adapter(self):
        def swap(d):
            a, x = d['Interfaces'][0], d['Interfaces'][2]
            for e, n in ((a, 2), (x, 0)):
                e['BSD Name'], e['IOInterfaceUnit'] = f'en{n}', n
                e['IOPathMatch'] = e['IOPathMatch'].rsplit('/', 1)[0] + f'/en{n}'
        three = edit(THREE, swap)
        prefs = edit(PREFS, lambda p: p['NetworkServices'][ADAPTER_SERVICE]['Interface'].update(DeviceName='en2'))
        ni, new_prefs, renames, _ = tool.plan(three, prefs, WIFI)
        self.assertEqual(renames, {'en1': 'en0', 'en0': 'en1'})  # the adapter keeps en2
        self.assertEqual(by_mac(ni)[XDR]['BSD Name'], 'en1')
        self.assertEqual(by_mac(ni)[ADAPTER]['BSD Name'], 'en2')
        self.assertEqual(plistlib.loads(new_prefs)['NetworkServices'][ADAPTER_SERVICE]['Interface']['DeviceName'], 'en2')

    def test_already_applied_is_a_no_op(self):
        ni, prefs, _, _ = tool.plan(THREE, PREFS, WIFI)
        again = tool.plan(ni, prefs, WIFI, live={'en0': WIFI, 'en1': ADAPTER})
        self.assertEqual(again[:3], (ni, prefs, {}))

    def test_unchanged_files_round_trip_byte_for_byte(self):
        # the writer reproduces configd's XML exactly, so only the mapped values differ
        self.assertEqual(plistlib.dumps(plistlib.loads(TWO), sort_keys=True), TWO)
        self.assertEqual(plistlib.dumps(plistlib.loads(PREFS), sort_keys=True), PREFS)

    def test_set_interface_keys_follow_the_device(self):
        def add(p):
            s = next(iter(p['Sets'].values()))
            s['Network']['Interface'] = {'en0': {'Ethernet': {'MTU': 1500}}, 'en1': {'Ethernet': {'MTU': 9000}}}
        _, prefs, _, _ = tool.plan(TWO, edit(PREFS, add), WIFI)
        per = next(iter(plistlib.loads(prefs)['Sets'].values()))['Network']['Interface']
        self.assertEqual(per, {'en1': {'Ethernet': {'MTU': 1500}}, 'en0': {'Ethernet': {'MTU': 9000}}})


class Guard(unittest.TestCase):
    def refused(self, ni=THREE, prefs=PREFS, mac=WIFI, live=None):
        with self.assertRaises(tool.Refused):
            tool.plan(ni, prefs, mac, live)

    def test_wifi_mac_absent(self):
        self.refused(mac=bytes.fromhex('020000000001'))

    def test_wifi_mac_on_a_usb_entry(self):
        self.refused(mac=ADAPTER)

    def test_duplicate_mac(self):
        self.refused(ni=edit(THREE, lambda d: d['Interfaces'][2].update(IOMACAddress=ADAPTER)))

    def test_second_bigsurfwifi_entry(self):
        def add(d):
            e = copy.deepcopy(d['Interfaces'][1]); e.update({'BSD Name': 'en3', 'IOInterfaceUnit': 3,
                'IOMACAddress': bytes.fromhex('020000000003')}); e['IOPathMatch'] = e['IOPathMatch'][:-3] + 'en3'
            d['Interfaces'].append(e)
        self.refused(ni=edit(THREE, add))

    def test_unknown_bus(self):
        def add(d):
            e = copy.deepcopy(d['Interfaces'][0]); e.update({'BSD Name': 'en3', 'IOInterfaceUnit': 3,
                'IOMACAddress': bytes.fromhex('020000000004'),
                'IOPathMatch': 'IOService:/AppleACPIPlatformExpert/PC00/AppleACPIPCI/RP05@1C,4/IOPP/ethernet@0/en3'})
            d['Interfaces'].append(e)
        self.refused(ni=edit(THREE, add))

    def test_name_not_prefix_plus_unit(self):
        self.refused(ni=edit(THREE, lambda d: d['Interfaces'][2].update(IOInterfaceUnit=5)))

    def test_path_suffix_differs(self):
        self.refused(ni=edit(THREE, lambda d: d['Interfaces'][2].update(IOPathMatch=d['Interfaces'][2]['IOPathMatch'][:-1] + '7')))

    def test_live_mac_differs_from_entry(self):
        self.refused(live={'en0': XDR, 'en1': WIFI})

    def test_be201_not_live_under_its_name(self):
        self.refused(live={'en0': ADAPTER})

    def test_other_reference_in_preferences(self):
        self.refused(prefs=edit(PREFS, lambda p: p['System'].update(BigSurfNote='en1')))

    def test_no_interfaces(self):
        self.refused(ni=plistlib.dumps({'Interfaces': []}))


if __name__ == '__main__':
    unittest.main()
