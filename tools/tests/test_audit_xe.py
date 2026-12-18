"""Unit tests for tools/audit-xe.py on synthetic Mach-O objects (python3 -I).

Every fixture is built here with xcrun clang/ld from small C/C++ files: a fake
25G241 KDK (KPI symbolsets as objects whose undefined names are the exports, a
family binary with defined exports, a kernel, a dylib + dSYM for DWARF slots), a
candidate kext bundle with its `ld -r` object, and a firmware table. Nothing
from refs/ or the real KDK is read except where a test says so and skips
without it.
"""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('audit_xe', TOOLS / 'audit-xe.py')
audit = importlib.util.module_from_spec(spec)
spec.loader.exec_module(audit)

ENV = audit.tool_env(None)
TARGET = ['-target', 'x86_64-apple-macos11.0']
REAL_SDK = TOOLS.parent / 'build/typecover-deps/MacKernelSDK'


def sh(*argv, cwd=None):
    subprocess.run([str(a) for a in argv], check=True, env=ENV, cwd=cwd, capture_output=True, text=True)


def cc(source, obj, *flags, cxx=False):
    sh('xcrun', 'clang++' if cxx else 'clang', *TARGET, *flags, '-c', source, '-o', obj)


def write(path, text):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    return path


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def by_name(results):
    return {r['check']: r for r in results}


# Names each fake symbolset exports (as undefined references, like the real ones).
SYMBOLSET_NAMES = {
    'com.apple.kpi.bsd': ['sysctl_register_oid', 'nanotime'],
    'com.apple.kpi.iokit': ['IOLog', 'IOMalloc'],
    'com.apple.kpi.libkern': ['printf', 'memcpy', 'kmod_info', 'unlisted_libkern'],
    'com.apple.kpi.mach': ['thread_block'],
    'com.apple.kpi.unsupported': ['cpu_number'],
}
PRIVATE_NAMES = ['private_only_fn']


def plist_info(**overrides):
    info = {
        'CFBundleDevelopmentRegion': 'English', 'CFBundleExecutable': 'BigSurfXe',
        'CFBundleIdentifier': 'org.bigsurf.BigSurfXe', 'CFBundleInfoDictionaryVersion': '6.0',
        'CFBundleName': 'BigSurfXe', 'CFBundlePackageType': 'KEXT',
        'CFBundleShortVersionString': '0.1.0', 'CFBundleVersion': '0.1.0',
        'OSBundleCompatibleVersion': '0.1.0',
        'IOKitPersonalities': {'BigSurfXe': dict(audit.PERSONALITY)},
        'OSBundleLibraries': dict(audit.LIBRARIES),
        'OSBundleRequired': 'Root',
    }
    info.update(overrides)
    return info


class Fixture:
    """Synthetic KDK + profile + allow list shared by the tests."""

    def __init__(self, root):
        self.root = root
        self.kdk = root / 'kdk'
        self.deps = root / 'deps'           # no MacKernelSDK: libkmod set stays empty
        self.profile = {'kdk_files': {}, 'libraries': {}}
        src = root / 'src'
        for library, names in SYMBOLSET_NAMES.items():
            self.symbolset(audit.SYMBOLSETS[library], library, names, src)
            self.profile['libraries'][library] = audit.SYMBOLSETS[library]
        self.symbolset(audit.PLUGINS + '/Private.kext/Private', audit.PRIVATE, PRIVATE_NAMES, src)
        family = audit.FAMILIES['com.apple.iokit.IOPCIFamily']
        body = 'int IOPCIExportedFn(void) { return 1; }\nint IOPCIOther(void) { return 2; }\n'
        (self.kdk / family).parent.mkdir(parents=True, exist_ok=True)
        cc(write(src / 'pci.c', body), self.kdk / family)
        self.bundle_plist(Path(family).parent.parent / 'Info.plist', 'com.apple.iokit.IOPCIFamily', '2.9', '1.0.0b1')
        self.pin(family)
        self.profile['libraries']['com.apple.iokit.IOPCIFamily'] = family
        # Lane D D2 K3: IOGraphicsFamily (IOAccelerator) is mapped under uapi_libraries, not libraries (preflight-xe
        # pins that map to the D3 six). A shallow bundle, as on 25G241: Info.plist next to the binary.
        graphics = audit.FAMILIES['com.apple.iokit.IOGraphicsFamily']
        (self.kdk / graphics).parent.mkdir(parents=True, exist_ok=True)
        cc(write(src / 'graphics.c', 'int IOAccelExportedFn(void) { return 3; }\n'), self.kdk / graphics)
        self.bundle_plist(Path(graphics).parent / 'Info.plist', 'com.apple.iokit.IOGraphicsFamily', '600', '1.0.0b1')
        self.pin(graphics)
        self.profile['uapi_libraries'] = {'com.apple.iokit.IOGraphicsFamily': graphics}
        (self.kdk / audit.KERNEL).parent.mkdir(parents=True, exist_ok=True)
        cc(write(src / 'kernel.c', 'int kernel_only_global = 1;\n'), self.kdk / audit.KERNEL)
        self.pin(audit.KERNEL)
        self.allow = write(root / 'kpi-allow.txt', '# test allow list\n'
                           '_printf\tcom.apple.kpi.libkern\tISO C\n'
                           '_memcpy\tcom.apple.kpi.libkern\tISO C\n')

    def symbolset(self, relative, bundle_id, names, src):
        lines = ''.join(f'extern void {n}(void);\n' for n in names)
        refs = ', '.join(f'(void *)&{n}' for n in names)
        source = write(src / (Path(relative).name + '.c'),
                       lines + f'static __attribute__((used)) void *symbolset_refs[] = {{ {refs} }};\n')
        out = self.kdk / relative
        out.parent.mkdir(parents=True, exist_ok=True)
        cc(source, out, '-fno-builtin', '-w')
        self.bundle_plist(Path(relative).parent / 'Info.plist', bundle_id, '25.6.0', '8.0.0b1')
        self.pin(relative)

    def bundle_plist(self, relative, bundle_id, version, compat):
        path = self.kdk / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(plistlib.dumps({'CFBundleIdentifier': bundle_id, 'CFBundleVersion': version,
                                         'OSBundleCompatibleVersion': compat}))

    def pin(self, relative):
        self.profile['kdk_files'][relative] = sha(self.kdk / relative)


class Candidate:
    """A synthetic kext bundle built from C units through `ld -r` and a kext link."""

    def __init__(self, root, units, info=None, extra_objects=()):
        root.mkdir(parents=True)
        self.root = root
        glue = write(root / 'kmod.c', 'int kmod_info; int _realmain; int _antimain;\n')
        self.objects, self.c_objects = [], []
        for name, (text, is_c) in units.items():
            obj = root / (name + '.o')
            cc(write(root / (name + '.c'), text), obj, '-fvisibility=hidden')
            self.objects.append(obj)
            if is_c:
                self.c_objects.append(obj)
        kmod = root / 'kmod.o'
        cc(glue, kmod, '-fvisibility=hidden')
        self.all_object = root / 'BigSurfXe_all.o'
        sh('xcrun', 'ld', '-r', '-arch', 'x86_64', *self.objects, kmod, '-o', self.all_object)
        self.bundle = root / 'BigSurfXe.kext'
        macos = self.bundle / 'Contents/MacOS'
        macos.mkdir(parents=True)
        sh('xcrun', 'clang', *TARGET, '-nostdlib', '-Wl,-kext', '-Wl,-static', '-Wl,-undefined,dynamic_lookup',
           self.all_object, *extra_objects, '-o', macos / 'BigSurfXe')
        (self.bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps(info or plist_info(), sort_keys=False))


GOOD_C = '''
int printf(const char *, ...);
void *memcpy(void *, const void *, unsigned long);
static int local_helper(int x) { return x + 1; }
int xe_entry(char *d, const char *s, unsigned long n) { memcpy(d, s, n); return printf("x") + local_helper(1); }
'''
GOOD_CXX_LIKE = '''
int IOLog(const char *, ...);
int IOPCIExportedFn(void);
int glue_entry(void) { return IOLog("y") + IOPCIExportedFn(); }
'''


class CandidateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.root = Path(cls.temp.name)
        cls.fx = Fixture(cls.root)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_audit(self, name, units, info=None, c_objects=True, objects=True):
        cand = Candidate(self.root / name, units, info)
        return by_name(audit.audit_candidate(
            cand.bundle, cand.all_object, self.fx.kdk, self.fx.profile, ENV,
            c_objects=cand.c_objects if c_objects else None,
            objects=cand.objects if objects else None, allow_path=self.fx.allow, deps=self.fx.deps))

    def test_clean_candidate_passes_every_check(self):
        results = self.run_audit('clean', {'xe': (GOOD_C, True), 'glue': (GOOD_CXX_LIKE, False)})
        for name in ('T-PLIST', 'T-KPI', 'T-ALLOW', 'T-SHADOW', 'T-CLOSURE'):
            self.assertTrue(results[name]['pass'], (name, results[name]['details']))
        self.assertEqual(results['T-ALLOW']['details']['c_undefined'], 2)
        self.assertIn('_kmod_info', results['T-SHADOW']['details']['kmod_allowed'])

    def test_metaclass_of_ioclass_must_be_defined(self):
        meta = ('__attribute__((visibility("hidden"))) int bsxe_meta __asm__("__ZN9BigSurfXe9metaClassE") = 1;\n'
                '__attribute__((visibility("hidden"))) int bsxe_gmeta __asm__("__ZN9BigSurfXe10gMetaClassE") = 1;\n')
        good = self.run_audit('meta-ok', {'xe': (GOOD_C, True), 'svc': (meta, False)})['T-METACLASS']
        self.assertTrue(good['pass'], good['details'])
        self.assertEqual(good['details']['ioclasses'], ['BigSurfXe'])
        dropped = self.run_audit('meta-none', {'xe': (GOOD_C, True)})['T-METACLASS']
        self.assertFalse(dropped['pass'])
        self.assertEqual(sorted(dropped['details']['missing']['BigSurfXe']),
                         ['__ZN9BigSurfXe10gMetaClassE', '__ZN9BigSurfXe9metaClassE'])
        half = self.run_audit('meta-half', {'xe': (GOOD_C, True), 'svc': (meta.split('\n')[0] + '\n', False)})
        self.assertFalse(half['T-METACLASS']['pass'])

    def test_unresolved_symbol_fails_t_kpi(self):
        units = {'xe': (GOOD_C + 'int not_exported_anywhere(void);\n'
                        'int use_missing(void) { return not_exported_anywhere(); }\n', True)}
        results = self.run_audit('unresolved', units)
        self.assertFalse(results['T-KPI']['pass'])
        self.assertEqual(results['T-KPI']['details']['missing'], ['_not_exported_anywhere'])

    def test_private_kpi_is_unresolved_and_named(self):
        units = {'glue': ('int private_only_fn(void);\nint p(void) { return private_only_fn(); }\n', False)}
        results = self.run_audit('private', units)
        self.assertFalse(results['T-KPI']['pass'])
        self.assertEqual(results['T-KPI']['details']['private_only'], ['_private_only_fn'])

    def test_forbidden_console_symbol_fails_t_kpi(self):
        units = {'glue': ('extern int PE_state;\nint q(void) { return PE_state; }\n', False)}
        results = self.run_audit('forbidden', units)
        self.assertFalse(results['T-KPI']['pass'])
        self.assertEqual(results['T-KPI']['details']['forbidden'], ['_PE_state'])

    def test_c_undefined_outside_allow_list_fails_t_allow(self):
        units = {'xe': (GOOD_C + 'int unlisted_libkern(void);\n'
                        'int u(void) { return unlisted_libkern(); }\n', True)}
        results = self.run_audit('unlisted', units)
        self.assertTrue(results['T-KPI']['pass'])
        self.assertFalse(results['T-ALLOW']['pass'])
        self.assertIn('_unlisted_libkern', results['T-ALLOW']['details']['unlisted'])

    def test_same_undefined_from_non_c_object_needs_no_entry(self):
        units = {'xe': (GOOD_C, True), 'glue': ('int unlisted_libkern(void);\n'
                                                 'int u(void) { return unlisted_libkern(); }\n', False)}
        self.assertTrue(self.run_audit('cxxonly', units)['T-ALLOW']['pass'])

    def test_missing_c_object_list_fails_closed(self):
        results = self.run_audit('nolist', {'xe': (GOOD_C, True)}, c_objects=False)
        self.assertFalse(results['T-ALLOW']['pass'])

    def test_stale_allow_entry_fails(self):
        bad = write(self.root / 'bad-allow.txt', '_printf\tcom.apple.kpi.mach\twrong library\n')
        cand = Candidate(self.root / 'stale', {'xe': (GOOD_C, True)})
        results = by_name(audit.audit_candidate(cand.bundle, cand.all_object, self.fx.kdk, self.fx.profile,
                                                ENV, c_objects=cand.c_objects, allow_path=bad,
                                                deps=self.fx.deps))
        self.assertFalse(results['T-ALLOW']['pass'])
        self.assertEqual(results['T-ALLOW']['details']['entry_problems'][0]['entry'], '_printf')

    def test_hidden_definition_of_kernel_export_fails_t_shadow(self):
        # I-094 shape: a FreeBSD-side definition, hidden by -fvisibility=hidden,
        # that the kext's own callers bind to instead of XNU's export.
        units = {'xe': (GOOD_C, True), 'shim': (
            'int sysctl_register_oid(void *oid) { return oid != 0; }\n'
            'int caller(void) { return sysctl_register_oid(0); }\n'
            'static int nanotime(void) { return 0; }\nint t(void) { return nanotime(); }\n'
            'int kernel_only_global = 2;\n', True)}
        results = self.run_audit('shadow', units)
        shadow = results['T-SHADOW']
        self.assertFalse(shadow['pass'])
        self.assertEqual(list(shadow['details']['shadowed']), ['_sysctl_register_oid'])
        self.assertEqual(shadow['details']['shadowed']['_sysctl_register_oid'], ['BSDKernel', 'com.apple.kpi.bsd'])
        # Hidden in the final binary, so a final-binary-only check (WTL model) misses it.
        self.assertEqual(shadow['details']['shadowed_in_binary'], {})
        self.assertEqual(shadow['details']['kernel_only_overlap_info'], ['_kernel_only_global'])

    def test_default_visibility_shadow_is_seen_in_binary_too(self):
        units = {'shim': ('__attribute__((visibility("default"))) int IOLog(const char *f, ...) { return 0; }\n', True)}
        shadow = self.run_audit('shadowext', units)['T-SHADOW']
        self.assertFalse(shadow['pass'])
        self.assertIn('_IOLog', shadow['details']['shadowed_in_binary'])

    def test_closure_reports_unreferenced_objects(self):
        units = {'xe': (GOOD_C, True), 'agp': ('int nmx_agp_unused(void) { return 0; }\n', True)}
        closure = self.run_audit('closure', units)['T-CLOSURE']
        self.assertTrue(closure['pass'])
        self.assertEqual([Path(p).name for p in closure['details']['unreferenced']], ['agp.o', 'xe.o'])

    def test_bad_plists_fail_t_plist(self):
        cases = {
            'pcimatch': plist_info(IOKitPersonalities={'BigSurfXe': dict(audit.PERSONALITY, IOPCIMatch='0x64a08086')}),
            'pciprovider': plist_info(IOKitPersonalities={'BigSurfXe': dict(audit.PERSONALITY, IOProviderClass='IOPCIDevice')}),
            'bundleid': plist_info(CFBundleIdentifier='org.bigsurf.Xe'),
            'libversion': plist_info(OSBundleLibraries=dict(audit.LIBRARIES, **{'com.apple.kpi.bsd': '11.0.0'})),
            'extralib': plist_info(OSBundleLibraries=dict(audit.LIBRARIES, **{'com.apple.iokit.IOACPIFamily': '1.4'})),
            'twopersonalities': plist_info(IOKitPersonalities={'BigSurfXe': dict(audit.PERSONALITY),
                                                               'Arm': dict(audit.PERSONALITY)}),
            'armresource': plist_info(IOKitPersonalities={'BigSurfXe': dict(audit.PERSONALITY, IOResourceMatch='BigSurfXeArm')}),
        }
        for name, info in cases.items():
            with self.subTest(name):
                cand = Candidate(self.root / ('plist-' + name), {'xe': (GOOD_C, True)}, info)
                result, _, _ = audit.audit_plist(cand.bundle)
                self.assertFalse(result['pass'], name)
        info = plist_info()
        reordered = {k: info[k] for k in reversed(list(info))}
        self.assertTrue(audit.plist_problems(reordered))
        self.assertEqual(audit.plist_problems(plist_info()), [])

    def test_unpinned_or_changed_kdk_file_is_fatal(self):
        cand = Candidate(self.root / 'pin', {'xe': (GOOD_C, True)})
        profile = json.loads(json.dumps(self.fx.profile))
        profile['kdk_files'][audit.SYMBOLSETS['com.apple.kpi.mach']] = '0' * 64
        with self.assertRaisesRegex(ValueError, 'hash mismatch'):
            audit.audit_candidate(cand.bundle, cand.all_object, self.fx.kdk, profile, ENV,
                                  c_objects=[], allow_path=self.fx.allow, deps=self.fx.deps)
        del profile['kdk_files'][audit.SYMBOLSETS['com.apple.kpi.mach']]
        with self.assertRaisesRegex(ValueError, 'not pinned'):
            audit.audit_candidate(cand.bundle, cand.all_object, self.fx.kdk, profile, ENV,
                                  c_objects=[], allow_path=self.fx.allow, deps=self.fx.deps)

    def test_derive_counts_versions_and_allow_entries(self):
        record = audit.derive_kpi(self.fx.kdk, self.fx.deps, self.fx.profile, ENV, allow_path=self.fx.allow)
        checks = by_name(record['checks'])
        self.assertTrue(all(c['pass'] for c in record['checks']), record['checks'])
        self.assertEqual(record['libraries']['com.apple.kpi.libkern']['exports'], 4)
        self.assertEqual(record['libraries']['com.apple.iokit.IOPCIFamily']['exports'], 2)
        self.assertNotIn('com.apple.iokit.IOGraphicsFamily', record['libraries'])
        self.assertIn('Private', record['shadow_sets'])
        self.assertEqual(checks['T-ALLOW-ENTRIES']['details']['entries'], 2)

    def test_boot_kc_refuses_graphics_family(self):
        # PLAN-ADDENDA A-HW1-1: a clean candidate passes T-BOOTKC
        results = self.run_audit('bootkc-good', {'xe': (GOOD_C, True)})
        self.assertTrue(results['T-BOOTKC']['pass'], results['T-BOOTKC']['details'])
        # an IOGraphicsFamily import fails it (and T-KPI: the library is not declared)
        unit = 'int IOAccelExportedFn(void);\nint accel_entry(void) { return IOAccelExportedFn(); }\n'
        results = self.run_audit('bootkc-import', {'xe': (GOOD_C, True), 'accel': (unit, False)})
        self.assertFalse(results['T-BOOTKC']['pass'])
        self.assertEqual(results['T-BOOTKC']['details']['imports_from_non_boot_kc'],
                         {'com.apple.iokit.IOGraphicsFamily': ['_IOAccelExportedFn']})
        self.assertIn('_IOAccelExportedFn', results['T-KPI']['details']['missing'])
        # declaring it (K3's plist) fails it too
        info = plist_info(OSBundleLibraries=dict(audit.LIBRARIES, **{'com.apple.iokit.IOGraphicsFamily': '1.0.0b1'}))
        results = self.run_audit('bootkc-declared', {'xe': (GOOD_C, True)}, info=info)
        self.assertFalse(results['T-BOOTKC']['pass'])
        self.assertEqual(results['T-BOOTKC']['details']['declared_outside_boot_kc'], ['com.apple.iokit.IOGraphicsFamily'])
        # an unmapped non-Boot-KC family cannot be checked: fail closed
        profile = json.loads(json.dumps(self.fx.profile))
        del profile['uapi_libraries']
        results = by_name(self.run_audit_profile('bootkc-unmapped', profile))
        self.assertFalse(results['T-BOOTKC']['pass'])

    def run_audit_profile(self, name, profile):
        cand = Candidate(self.root / name, {'xe': (GOOD_C, True)})
        return audit.audit_candidate(cand.bundle, cand.all_object, self.fx.kdk, profile, ENV, c_objects=[],
                                     allow_path=self.fx.allow, deps=self.fx.deps)

    def test_derive_rejects_version_outside_library_window(self):
        kdk = self.root / 'kdk-old'
        shutil.copytree(self.fx.kdk, kdk)
        plist = kdk / Path(audit.FAMILIES['com.apple.iokit.IOPCIFamily']).parent.parent / 'Info.plist'
        plist.write_bytes(plistlib.dumps({'CFBundleIdentifier': 'com.apple.iokit.IOPCIFamily',
                                          'CFBundleVersion': '2.8', 'OSBundleCompatibleVersion': '1.0.0b1'}))
        record = audit.derive_kpi(kdk, self.fx.deps, self.fx.profile, ENV, allow_path=self.fx.allow)
        self.assertFalse(by_name(record['checks'])['T-KPI-VERSION.com.apple.iokit.IOPCIFamily']['pass'])


class FormatTests(unittest.TestCase):
    def test_kext_versions_order_like_oskext(self):
        v = audit.kext_version
        self.assertLess(v('8.0.0b1'), v('8.0.0'))
        self.assertLess(v('8.0.0d0'), v('8.0.0a1'))
        self.assertLess(v('7.0'), v('8.0.0'))
        self.assertLess(v('2.9'), v('25.6.0'))
        self.assertEqual(v('2.9'), v('2.9.0'))
        with self.assertRaises(ValueError):
            v('8.0.0-beta')

    def test_allow_list_format_errors(self):
        with tempfile.TemporaryDirectory() as temp:
            for text, message in [('_a com.apple.kpi.mach reason\n', 'expected'),
                                  ('a\tcom.apple.kpi.mach\tr\n', 'Mach-O name'),
                                  ('_a\tcom.apple.kpi.private\tr\n', 'not declared'),
                                  ('_a\tcom.apple.kpi.mach\tr\n_a\tcom.apple.kpi.mach\tr\n', 'duplicate')]:
                path = write(Path(temp) / 'allow.txt', text)
                with self.assertRaisesRegex(ValueError, message):
                    audit.load_allow(path)

    def test_repository_allow_list_parses(self):
        entries = audit.load_allow(audit.DEFAULT_ALLOW)
        self.assertGreater(len(entries), 60)
        self.assertNotIn('_strstr', entries)
        self.assertNotIn('_microtime', entries)

    def test_evidence_record_shape_and_no_overwrite(self):
        with tempfile.TemporaryDirectory() as temp:
            record = audit.evidence_record('derive', [audit.check('T-X', True, n=1)], [Path(__file__)])
            for key in ('schema', 'tool', 'tool_sha256', 'kind', 'created', 'target', 'inputs',
                        'checks', 'pass', 'hardware_qualified', 'installation_performed'):
                self.assertIn(key, record)
            self.assertFalse(record['hardware_qualified'])
            out = Path(temp) / 'e.json'
            audit.write_new(out, record)
            with self.assertRaisesRegex(ValueError, 'overwrite'):
                audit.write_new(out, record)


FAKE_H = '''#pragma once
class Fake {
public:
    virtual ~Fake();
    virtual int alpha();
    virtual int %s();
    virtual int %s();
    virtual int extra();
    int plain();
};
'''
FAKE_IMPL = '''#include "Fake.h"
Fake::~Fake() {}
int Fake::alpha() { return 1; }
int Fake::beta() { return 2; }
int Fake::gamma() { return 3; }
int Fake::extra() { return 4; }
int Fake::plain() { return 5; }
Fake *make_fake() { return new Fake; }
'''
PROBE = '''#include "Fake.h"
extern "C" {
__attribute__((used)) auto xe_slot_Fake_alpha = &Fake::alpha;
__attribute__((used)) auto xe_slot_Fake_beta = &Fake::beta;
__attribute__((used)) auto xe_slot_Fake_gamma = &Fake::gamma;
}
'''


class AbiTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.root = Path(cls.temp.name)
        # "KDK": a dylib with DWARF for the release layout alpha, beta, gamma.
        kdk_src = cls.root / 'kdksrc'
        write(kdk_src / 'Fake.h', FAKE_H % ('beta', 'gamma'))
        write(kdk_src / 'impl.cpp', FAKE_IMPL)
        cls.kdk = cls.root / 'kdk'
        lib = cls.kdk / 'System/Library/Fake/libfake.dylib'
        lib.parent.mkdir(parents=True)
        cc(kdk_src / 'impl.cpp', kdk_src / 'impl.o', '-std=c++17', '-g', cxx=True)
        sh('xcrun', 'clang++', *TARGET, '-dynamiclib', kdk_src / 'impl.o', '-o', lib)
        sh('xcrun', 'dsymutil', lib, '-o', cls.kdk / 'System/Library/Fake/libfake.dylib.dSYM')
        cls.binary_rel = 'System/Library/Fake/libfake.dylib'
        cls.dwarf_rel = 'System/Library/Fake/libfake.dylib.dSYM/Contents/Resources/DWARF/libfake.dylib'
        cls.profile = {'kdk_files': {r: sha(cls.kdk / r) for r in (cls.binary_rel, cls.dwarf_rel)}}

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def make_root(self, name, order=('beta', 'gamma'), slots=(2, 3, 4), linkage_beta='_ZN4Fake4betaEv'):
        root = self.root / name
        sdk = root / 'sdk'
        write(sdk / 'Headers/Fake.h', FAKE_H % order)
        abi = root / 'tests/abi'
        write(abi / 'AbiProbe.cpp', PROBE)
        entries = [{'name': 'Fake_alpha', 'class': 'Fake', 'method': 'alpha', 'linkage': '_ZN4Fake5alphaEv',
                    'dwarf': 'lib', 'slot': slots[0]},
                   {'name': 'Fake_beta', 'class': 'Fake', 'method': 'beta', 'linkage': linkage_beta,
                    'dwarf': 'lib', 'slot': slots[1]},
                   {'name': 'Fake_gamma', 'class': 'Fake', 'method': 'gamma', 'linkage': '_ZN4Fake5gammaEv',
                    'dwarf': 'lib', 'slot': slots[2]}]
        write(abi / 'slots.json', json.dumps({'schema': 1, 'probe': 'AbiProbe.cpp', 'prefix': 'xe_slot_',
                                              'dwarf': {'lib': self.dwarf_rel},
                                              'uuid_pairs': [[self.binary_rel, self.dwarf_rel]],
                                              'entries': entries}))
        flags = [*TARGET, '-std=c++17', '-I', str(sdk / 'Headers')]
        return root, sdk, flags

    def run_abi(self, root, sdk, flags, units=None):
        return by_name(audit.audit_abi(root, self.kdk, self.profile, ENV, sdk, flags=flags,
                                       cxx_units=units, gpu_reference=None))

    def test_matching_layout_passes_and_uuid_pairs(self):
        unit = write(self.root / 'units/good.cpp', '#include "Fake.h"\nint use(Fake *f) { return f->alpha() + f->beta() + f->plain(); }\n')
        results = self.run_abi(*self.make_root('good'), units=[unit])
        self.assertTrue(results['T-ABI']['pass'], results['T-ABI']['details'])
        self.assertTrue(results['UUID.libfake.dylib']['pass'])
        self.assertTrue(results['T-ABI-COVER']['pass'], results['T-ABI-COVER']['details'])
        self.assertEqual(results['T-ABI-COVER']['details']['units'][str(unit)], 2)

    def test_header_layout_drift_fails_t_abi(self):
        # The SDK header swaps two virtuals: compiler slots disagree with release DWARF.
        results = self.run_abi(*self.make_root('drift', order=('gamma', 'beta')))
        self.assertFalse(results['T-ABI']['pass'])
        bad = {m['name']: m for m in results['T-ABI']['details']['mismatches']}
        self.assertEqual(set(bad), {'Fake_beta', 'Fake_gamma'})
        self.assertEqual(bad['Fake_beta']['compiler'], 4)
        self.assertEqual(bad['Fake_beta']['dwarf'], [3])

    def test_wrong_expected_slot_fails_t_abi(self):
        results = self.run_abi(*self.make_root('table', slots=(2, 9, 4)))
        self.assertFalse(results['T-ABI']['pass'])
        self.assertEqual([m['name'] for m in results['T-ABI']['details']['mismatches']], ['Fake_beta'])

    def test_wrong_linkage_fails_t_abi(self):
        results = self.run_abi(*self.make_root('linkage', linkage_beta='_ZN4Fake4betaEi'))
        self.assertFalse(results['T-ABI']['pass'])

    def test_unprobed_virtual_call_fails_t_abi_cover(self):
        unit = write(self.root / 'units/extra.cpp', '#include "Fake.h"\nint use(Fake *f) { return f->extra(); }\n')
        root, sdk, flags = self.make_root('cover')
        results = self.run_abi(root, sdk, flags, units=[unit])
        self.assertFalse(results['T-ABI-COVER']['pass'])
        self.assertIn('_ZN4Fake5extraEv', results['T-ABI-COVER']['details']['uncovered'])
        self.assertNotIn('forbidden', results['T-ABI-COVER']['details']['uncovered']['_ZN4Fake5extraEv'])
        table_path = root / 'tests/abi/slots.json'
        table = json.loads(table_path.read_text())
        table['forbidden_classes'] = {'Fake': 'layout differs (test)'}
        table_path.write_text(json.dumps(table))
        row = self.run_abi(root, sdk, flags, units=[unit])['T-ABI-COVER']['details']['uncovered']['_ZN4Fake5extraEv']
        self.assertEqual(row['forbidden'], 'layout differs (test)')

    def test_no_units_fails_closed(self):
        self.assertFalse(self.run_abi(*self.make_root('nounits'))['T-ABI-COVER']['pass'])

    @unittest.skipUnless((REAL_SDK / 'Headers/IOKit/IOService.h').is_file(), 'pinned MacKernelSDK not extracted')
    def test_real_sdk_virtual_call_detection(self):
        unit = write(self.root / 'units/iokit.cpp', '''#include <IOKit/pci/IOPCIDevice.h>
bool f(IOService *p) {
    IOPCIDevice *d = OSDynamicCast(IOPCIDevice, p);
    d->setBusMasterEnable(true);
    (void)d->configRead32(0x10);          // IOByteCount overload: non-virtual inline
    return p->message(0, nullptr) == 0;   // virtual, deliberately not in AbiProbe
}
''')
        flags = audit.kernel_cxx_flags(REAL_SDK / 'Headers', ENV)
        calls = audit.virtual_calls(audit.ast_json(unit, flags, ENV), REAL_SDK / 'Headers')
        self.assertEqual(set(calls), {'_ZN11IOPCIDevice18setBusMasterEnableEb',
                                      '_ZN9IOService7messageEjPS_Pv'})
        table = audit.load_abi_table(audit.DEFAULT_ABI)
        known = {e['linkage'] for e in table['entries']}
        self.assertIn('_ZN11IOPCIDevice18setBusMasterEnableEb', known)
        self.assertNotIn('_ZN9IOService7messageEjPS_Pv', known)

    def test_repository_table_matches_gpu_slots(self):
        table = audit.load_abi_table(audit.DEFAULT_ABI)
        gpu = audit.gpu_slots()
        shared = {e['gpu_slot']: e['slot'] for e in table['entries'] if e.get('gpu_slot')}
        self.assertEqual(len(shared), len(gpu))
        self.assertEqual(shared, gpu)


LAYOUT_H = '''#pragma once
class Base {
public:
    virtual ~Base();
    virtual int one();
    virtual int two();
%s};
struct Args {
    int count;
%s    long value;
};
'''
LAYOUT_IMPL = '''#include "Layout.h"
Base::~Base() {}
int Base::one() { return 1; }
int Base::two() { return 2; }
long take(Args *a) { return a->value + a->count; }
int kdk_after_vtable = 7;
'''
LAYOUT_PROBE = '''#include "Layout.h"
class XeProbeBase : public Base {
public:
    ~XeProbeBase() override;
};
XeProbeBase::~XeProbeBase() {}
extern "C" {
__attribute__((used)) auto xe_slot_Base_one = &Base::one;
__attribute__((used)) unsigned long xe_off_Args_count = __builtin_offsetof(Args, count);
__attribute__((used)) unsigned long xe_off_Args_value = __builtin_offsetof(Args, value);
__attribute__((used)) unsigned long xe_off_Args__size = sizeof(Args);
}
'''


class AbiLayoutTests(unittest.TestCase):
    """Lane D D2 K3: T-ABI-VTABLE (subclass vtable length vs the release superclass vtable), T-ABI-STRUCT
    (offsetof/sizeof vs release DWARF) and T-ABI-OVERRIDE (overridden SDK virtuals must be probed)."""

    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.root = Path(cls.temp.name)
        src = cls.root / 'kdksrc'
        write(src / 'Layout.h', LAYOUT_H % ('', ''))
        write(src / 'impl.cpp', LAYOUT_IMPL)
        cls.kdk = cls.root / 'kdk'
        lib = cls.kdk / 'System/Library/Layout/liblayout.dylib'
        lib.parent.mkdir(parents=True)
        cc(src / 'impl.cpp', src / 'impl.o', '-std=c++17', '-g', '-fno-rtti', cxx=True)
        sh('xcrun', 'clang++', *TARGET, '-dynamiclib', src / 'impl.o', '-o', lib)
        sh('xcrun', 'dsymutil', lib, '-o', cls.kdk / 'System/Library/Layout/liblayout.dylib.dSYM')
        cls.binary_rel = 'System/Library/Layout/liblayout.dylib'
        cls.dwarf_rel = 'System/Library/Layout/liblayout.dylib.dSYM/Contents/Resources/DWARF/liblayout.dylib'
        cls.profile = {'kdk_files': {r: sha(cls.kdk / r) for r in (cls.binary_rel, cls.dwarf_rel)}}
        span = audit.symbol_span(cls.kdk / cls.binary_rel, '__ZTV4Base', ENV)
        cls.release_entries = span // 8 if span else None

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def make_root(self, name, extra_virtual='', extra_field='', entries=None, size=16, value=8):
        root = self.root / name
        sdk = root / 'sdk'
        write(sdk / 'Headers/Layout.h', LAYOUT_H % (extra_virtual, extra_field))
        abi = root / 'tests/abi'
        write(abi / 'AbiProbe.cpp', LAYOUT_PROBE)
        write(abi / 'slots.json', json.dumps({
            'schema': 1, 'probe': 'AbiProbe.cpp', 'prefix': 'xe_slot_', 'dwarf': {'lib': self.dwarf_rel},
            'entries': [{'name': 'Base_one', 'class': 'Base', 'method': 'one', 'linkage': '_ZN4Base3oneEv',
                         'dwarf': 'lib', 'slot': 2}],
            'vtables': [{'probe_class': 'XeProbeBase', 'superclass': 'Base', 'binary': self.binary_rel,
                         'symbol': '__ZTV4Base', 'entries': entries or self.release_entries}],
            'structs': [{'struct': 'Args', 'dwarf': 'lib', 'size': size, 'fields': {'count': 0, 'value': value}}]}))
        return root, sdk, [*TARGET, '-std=c++17', '-fno-rtti', '-I', str(sdk / 'Headers')]

    def run_abi(self, root, sdk, flags, units=None):
        return by_name(audit.audit_abi(root, self.kdk, self.profile, ENV, sdk, flags=flags, cxx_units=units,
                                       gpu_reference=None))

    def test_release_vtable_span_is_measured(self):
        # offset-to-top, RTTI (0 with -fno-rtti), D1, D0, one, two
        self.assertEqual(self.release_entries, 6)
        self.assertIsNone(audit.symbol_span(self.kdk / self.binary_rel, '__ZTV7Missing', ENV))
        self.assertEqual(audit.vtable_entries('_x:\n\t.quad 0\n', '__ZTV1Q'), None)
        self.assertEqual(audit.vtable_entries('__ZTV1Q:\n\t.quad 0\n\t.quad 1\n## c\n\t.quad 2\n_n:\n', '__ZTV1Q'), 3)

    def test_matching_layout_passes(self):
        results = self.run_abi(*self.make_root('same'))
        self.assertTrue(results['T-ABI']['pass'], results['T-ABI']['details'])
        self.assertTrue(results['T-ABI-VTABLE']['pass'], results['T-ABI-VTABLE']['details'])
        row = results['T-ABI-VTABLE']['details']['vtables'][0]
        self.assertEqual((row['compiled'], row['release']), (6, 6))
        self.assertTrue(results['T-ABI-STRUCT']['pass'], results['T-ABI-STRUCT']['details'])
        self.assertEqual(results['T-ABI-STRUCT']['details']['fields'], 3)

    def test_sdk_header_with_an_extra_virtual_fails_t_abi_vtable(self):
        results = self.run_abi(*self.make_root('longer', extra_virtual='    virtual int three();\n'))
        self.assertFalse(results['T-ABI-VTABLE']['pass'])
        row = results['T-ABI-VTABLE']['details']['mismatches'][0]
        self.assertEqual((row['compiled'], row['release']), (7, 6))
        self.assertTrue(results['T-ABI']['pass'])  # the probed slot itself did not move

    def test_wrong_table_length_fails(self):
        self.assertFalse(self.run_abi(*self.make_root('table', entries=7))['T-ABI-VTABLE']['pass'])

    def test_struct_drift_fails_t_abi_struct(self):
        results = self.run_abi(*self.make_root('struct', extra_field='    long inserted;\n', size=24, value=16))
        self.assertFalse(results['T-ABI-STRUCT']['pass'])
        bad = {m['field']: m for m in results['T-ABI-STRUCT']['details']['mismatches']}
        self.assertEqual(set(bad), {'_size', 'value'})
        self.assertEqual((bad['value']['compiled'], bad['value']['dwarf']), (16, 8))
        wrong = self.run_abi(*self.make_root('struct-table', value=4))['T-ABI-STRUCT']
        self.assertEqual([m['field'] for m in wrong['details']['mismatches']], ['value'])

    def test_unprobed_override_fails_t_abi_override(self):
        good = write(self.root / 'units/override-ok.cpp', '''#include "Layout.h"
class Mine : public Base {
public:
    int one() override;
    ~Mine() override;
};
int Mine::one() { return 9; }
Mine::~Mine() {}
class Own {
public:
    virtual int one();
};
class OwnChild : public Own {
public:
    int one() override;  // the kext's own interface: not an SDK override
};
''')
        bad = write(self.root / 'units/override-bad.cpp', '''#include "Layout.h"
class Other : public Base {
public:
    int two() override;
};
int Other::two() { return 8; }
''')
        root, sdk, flags = self.make_root('override')
        ok = self.run_abi(root, sdk, flags, units=[good])['T-ABI-OVERRIDE']
        self.assertTrue(ok['pass'], ok['details'])
        self.assertEqual(ok['details']['overrides'], 1)
        rows = audit.sdk_overrides(audit.ast_json(good, flags, ENV), sdk / 'Headers')
        self.assertEqual([r['overriders'] for r in rows.values()], [['Mine']])  # not OwnChild (no SDK ancestor)
        failed = self.run_abi(root, sdk, flags, units=[good, bad])['T-ABI-OVERRIDE']
        self.assertFalse(failed['pass'])
        self.assertEqual([r['method'] for r in failed['details']['uncovered']], ['two'])
        self.assertEqual(failed['details']['uncovered'][0]['overriders'], ['Other'])


FW_ASM = '''	.section __TEXT,__cstring
L_name: .asciz "%(name)s"
	.section __DATA,__const
	.p2align 3
	.globl _bsxe_fw_embedded
_bsxe_fw_embedded:
	.quad L_name
	.quad L_data
	.quad %(size)d
	.byte %(sha)s
	.quad 0, 0, 0
	.space 32
	.p2align 6
L_data:
	.incbin "%(blob)s"
'''


# Shapes of the forked shim units (E-SHIM-BAR2-MAP-1/2, E-LKPI-DEVRES-1/2); each %-slot is
# the edit's inserted call, and `other` shows a call outside the checked function.
NMX_VM = ('int bsxe_map_phys_check(unsigned long long, unsigned long);\n'
          'void *map_raw(unsigned long long, unsigned long);\n'
          'void *nmx_xnu_map_phys(unsigned long long pa, unsigned long size, int cache, void **h)\n'
          '{ *h = 0; %(phys)s return map_raw(pa, size); }\n'
          'void *nmx_xnu_map_pages(const unsigned long long *pages, unsigned long n, int cache, void **h)\n'
          '{ *h = 0; if (n == 0) return 0; %(pages)s return map_raw(pages[0], n * 4096); }\n'
          'int other(unsigned long long pa) { return bsxe_map_phys_check(pa, 1); }\n')
CHECK_PHYS = 'if (bsxe_map_phys_check(pa, size) != 0) return 0;'
CHECK_PAGES = 'for (unsigned long i = 0; i < n; i++) if (bsxe_map_phys_check(pages[i], 4096) != 0) return 0;'
LINUX_PCI = ('void bsxe_devres_unwind(void *, void (*)(void *), const char *);\n'
             'void lkpi_devres_release_free_list(void *);\nvoid put_device(void *);\nint do_probe(void *);\n'
             'static void rel(void *d) { lkpi_devres_release_free_list(d); }\n'
             'int linux_pci_attach_device(void *d)\n'
             '{ int e = do_probe(d); if (e == 0) return 0; %(attach)s put_device(d); return -e; }\n'
             'int linux_pci_detach_device(void *d) { do_probe(d); %(detach)s put_device(d); return 0; }\n'
             'void other(void *d) { bsxe_devres_unwind(d, rel, "x"); }\n')
UNWIND_ATTACH = 'bsxe_devres_unwind(d, rel, "probe-fail");'
UNWIND_DETACH = 'bsxe_devres_unwind(d, rel, "detach");'


# Post-edit objects that satisfy every T-FORK-OBJ rule (shapes taken from the X4
# run8 objects), and per rule one or more variants that violate exactly that rule.
KTHREAD_RUN = ('void *linux_kthread_setup_and_run(void *, int (*)(void *), void *);\n'
               'int kfn(void *a) { (void)a; return 0; }\n'
               'void *kstart(void *t) { return linux_kthread_setup_and_run(0, kfn, t); }\n')
GOOD_EVIDENCE = {
    'xe_ttm_stolen_mgr': 'int stolen_init(void *m) { return m != 0; }\n',
    'xe_uc_fw': 'const char *fw_names[] = { "xe/lnl_guc_70.bin", "xe/bmg_huc.bin" };\n',
    'xe_guc_pc': 'void xe_gt_idle_disable_c6(void *);\nvoid xe_gt_idle_enable_c6(void *);\n'
                 'void xe_guc_pc_start(void *gt) { xe_gt_idle_disable_c6(gt); }\n'
                 'void other(void *gt) { xe_gt_idle_enable_c6(gt); }\n',
    'xe_device': 'int bsxe_gate(int);\nvoid bsxe_flr_suppressed(void *, int);\n'
                 'const char *msg = "[drm] BigSurf: driver FLR suppressed (scanout ...)";\n'
                 'int probe(void *d) { bsxe_flr_suppressed(d, 1); return bsxe_gate(2); }\n',
    'xe_ggtt': 'int bsxe_ggtt_reserve(void *);\nvoid bsxe_ggtt_assert_reserved(void *);\n'
               'int f(void *g) { bsxe_ggtt_assert_reserved(g); return bsxe_ggtt_reserve(g); }\n',
    'xe_pci': 'const char *driver_name = "drmn";\n',
    'xe_gt': 'int bsxe_pat_precheck(void *);\nint bsxe_pat_verify(void *);\n'
             'int f(void *gt) { return bsxe_pat_precheck(gt) + bsxe_pat_verify(gt); }\n',
    'xe_gt_idle': 'int bsxe_powergate_enabled(void);\nint pg(void) { return bsxe_powergate_enabled(); }\n',
    'nmx_vm': NMX_VM % {'phys': CHECK_PHYS, 'pages': CHECK_PAGES},
    'linux_pci': LINUX_PCI % {'attach': UNWIND_ATTACH, 'detach': UNWIND_DETACH},
    'bsxe_port_kern': 'int kthread_add(void (*)(void *), void *, void *, void **, int, int, const char *, ...);\n'
                      'void fn(void *a) { (void)a; }\n'
                      'int start(void *t) { return kthread_add(fn, t, 0, 0, 0, 0, "%s", "x"); }\n',
    # D2 rules (the d1 tree: vendored devfs glue; nmx_kernel/bsxe_stage_xe as profile d2 compiles them)
    'nmx_devfs': 'int nmx_xnu_devfs_init(void) { return 0; }\nint nmx_xnu_uc_open(const char *p, int *m) '
                 '{ (void)p; *m = 0; return 0; }\n',   # the vendored devfs' uc helpers are no user client
    'nmx_kernel': 'void nmx_crit_stats(unsigned long long *a, unsigned long long *b) { *a = 0; *b = 0; }\n'
                  'int nmx_proc_records(void) { return 0; }\n',
    'bsxe_stage_xe': 'int drm_dev_register(void *, unsigned long);\n'
                     'int reg(void *d) { return drm_dev_register(d, 0); }\n',
    'drm_vblank_work': KTHREAD_RUN,
}
D2_DEVFS = 'int nmx_xnu_devfs_init(void) { return 0; } /* BigSurf glue/xnu/uapi */\n'
# The d2 tree (K2): the transport and its imports, the counter hooks the E-D2-CNT-* edits call, the page-ownership
# lookup and TTM reader, CDEV-REF's close wait; replaces or adds these objects on top of GOOD_EVIDENCE.
D2_IMPORTS = ('task_reference', 'task_deallocate', 'proc_is64bit', 'kauth_cred_issuser', 'bsxe_map_phys_check',
              'bsxe_page_owned', 'bsxe_uapi_commands_fill', 'devfs_make_node_clone', 'devfs_remove')


# K3's adapter imports, as C names whose Mach-O symbols are the rule's (_ZN... gives __ZN...).
ACCEL_IMPORTS = ('nmx_xnu_uc_open', 'nmx_xnu_uc_ioctl', 'nmx_xnu_uc_close', 'kauth_cred_ismember_gid', 'proc_is64bit',
                 '_ZN9IOService10gMetaClassE')


def calls(*names):
    return ''.join('void %s(void);\n' % n for n in names) + 'void f(void) { %s }\n' % ' '.join(n + '();' for n in names)


D2_EVIDENCE = {
    'bsxe_devfs': D2_DEVFS + calls(*D2_IMPORTS),
    'UapiGate': 'int gate(void) { return 0; }\n', 'OpenTable': 'int table(void) { return 0; }\n',
    'UapiFilter': 'int filter(void) { return 0; }\n', 'bsxe_uapi': 'int seams(void) { return 0; }\n',
    'bsxe_uapi_lkpi': 'const unsigned long long bsxe_uapi_abi_values[2] = { 1, 64 };\n',
    'nmx_page': 'int bsxe_page_owned(unsigned long long pa) { return pa != 0; }\n',
    'nmx_linux_cdev': 'void pause(const char *, int);\nvoid w(void) { pause("nmxcls", 1); }\n',
    'ttm_tt': 'long bsxe_ttm_pages_live(void) { return 0; }\n',
    'xe_bo': calls('bsxe_cnt_bo'), 'xe_vm': calls('bsxe_cnt_vm'), 'xe_exec_queue': calls('bsxe_cnt_execq'),
    'xe_device': GOOD_EVIDENCE['xe_device'] + calls('bsxe_cnt_xe_file', 'bsxe_cnt_wedged').replace('f(void)', 'g(void)'),
    'xe_sched_job': calls('bsxe_cnt_job_submitted'),
    'xe_guc_submit': calls('bsxe_cnt_job_done', 'bsxe_cnt_job_timeout'),
    'xe_gt': GOOD_EVIDENCE['xe_gt'] + calls('bsxe_cnt_gt_reset').replace('f(void)', 'g(void)'),
    'drm_syncobj': calls('bsxe_cnt_syncobj'),
    'nmx_devfs': None,
    # K3: the IOKit client core and adapter, and U's open body calling the adapter
    'DrmClientCore': 'int admit(void) { return 0; }\n',
    'BigSurfXeAccel': calls(*ACCEL_IMPORTS),
    'StageCore': calls('_ZN4bsxe16uapiAccelPrepareEv'),
}
# Profile disp (#107): the d2 tree plus the linked display code.
DISP_EVIDENCE = {'intel_display_driver': 'int intel_display_driver_probe(void *d) { (void)d; return 0; }\n',
                 'intel_backlight': 'int intel_backlight_setup(void *c, int p) { (void)c; return p; }\n'
                                    'void intel_backlight_set_acpi(void *s, unsigned l, unsigned m) '
                                    '{ (void)s; (void)l; (void)m; }\n'}
BAD_EVIDENCE = {
    'display-linked-disp': [('intel_display_driver', 'int intel_display_driver_remove(void) { return 0; }\n')],
    'no-display-code': [('ALL', 'int intel_display_driver_probe(void *d) { (void)d; return 0; }\n')],
    'iopoll-no-timevaladd': [('intel_ddi', calls('timevaladd'))],
    'backlight-entry-disp.intel_backlight_setup': [('intel_backlight', 'int other(void) { return 0; }\n')],
    'backlight-entry-disp.intel_backlight_set_acpi': [('intel_backlight', 'int other(void) { return 0; }\n')],
    'no-backlight-class-disp': [('intel_backlight', calls('linux_backlight_device_register'))],
    'no-kthread-run-anywhere': [('xe_device', GOOD_EVIDENCE['xe_device'] + KTHREAD_RUN)],
    'no-nmx-drmuc': [('ALL', 'int nmx_drmuc_open(const char *, int *);\n'
                             'int f(int *m) { return nmx_drmuc_open("dri/renderD128", m); }\n'),
                     ('ALL', 'int NMXDRMUserClient_start(void) { return 0; }\n')],
    'uapi-devfs-d2-only': [('bsxe_devfs', D2_DEVFS)],          # a d1 build that compiled the D2 transport
    'nmx-devfs-d0-d1-only': [('nmx_devfs', None)],             # a d1 build without the vendored devfs glue
    'uapi-register-d2': [('bsxe_stage_xe', 'int reg(void *d) { (void)d; return 0; }\n')],
    'crit-stats-d2': [('nmx_kernel', 'int nmx_proc_records(void) { return 0; }\n')],
    'proc-records-d2': [('nmx_kernel', 'void nmx_crit_stats(unsigned long long *a, unsigned long long *b) '
                                       '{ *a = 0; *b = 0; }\n')],
    **{'uapi-unit-d2-only.' + o: [(o[:-2], 'int x(void) { return 0; }\n')]
       for o in ('UapiGate.o', 'OpenTable.o', 'UapiFilter.o', 'bsxe_uapi.o', 'bsxe_uapi_lkpi.o')},
    **{'uapi-devfs-imports.' + sym: [('bsxe_devfs', D2_DEVFS + calls(*[s for s in D2_IMPORTS if s != sym]))]
       for sym in D2_IMPORTS},
    'page-owned-d2': [('nmx_page', 'int other(void) { return 0; }\n')],
    **{'uapi-unit-d2-only.' + o: [(o[:-2], 'int x(void) { return 0; }\n')]
       for o in ('DrmClientCore.o', 'BigSurfXeAccel.o')},
    **{'accel-imports.' + sym:
       [('BigSurfXeAccel', calls(*[s for s in ACCEL_IMPORTS if s != sym]))] for sym in ACCEL_IMPORTS},
    'accel-prepare-d2': [('StageCore', 'int other(void) { return 0; }\n')],
    'no-accel-d0-d1': [('xe_bo', calls('_ZN13IOAccelerator10gMetaClassE')),
                       ('xe_vm', calls('_ZN4bsxe16uapiAccelPrepareEv')),
                       ('xe_gt', GOOD_EVIDENCE['xe_gt'] + calls('_ZN12IOUserClient10gMetaClassE').replace('f(void)', 'g(void)'))],
    'cdev-ref-close-waits-d2': [('nmx_linux_cdev', 'void pause(const char *, int);\nvoid w(void) { pause("nmxflt", 1); }\n')],
    'ttm-pages-live-d2': [('ttm_tt', 'long other(void) { return 0; }\n')],
    **{'counter-d2.' + sym: [(obj, D2_EVIDENCE[obj].replace(sym + '();', '').replace('void %s(void);\n' % sym, ''))]
       for obj, sym in (('xe_bo', 'bsxe_cnt_bo'), ('xe_vm', 'bsxe_cnt_vm'), ('xe_exec_queue', 'bsxe_cnt_execq'),
                        ('xe_device', 'bsxe_cnt_xe_file'), ('xe_device', 'bsxe_cnt_wedged'),
                        ('xe_sched_job', 'bsxe_cnt_job_submitted'), ('xe_guc_submit', 'bsxe_cnt_job_done'),
                        ('xe_guc_submit', 'bsxe_cnt_job_timeout'), ('xe_gt', 'bsxe_cnt_gt_reset'),
                        ('drm_syncobj', 'bsxe_cnt_syncobj'))},
    'no-uapi-hooks-d0-d1': [('xe_bo', calls('bsxe_cnt_bo')), ('xe_vm', calls('bsxe_uapi_commands_fill')),
                            ('nmx_kernel', GOOD_EVIDENCE['nmx_kernel'] + calls('bsxe_ttm_pages_live').replace('f(void)', 'g(void)'))],
    'stolen-no-ioremap': [
        ('xe_ttm_stolen_mgr', 'void *linuxkpi_devm_memremap(void *, unsigned long, unsigned long, int);\n'
                              'void *m(void *d) { return linuxkpi_devm_memremap(d, 0, 4096, 2); }\n'),
        ('xe_ttm_stolen_mgr', 'void *_ioremap_attr(unsigned long, unsigned long, int);\n'
                              'void *m(void) { return _ioremap_attr(0, 4096, 2); }\n')],
    'uc-fw-no-gsc': [('xe_uc_fw', 'const char *n[] = { "xe/bmg_guc_70.bin" };\n'), ('xe_uc_fw', 'const char *n[] = { "xe/lnl_guc_70.bin", "xe/lnl_gsc_104.bin" };\n')],
    'flr-trigger-gone': [('xe_device', GOOD_EVIDENCE['xe_device'] + 'const char *t = "Triggering Driver-FLR";\n')],
    'flr-message': [('xe_device', GOOD_EVIDENCE['xe_device'].replace('BigSurf: driver FLR suppressed', 'other')),
                    ('xe_device', GOOD_EVIDENCE['xe_device'] + 'const char *b = "BIOS Disabled Driver-FLR";\n')],
    'guc-pc-no-c6-enable': [('xe_guc_pc', 'void xe_gt_idle_enable_c6(void *);\n'
                                          'void xe_guc_pc_start(void *gt) { xe_gt_idle_enable_c6(gt); }\n')],
    'no-aperture-helpers': [('ALL', 'int aperture_remove_conflicting_pci_devices(void *, const char *);\n'
                                    'int a(void *p) { return aperture_remove_conflicting_pci_devices(p, "x"); }\n')],
    'ggtt-reserve': [('xe_ggtt', 'void bsxe_ggtt_assert_reserved(void *);\nvoid f(void *g) { bsxe_ggtt_assert_reserved(g); }\n')],
    'ggtt-assert': [('xe_ggtt', 'int bsxe_ggtt_reserve(void *);\nint f(void *g) { return bsxe_ggtt_reserve(g); }\n')],
    'pci-drmn': [('xe_pci', 'const char *driver_name = "xe";\n')],
    'pat-precheck': [('xe_gt', 'int bsxe_pat_verify(void *);\nint f(void *gt) { return bsxe_pat_verify(gt); }\n')],
    'pat-verify': [('xe_gt', 'int bsxe_pat_precheck(void *);\nint f(void *gt) { return bsxe_pat_precheck(gt); }\n')],
    'device-gate': [('xe_device', GOOD_EVIDENCE['xe_device'].replace('return bsxe_gate(2);', 'return 0;'))],
    'device-no-register': [('xe_device', GOOD_EVIDENCE['xe_device'] +
                            'int drm_dev_register(void *, unsigned long);\nint r(void *d) { return drm_dev_register(d, 0); }\n')],
    'device-flr-count': [('xe_device', GOOD_EVIDENCE['xe_device'].replace('bsxe_flr_suppressed(d, 1); ', ''))],
    'selftest-no-kthread-run': [('bsxe_port_kern', 'void *linux_kthread_setup_and_run(void *, int (*)(void *), void *);\n'
                                                   'int fn(void *a) { (void)a; return 0; }\n'
                                                   'void *start(void *t) { return linux_kthread_setup_and_run(0, fn, t); }\n')],
    'gt-idle-powergate': [('xe_gt_idle', 'int pg(void) { return 0; }\n')],
    'map-phys-bar2-check': [('nmx_vm', NMX_VM % {'phys': '', 'pages': CHECK_PAGES})],
    'map-pages-bar2-check': [('nmx_vm', NMX_VM % {'phys': CHECK_PHYS, 'pages': ''})],
    'pci-attach-devres-unwind': [('linux_pci', LINUX_PCI % {'attach': '', 'detach': UNWIND_DETACH})],
    'pci-detach-devres-unwind': [('linux_pci', LINUX_PCI % {'attach': UNWIND_ATTACH, 'detach': ''})],
}


class EvidenceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.root = Path(cls.temp.name)
        cls.blob = cls.root / 'lnl_guc_70.bin'
        cls.blob.write_bytes(os.urandom(4099))
        cls.blob_sha = sha(cls.blob)
        cls.good_objects = {}
        for name, text in GOOD_EVIDENCE.items():
            obj = cls.root / 'good-obj' / (name + '.o')
            obj.parent.mkdir(parents=True, exist_ok=True)
            cc(write(cls.root / 'good-src' / (name + '.c'), text), obj)
            cls.good_objects[name] = obj
        cls.work = cls.make_work('work', {})
        d2 = {}
        for name, text in D2_EVIDENCE.items():
            if text is None:
                d2[name] = None
                continue
            obj = cls.root / 'd2-obj' / (name + '.o')
            obj.parent.mkdir(parents=True, exist_ok=True)
            cc(write(cls.root / 'd2-src' / (name + '.c'), text), obj)
            d2[name] = obj
        cls.d2_objects = d2
        cls.work_d2 = cls.make_work('work-d2-good', d2)
        disp = dict(d2)
        for name, text in DISP_EVIDENCE.items():
            obj = cls.root / 'disp-obj' / (name + '.o')
            obj.parent.mkdir(parents=True, exist_ok=True)
            cc(write(cls.root / 'disp-src' / (name + '.c'), text), obj)
            disp[name] = obj
        cls.disp_objects = disp
        cls.work_disp = cls.make_work('work-disp-good', disp)
        ids = sorted({r['edit'] for r in audit.FORK_OBJ if r['edit']})
        cls.edits = write(cls.root / 'fork_edits.py', 'EDITS = %r\n' % [{'id': i} for i in ids])
        cls.clean_all = cls.root / 'clean_all.o'
        cc(write(cls.root / 'clean_all.c', 'int nothing(void) { return 0; }\n'), cls.clean_all)

    @classmethod
    def make_work(cls, name, replace, base_d2=False, base_disp=False):
        """A work tree of the good objects with `replace` {object: object path} swapped in; a None path drops the
        object and a name outside the good set adds one."""
        work = cls.root / name
        (work / 'obj').mkdir(parents=True)
        base = dict(cls.good_objects)
        if base_d2:
            base.update(cls.d2_objects)
        if base_disp:
            base.update(cls.disp_objects)
        for obj, path in list(base.items()) + [(k, v) for k, v in replace.items() if k not in base]:
            path = replace.get(obj, path)
            if path is not None:
                (work / 'obj' / (obj + '.o')).symlink_to(path)
        return work

    @staticmethod
    def rule_profile(rule):
        """The stage profile a rule is exercised under: its first profile, else d1."""
        return rule.get('profiles', ['d1'])[0]

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def bundle(self, name, table_sha=None, fw_name='xe/lnl_guc_70.bin'):
        root = self.root / name
        asm = write(root / 'fw.S', FW_ASM % {'name': fw_name, 'size': self.blob.stat().st_size, 'blob': self.blob,
                                              'sha': ', '.join(str(b) for b in bytes.fromhex(table_sha or self.blob_sha))})
        fw = root / 'fw.o'
        cc(asm, fw)
        return Candidate(root / 'k', {'xe': (GOOD_C, True)}, extra_objects=[fw]).bundle

    def lock(self, sha256=None, size=None):
        path = self.root / ('lock-%s-%s' % (sha256 or 'ok', size or 'ok'))
        path.write_text('name\tref\tcommit\tpath\tsize\tsha256\tversion\tlicense\n'
                        f'xe/lnl_guc_70.bin\tlinux-firmware\tabc\txe/lnl_guc_70.bin\t'
                        f'{size or self.blob.stat().st_size}\t{sha256 or self.blob_sha}\tv\tLICENSE.xe\n')
        return path

    def rules(self, *ids):
        return [r for r in audit.FORK_OBJ if r['id'] in ids]

    def run_evidence(self, bundle, lock, rules, edits=None, work=None, all_object=None, profile=None):
        return by_name(audit.audit_evidence(work or self.work, bundle, edits or self.edits, lock, env=ENV,
                                            refs_root=None, rules=rules,
                                            all_object=all_object or self.clean_all, stage_profile=profile))

    def test_good_objects_pass_every_rule_and_firmware(self):
        results = self.run_evidence(self.bundle('good'), self.lock(), audit.FORK_OBJ)
        self.assertTrue(results['T-FORK-OBJ']['pass'], results['T-FORK-OBJ']['details'])
        self.assertEqual(len(results['T-FORK-OBJ']['details']['rules']), len(audit.FORK_OBJ))
        self.assertTrue(results['T-FW']['pass'], results['T-FW']['details'])
        self.assertEqual(results['T-FW']['details']['embedded'][0]['embedded_sha256'], self.blob_sha)

    def test_every_rule_has_a_failing_case(self):
        self.assertEqual(set(BAD_EVIDENCE), {r['id'] for r in audit.FORK_OBJ})
        bundle = self.bundle('fork')
        for rule in audit.FORK_OBJ:
            for index, (target, text) in enumerate(BAD_EVIDENCE[rule['id']]):
                with self.subTest(rule=rule['id'], case=index):
                    tag = f"{rule['id']}-{index}"
                    obj = None
                    if text is not None:
                        obj = self.root / 'bad-obj' / (tag + '.o')
                        obj.parent.mkdir(parents=True, exist_ok=True)
                        cc(write(self.root / 'bad-src' / (tag + '.c'), text), obj)
                    profile = self.rule_profile(rule)
                    d2 = profile == 'd2'   # d2 rules run over the d2 tree, disp rules over the disp tree
                    disp = profile == 'disp'
                    good_work = self.work_disp if disp else self.work_d2 if d2 else self.work
                    if target == 'ALL':
                        work, all_object = good_work, obj
                    else:
                        work, all_object = self.make_work('work-' + tag, {target: obj}, base_d2=d2 or disp,
                                                          base_disp=disp), None
                    # The good tree passes this rule; the variant must fail it.
                    good = self.run_evidence(bundle, self.lock(), [rule], work=good_work, profile=profile)['T-FORK-OBJ']
                    self.assertTrue(good['pass'], good['details'])
                    self.assertNotIn('skipped', good['details']['rules'][0])
                    result = self.run_evidence(bundle, self.lock(), [rule], work=work,
                                               all_object=all_object, profile=profile)['T-FORK-OBJ']
                    self.assertFalse(result['pass'], result['details'])

    def test_stage_profiles(self):
        # PLAN D2 section 5.4: the d2 tree swaps the devfs glue; each tree fails the other profile's rules.
        bundle = self.bundle('profiles')
        devfs = self.root / 'bad-obj' / 'd2-devfs.o'
        devfs.parent.mkdir(parents=True, exist_ok=True)
        cc(write(self.root / 'bad-src' / 'd2-devfs.c', D2_DEVFS), devfs)
        d2 = self.work_d2
        presence = self.rules('uapi-devfs-d2-only', 'nmx-devfs-d0-d1-only')
        for work, profile, ok in ((d2, 'd2', True), (self.work, 'd2', False), (d2, 'd1', False),
                                  (self.work, 'd0', True)):
            with self.subTest(work=work.name, profile=profile):
                result = self.run_evidence(bundle, self.lock(), presence, work=work, profile=profile)['T-FORK-OBJ']
                self.assertEqual(result['pass'], ok, result['details'])
                self.assertEqual(result['details']['stage_profile'], profile)
        # Every rule over the d2 tree in profile d2: only the d0/d1-only rules skipped, all pass.
        result = self.run_evidence(bundle, self.lock(), audit.FORK_OBJ, work=d2, profile='d2')['T-FORK-OBJ']
        self.assertTrue(result['pass'], result['details'])
        self.assertEqual([r['id'] for r in result['details']['rules'] if r.get('skipped')],
                         ['no-accel-d0-d1', 'no-uapi-hooks-d0-d1', 'display-linked-disp',
                          'backlight-entry-disp.intel_backlight_setup', 'backlight-entry-disp.intel_backlight_set_acpi',
                          'no-backlight-class-disp'])
        # disp is d2 plus display: every d2 rule applies to it, the d0/d1/d2-only display absence rule does not
        result = self.run_evidence(bundle, self.lock(), audit.FORK_OBJ, work=self.work_disp,
                                   profile='disp')['T-FORK-OBJ']
        self.assertTrue(result['pass'], result['details'])
        self.assertEqual([r['id'] for r in result['details']['rules'] if r.get('skipped')],
                         ['no-accel-d0-d1', 'no-uapi-hooks-d0-d1', 'no-display-code'])
        # the d2 tree is not a disp build: the display code is missing
        missing = self.run_evidence(bundle, self.lock(), self.rules('display-linked-disp'), work=self.work_d2,
                                    profile='disp')['T-FORK-OBJ']
        self.assertFalse(missing['pass'])
        # the d2 tree in profile d1 fails the d0/d1 hook rule (its objects call the E-D2 hooks)
        hooks = self.run_evidence(bundle, self.lock(), self.rules('no-uapi-hooks-d0-d1'), work=d2,
                                  profile='d1')['T-FORK-OBJ']
        self.assertFalse(hooks['pass'])
        # d1: the d2-only rules are recorded as skipped, not dropped.
        d1 = self.run_evidence(bundle, self.lock(), audit.FORK_OBJ)['T-FORK-OBJ']
        self.assertEqual(d1['details']['stage_profile'], 'd1')
        self.assertEqual(sorted(r['id'] for r in d1['details']['rules'] if r.get('skipped')),
                         sorted(r['id'] for r in audit.FORK_OBJ if r.get('profiles') in (['d2'], ['disp'])))
        self.assertIn('uapi-register-d2', [r['id'] for r in d1['details']['rules'] if r.get('skipped')])
        self.assertEqual(len([r for r in d1['details']['rules'] if r.get('skipped')]), 36)
        (self.root / 'bp-work').mkdir(exist_ok=True)
        (self.root / 'bp-work' / 'build.json').write_text('{"stage_profile": "d2"}')
        self.assertEqual(audit.build_stage_profile(self.root / 'bp-work'), 'd2')
        self.assertEqual(audit.build_stage_profile(self.root / 'nowhere'), 'd1')
        with self.assertRaises(ValueError):
            self.run_evidence(bundle, self.lock(), [], profile='d9')

    def test_missing_object_fails(self):
        work = self.root / 'empty-work'
        work.mkdir()
        result = self.run_evidence(self.bundle('missing'), self.lock(), audit.FORK_OBJ[:1], work=work)
        self.assertFalse(result['T-FORK-OBJ']['pass'])

    def test_rule_for_unknown_edit_fails(self):
        edits = write(self.root / 'edits-few.py', "EDITS = [{'id': 'E-GGTT-1'}]\n")
        result = self.run_evidence(self.bundle('unknown'), self.lock(), self.rules('pat-precheck'), edits)['T-FORK-OBJ']
        self.assertFalse(result['pass'])
        self.assertEqual(result['details']['rules'][0]['problem'], 'edit id not in fork_edits.py')

    def test_firmware_mismatches_fail_t_fw(self):
        cases = {'lock-sha': (self.bundle('fw1'), self.lock(sha256='1' * 64)),
                 'lock-size': (self.bundle('fw2'), self.lock(size=4098)),
                 'table-sha': (self.bundle('fw3', table_sha='2' * 64), self.lock()),
                 'name': (self.bundle('fw4', fw_name='xe/lnl_huc.bin'), self.lock())}
        for name, (bundle, lock) in cases.items():
            with self.subTest(name):
                self.assertFalse(self.run_evidence(bundle, lock, [])['T-FW']['pass'], name)


class UapiAbiTests(unittest.TestCase):
    """T-UAPI-ABI (D2 section 5.2.6): the kernel table read from an object against the userland compile."""

    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.root = Path(cls.temp.name)
        _, cls.user = audit.run_userland_probe(audit.UAPI_ABI_USER, cls.root, ENV)
        cls.values = [e[1] for e in cls.user['entries']]

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def kernel_object(self, name, values, count=None, extra=''):
        body = ', '.join('%dULL' % v for v in [len(values) if count is None else count] + list(values))
        src = write(self.root / (name + '.c'), extra + 'const unsigned long long bsxe_uapi_abi_values[] '
                                               '__attribute__((used)) = { %s };\n' % body)
        obj = self.root / (name + '.o')
        cc(src, obj, '-O2')
        return obj

    def test_equal_tables_pass_and_t1_keys_agree(self):
        obj = self.kernel_object('same', self.values, extra='const char other[] = "x";\nint pad = 3;\n')
        self.assertEqual(audit.kernel_uapi_abi(obj, ENV), self.values)
        result = audit.audit_uapi_abi(obj, env=ENV)
        self.assertTrue(result['pass'], result['details'])
        self.assertEqual(result['details']['entries'], self.user['count'])
        self.assertGreater(result['details']['t1_keys'], 60)

    def test_one_value_differs_fails_and_is_named(self):
        changed = list(self.values)
        changed[5] += 8          # drm_pciinfo grew
        changed[-1] ^= 0x10000   # a command word's size bit
        result = audit.audit_uapi_abi(self.kernel_object('diff', changed), env=ENV)
        self.assertFalse(result['pass'])
        names = [d['name'] for d in result['details']['differ']]
        self.assertEqual(names, [self.user['entries'][5][0], self.user['entries'][-1][0]])
        self.assertTrue(result['details']['t1_differ'])   # T1's probe disagrees on drm_pciinfo too

    def test_length_mismatch_and_missing_symbol(self):
        short = self.kernel_object('short', self.values[:-1])
        self.assertFalse(audit.audit_uapi_abi(short, env=ENV)['pass'])
        bad_count = self.kernel_object('zero', [], count=0)
        with self.assertRaises(ValueError):
            audit.kernel_uapi_abi(bad_count, ENV)
        none = self.root / 'none.o'
        cc(write(self.root / 'none.c', 'int x;\n'), none)
        with self.assertRaises(ValueError):
            audit.kernel_uapi_abi(none, ENV)


@unittest.skipUnless((audit.DEFAULT_KDK / audit.SYMBOLSETS['com.apple.kpi.libkern']).is_file(),
                     '25G241 KDK not expanded')
class RealKdkTests(unittest.TestCase):
    def test_repository_allow_list_against_25g241(self):
        profile, _ = audit.load_profile(None, audit.DEFAULT_KDK)
        record = audit.derive_kpi(audit.DEFAULT_KDK, audit.DEFAULT_DEPS, profile, ENV)
        self.assertTrue(all(c['pass'] for c in record['checks']), record['checks'])


if __name__ == '__main__':
    unittest.main()
