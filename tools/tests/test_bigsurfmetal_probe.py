"""D3.7 guards and built artifact tests; BSMTL_PROBE_BUILD selects the frozen build under validation."""
import hashlib
import json
import os
from pathlib import Path
import plistlib
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
BUILDER = ROOT / 'userspace/BigSurfMetal/probe/build.py'
BUILD = Path(os.environ['BSMTL_PROBE_BUILD']).resolve() if os.environ.get('BSMTL_PROBE_BUILD') else None

def sha(p): return hashlib.sha256(p.read_bytes()).hexdigest()

def run(*args): return subprocess.run([str(x) for x in args], capture_output=True, text=True, timeout=120)

class InputGuardTests(unittest.TestCase):
    def test_unpassed_and_tampered_d36_artifact_refused_before_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp); kit = root / 'kit'; kit.mkdir(); target = kit / 'artifact'; target.write_bytes(b'good')
            record = {'pass': False, 'files': {'artifact': sha(target)}}
            (kit / 'build.json').write_text(json.dumps(record)); out = root / 'output'
            cmd = ['python3', '-I', BUILDER, '--kit', kit, '--metal-bin', root, '--output', out]
            r = run(*cmd); self.assertNotEqual(r.returncode, 0); self.assertIn('D3.6 build did not pass', r.stderr)
            self.assertFalse(out.exists())
            record['pass'] = True; (kit / 'build.json').write_text(json.dumps(record)); target.write_bytes(b'bad')
            r = run(*cmd); self.assertNotEqual(r.returncode, 0); self.assertIn('D3.6 artifact changed', r.stderr)
            self.assertFalse(out.exists())
            r = run('python3', '-I', BUILDER, '--kit', kit, '--metal-bin', root, '--output', kit / 'inside')
            self.assertNotEqual(r.returncode, 0); self.assertIn('output must be new', r.stderr)

@unittest.skipUnless(BUILD, 'set BSMTL_PROBE_BUILD to the frozen D3.7 output')
class BuiltProbeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.record = json.loads((BUILD / 'build.json').read_text())
        cls.app = BUILD / 'BigSurfMetalProbe.app'
        cls.exe = cls.app / 'Contents/MacOS/bsmtl-probe'
        cls.plugin = cls.app / 'Contents/Frameworks/BigSurfMTLDriver.bundle/Contents/MacOS/BigSurfMTLDriver'
        cls.translator = cls.plugin.parent / 'libnvmtl_translate.dylib'
        cls.metallib = cls.app / 'Contents/Resources/probe.metallib'

    def test_manifest_and_signed_entitlements(self):
        self.assertTrue(self.record['pass'])
        for name, digest in self.record['files'].items():
            with self.subTest(file=name): self.assertEqual(sha(BUILD / name), digest)
        common = {'com.apple.security.cs.disable-library-validation': True}
        for name, ident, ent in (('BigSurfMetalProbe.app', 'org.bigsurf.MetalProbe', common),
              ('BigSurfMetalProbeSandbox.app', 'org.bigsurf.MetalProbeSandbox',
               dict(common, **{'com.apple.security.app-sandbox': True})),
              ('BigSurfMetalDiscovery.app', 'org.bigsurf.MetalDiscovery', {}),
              ('BigSurfMetalDiscoverySandbox.app', 'org.bigsurf.MetalDiscoverySandbox', {'com.apple.security.app-sandbox': True})):
            app = BUILD / name; info = plistlib.loads((app / 'Contents/Info.plist').read_bytes())
            self.assertEqual(info['CFBundleIdentifier'], ident)
            verified = run('codesign', '--verify', '--strict', '--deep', app)
            self.assertEqual(verified.returncode, 0, verified.stderr)
            observed = subprocess.run(['codesign', '-d', '--entitlements', '-', '--xml', str(app)],
                                      capture_output=True, check=True)
            self.assertEqual(plistlib.loads(observed.stdout), ent)
            self.assertEqual(sha(app / 'Contents/Resources/probe.metallib'), sha(self.metallib))

    def test_actual_discovery_json_boolean_types(self):
        r = run(self.exe, 'discovery-json-control')
        self.assertEqual(r.returncode, 0, r.stderr)
        rows = [json.loads(line) for line in r.stdout.splitlines()]
        self.assertEqual(len(rows), 2)
        for row, enumerated, enabled in zip(rows, (True, False), (False, True)):
            self.assertIs(row['discovery'], True)
            self.assertIs(row['enumerated'], enumerated)
            self.assertIs(row['nvmtl_enable_present'], enabled)
            self.assertEqual((row['registry_id'], row['default_registry_id']), (123, 456))

    def test_cpu_oracle_and_injected_mismatches(self):
        r = run(self.exe, 'oracle'); self.assertEqual(r.returncode, 0, r.stderr)
        obj = json.loads(r.stdout); self.assertEqual(obj['scene'], 'pass')
        self.assertEqual(obj['compute_sha256'], '6baa50de313d45f921767472ceace6cbd2c42eeb21fed0dc9df522f105690c42')
        self.assertEqual(obj['render_sha256'], '4c61662778d0697b9b3978e256e9ae7511c24b5e2b538ecac49c9aa7f19243e2')
        for fault, diagnostic in (('compute', 'compute mismatch 17'), ('pixel', 'render mismatch byte 23')):
            with self.subTest(fault=fault):
                r = run(self.exe, 'oracle', fault); self.assertEqual(r.returncode, 4); self.assertIn(diagnostic, r.stderr)

    def test_packaged_metallib_translation_and_negative(self):
        rows = self.record['translation']; reader = rows[0]
        self.assertEqual(reader['reader'], '/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib')
        self.assertRegex(reader['uuid'], r'^[0-9a-f]{32}$'); self.assertEqual(reader['symbols'], 10)
        self.assertEqual({(r['function'], r['stage']) for r in rows[1:]},
                         {('bs_fill','kernel'), ('bs_vertex','vertex'), ('bs_fragment','fragment')})
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp); translator = BUILD / 'translate'
            r = run(translator, self.plugin, out / 'missing-translator.dylib', self.metallib, out)
            self.assertNotEqual(r.returncode, 0); self.assertEqual(list(out.glob('*.spv')), [])
            r = run(translator, self.plugin, self.translator, self.metallib, out)
            self.assertEqual(r.returncode, 0, r.stderr)
            rows = [json.loads(line) for line in r.stdout.splitlines()]
            self.assertEqual({(r['function'], r['stage']) for r in rows[1:]},
                             {('bs_fill','kernel'), ('bs_vertex','vertex'), ('bs_fragment','fragment')})
            for name in ('bs_fill','bs_vertex','bs_fragment'):
                module = out / (name + '.spv'); self.assertGreater(module.stat().st_size, 20)
                val = run('/opt/homebrew/opt/spirv-tools/bin/spirv-val', '--target-env', 'vulkan1.2', module)
                self.assertEqual(val.returncode, 0, val.stderr)

    def test_inherited_air_cache_cannot_bypass_reader(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp); inherited = root / 'prepopulated'; inherited.mkdir()
            sentinel = inherited / 'old.ll'; sentinel.write_text('not the AIR module')
            dest = root / 'spv'; dest.mkdir()
            env = dict(os.environ, NVMTL_AIRCACHE=str(inherited), NVMTL_CONF_SET='NVMTL_AIRCACHE=' + str(inherited),
                       NVMTL_SPVCACHE_OFF='0')
            r = subprocess.run([str(BUILD / 'translate'), str(self.plugin), str(self.translator),
                                str(self.metallib), str(dest)], env=env, capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, r.stderr)
            cache = [json.loads(line.removeprefix('bsmtl-cache: ')) for line in r.stderr.splitlines()
                     if line.startswith('bsmtl-cache: ')]
            self.assertEqual([c['stage'] for c in cache], ['initial', 'translated'])
            self.assertEqual(cache[0]['entries'], 0)
            self.assertEqual(cache[0]['spv_entries'], 0)
            self.assertEqual(cache[0]['mesa_shader_cache_disable'], 'true')
            self.assertNotEqual(Path(cache[0]['air_cache']).resolve(), inherited.resolve())
            self.assertEqual(cache[0]['air_cache'], cache[1]['air_cache'])
            self.assertGreater(cache[1]['air_text_files'], 0)
            self.assertEqual(sentinel.read_text(), 'not the AIR module')

    def test_host_routes_fail_explicitly_without_provider(self):
        # This control is intended only for a host with no BigSurfAccel service.
        for route in ('direct', 'discovery'):
            app = BUILD / ('BigSurfMetalDiscovery.app' if route == 'discovery' else 'BigSurfMetalProbe.app')
            exe = app / 'Contents/MacOS/bsmtl-probe'
            r = run(exe, route, self.plugin, self.metallib)
            if r.returncode == 16:
                identity = next((json.loads(line) for line in r.stderr.splitlines()
                                 if line.startswith('{') and '"sandboxed"' in line), None)
                if identity and identity.get('sandboxed') is True:
                    self.skipTest('host execution is sandboxed; plain no-provider control requires an unsandboxed host')
            self.assertEqual(r.returncode, 11, r.stderr); self.assertIn('service absent', r.stderr)
            identity = next(json.loads(line) for line in r.stderr.splitlines()
                            if line.startswith('{') and '"sandboxed"' in line)
            self.assertIs(identity['sandboxed'], False)
        r = run(self.exe, 'direct', BUILD / 'missing-plugin', self.metallib)
        self.assertEqual(r.returncode, 10, r.stderr); self.assertIn('dlopen', r.stderr)

if __name__ == '__main__': unittest.main()
