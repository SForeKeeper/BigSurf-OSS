"""Shader route, frontend loader, and #711 shared NIR lookup/fill state. Run with python3 -I."""
import hashlib, json, os, re, shutil, subprocess, tempfile, time, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
METAL = ROOT / 'userspace/BigSurfMetal'
HOST_FRONTEND = ROOT / 'build/n6.2/host-arm64/mesa/src/bigsurf/libbigsurf_air2nir.dylib'
RECIPES = ROOT / 'private/compiler/surface-capture-20261112T142939Z/recipes'
AIR = ROOT / 'private/compiler/census-20261112/air'
CFLAGS = ['xcrun', 'clang', '-fsanitize=address,undefined', '-Wall', '-Wextra', '-Werror']
# #619 override through the plugin: a plugin bundle built from this tree
# (BIGSURF_ROUTE_BUNDLE, default build/bigsurfmetal-043), userland 014's ICD and noop shim, the WindowServer capture.
OV_BUNDLE = Path(os.environ.get('BIGSURF_ROUTE_BUNDLE', ROOT / 'build/bigsurfmetal-045/BigSurfMTLDriver.bundle'))
OV_USERLAND = ROOT / 'build/xe-userland-014'
OV_RECIPES = ROOT / 'private/compiler/surface-capture-20261112T161831Z-ws/recipes'
OV_EXTRA = ROOT / 'private/compiler/n6.4/extra-recipes'
OV_LIBS = ROOT / 'private/compiler/census-20261113-ws/capture-view/libs'
# #620 entry recipes: a plugin bundle built from this tree with them (BIGSURF_ENTRY_BUNDLE), userland 017, and this
# Mac's CoreDisplay library (ColorFill and ViewportToNDC are unspecialized entries, as WindowServer builds them).
ENTRY_BUNDLE = Path(os.environ.get('BIGSURF_ENTRY_BUNDLE', ROOT / 'build/bigsurfmetal-049/BigSurfMTLDriver.bundle'))
ENTRY_USERLAND = ROOT / 'build/xe-userland-017'
COREDISPLAY = '/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib'
# #218 visible-function deferral: a plugin bundle built from this tree (BIGSURF_LINK_BUNDLE), userland 018, the Surface's
# RenderBox library from the WindowServer capture view.
LINK_BUNDLE = Path(os.environ.get('BIGSURF_LINK_BUNDLE', ROOT / 'build/bigsurfmetal-nir/BigSurfMTLDriver.bundle'))
LINK_USERLAND = ROOT / 'build/xe-userland-018'
RENDERBOX = '/System/Library/PrivateFrameworks/RenderBox.framework/Resources/default.metallib'


class ShaderRouteTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_route_header(self):
        exe = self.tmp / 'ShaderRouteTests'
        subprocess.run(CFLAGS + ['-fblocks', str(METAL / 'tests/ShaderRouteTests.c'), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True, capture_output=True)

    def test_route_stats(self):
        exe = self.tmp / 'RouteStatsTests'
        subprocess.run(CFLAGS + [str(METAL / 'tests/RouteStatsTests.c'), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True, capture_output=True)

    def test_route_fail(self):
        exe = self.tmp / 'RouteFailTests'
        subprocess.run(CFLAGS + [str(METAL / 'tests/RouteFailTests.c'), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True, capture_output=True)

    def test_route_override(self):
        exe = self.tmp / 'RouteOverrideTests'
        subprocess.run(CFLAGS + [str(METAL / 'tests/RouteOverrideTests.c'), '-o', str(exe)], check=True)
        (self.tmp / 'files').mkdir()
        subprocess.run([str(exe), str(self.tmp / 'files')], check=True)

    @unittest.skipUnless(OV_BUNDLE.is_dir() and OV_USERLAND.is_dir() and OV_RECIPES.is_dir() and OV_LIBS.is_dir(),
                         'plugin build, userland 014 or the WindowServer capture absent')
    def test_override_over_noop_shim(self):
        """#619 through the plugin over the noop xe shim: a listed function's pipelines are SPIR-V on both nir routes
        although its containers are in the nircache; without the list the same cache serves them again."""
        exe = self.tmp / 'route-replay'
        subprocess.run(['xcrun', 'clang', '-target', 'x86_64-apple-macos14.4', '-fobjc-arc', '-O1', '-Wall', '-Wextra', '-Werror',
                        str(METAL / 'tests/RouteReplay.m'), '-o', str(exe), '-framework', 'Foundation', '-framework', 'Metal'], check=True)
        subprocess.run(['codesign', '--force', '--sign', '-', str(exe)], check=True, capture_output=True)
        conf = self.tmp / 'override.conf'
        conf.write_text('accumulator_color_fragment process=route-replay\nprimitive_color_fragment air=000000000000\n'
                        'plane_color_fragment process=WindowServer\nbad line=1\n')
        lib = OV_USERLAND / 'stage/lib'
        env = {k: v for k, v in os.environ.items() if not k.startswith(('NVMTL_', 'DYLD_', 'MESA_'))}
        # Set by env after arch: the system's arch drops DYLD_* from its own environment.
        dyld = [f'DYLD_LIBRARY_PATH={lib}', f'DYLD_INSERT_LIBRARIES={lib / "libintel_noop_drm_shim.dylib"}']
        env.update(INTEL_STUB_GPU_PLATFORM='lnl', NVMTL_ICD_LIB=str(lib / 'libvulkan_intel.dylib'), NVMTL_NO_POOL_REUSE='1')
        def run(name, route, override, warm=None):
            s = self.tmp / name
            cmd = ['arch', '-x86_64', '/usr/bin/env'] + dyld + [str(exe), '--route', route, '--scratch', str(s), '--json', str(self.tmp / f'{name}.json'),
                   '--recipes', str(OV_RECIPES), '--extra', str(OV_EXTRA), '--plugin', str(OV_BUNDLE / 'Contents/MacOS/BigSurfMTLDriver'),
                   '--library-root', str(OV_LIBS)] + (['--nircache-from', str(self.tmp / warm)] if warm else [])
            p = subprocess.run(cmd, env=dict(env, NVMTL_ROUTE_OVERRIDE=str(override)), capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stdout[-2000:] + p.stderr[-2000:])
            d = json.loads((self.tmp / f'{name}.json').read_text())
            stats = next(s.glob('.nvmtl-route.*')).read_text()
            spirv = sorted({r['entry'] for r in d['per_recipe'] if r['module'] != 'container'})
            return d, stats, spirv
        a, sa, spa = run('a', 'nir-fallback', self.tmp / 'missing.conf')
        self.assertEqual((spa, a['pipelines_spirv'], a['pipeline_errors']), ([], 0, 0))
        self.assertIn('\noverrides=0\n', sa)
        for name, route in (('b', 'nir-fallback'), ('nir', 'nir')):
            b, sb, spb = run(name, route, conf, 'a')
            self.assertEqual(spb, ['accumulator_color_fragment'], route)
            self.assertEqual((b['pipelines_built'], b['pipeline_errors'], b['function_errors']), (a['pipelines_built'], 0, 0), route)
            self.assertGreater(b['pipelines_spirv'], 0)
            self.assertIn('\nnircache.miss=0\n', sb)     # every other function from the warm cache, the listed one not from it
            self.assertIn('\nfallbacks=0\nrefusals=0\n', sb)
            self.assertRegex(sb, r'\noverride=\d+\tfragment\taccumulator_color_fragment\t[0-9a-f]{12}\tline 1\n')
        c, sc, spc = run('c', 'nir-fallback', self.tmp / 'missing.conf', 'b')
        self.assertEqual((spc, c['pipelines_nir'], c['pipeline_errors']), ([], a['pipelines_nir'], 0))
        self.assertIn('\nnircache.miss=0\n', sc)         # the listed function's containers are served again

    @unittest.skipUnless(OV_BUNDLE.is_dir() and OV_USERLAND.is_dir() and OV_RECIPES.is_dir() and OV_LIBS.is_dir(),
                         'plugin build, userland 014 or the WindowServer capture absent')
    def test_refusal_records_over_noop_shim(self):
        """#619 follow-up through the plugin over the noop xe shim: a frontend that refuses two WindowServer fragment
        functions; each distinct specialization of them is recorded once, with the frontend's code and site and its
        AIR beside it, and every pipeline is still built (from SPIR-V)."""
        exe = self.tmp / 'route-replay'
        subprocess.run(['xcrun', 'clang', '-target', 'x86_64-apple-macos14.4', '-fobjc-arc', '-O1', '-Wall', '-Wextra', '-Werror',
                        str(METAL / 'tests/RouteReplay.m'), '-o', str(exe), '-framework', 'Foundation', '-framework', 'Metal'], check=True)
        subprocess.run(['codesign', '--force', '--sign', '-', str(exe)], check=True, capture_output=True)
        real = OV_USERLAND / 'stage/lib'
        lib = self.tmp / 'lib'; lib.mkdir()
        for p in real.iterdir():
            if p.name != 'libbigsurf_air2nir.dylib':
                (lib / p.name).symlink_to(p)
        # The stand-in takes the frontend's name in the ICD's folder, which is DYLD_LIBRARY_PATH (dyld looks a dlopen'd
        # path's leaf name up there first); the real one is loaded under another name.
        shutil.copy(real / 'libbigsurf_air2nir.dylib', self.tmp / 'real-frontend.dylib')
        subprocess.run(['xcrun', 'clang', '-arch', 'x86_64', '-dynamiclib', '-Wall', '-Wextra', '-Werror', str(METAL / 'tests/RefuseFrontend.c'),
                        '-o', str(lib / 'libbigsurf_air2nir.dylib')], check=True)
        refuse = ('accumulator_color_fragment', 'plane_color_fragment')
        env = {k: v for k, v in os.environ.items() if not k.startswith(('NVMTL_', 'DYLD_', 'MESA_'))}
        env.update(INTEL_STUB_GPU_PLATFORM='lnl', NVMTL_ICD_LIB=str(lib / 'libvulkan_intel.dylib'), NVMTL_NO_POOL_REUSE='1',
                   NVMTL_ROUTE_OVERRIDE=str(self.tmp / 'missing.conf'), BSN_TEST_REAL=str(self.tmp / 'real-frontend.dylib'),
                   BSN_TEST_REFUSE=','.join(refuse))
        s = self.tmp / 'scratch'
        cmd = ['arch', '-x86_64', '/usr/bin/env', f'DYLD_LIBRARY_PATH={lib}', f'DYLD_INSERT_LIBRARIES={real / "libintel_noop_drm_shim.dylib"}',
               str(exe), '--route', 'nir-fallback', '--scratch', str(s), '--json', str(self.tmp / 'r.json'), '--recipes', str(OV_RECIPES),
               '--plugin', str(OV_BUNDLE / 'Contents/MacOS/BigSurfMTLDriver'), '--library-root', str(OV_LIBS)]
        p = subprocess.run(cmd, env=env, capture_output=True, text=True)
        self.assertEqual(p.returncode, 0, p.stdout[-2000:] + p.stderr[-2000:])
        d = json.loads((self.tmp / 'r.json').read_text())
        self.assertEqual((d['pipeline_errors'], d['function_errors']), (0, 0))
        self.assertGreater(d['pipelines_spirv'], 0)
        # The distinct specializations of the refused functions among the recipes the replay made into functions.
        made = {r['id'] for r in d['per_recipe'] if r.get('result') == 'ok' and r['entry'] in refuse}
        want = set()
        for rid in made:
            r = json.loads((OV_RECIPES / f'{rid}.json').read_text())
            want.add((r['entry'], tuple(sorted((c[0], c[1], c[2]) for c in r['constants']))))
        self.assertGreater(len(want), len(refuse))
        got = []
        for f in sorted(s.glob('.nvmtl-fail.*')):
            kv, consts = {}, []
            for line in f.read_text().splitlines()[1:]:
                k, _, v = line.partition('=')
                if k == 'constant':
                    i, t, n, h = v.split('\t'); consts.append((int(i), int(t), h[:2 * int(n)]))
                else:
                    kv[k] = v
            self.assertEqual((kv['code'], kv['site'], kv['status'], kv['route'], kv['stage']),
                             ('test-refusal', 'RefuseFrontend.c:1', '-2', 'nir-fallback', 'fragment'), f.name)
            self.assertTrue(f.name.startswith(f'.nvmtl-fail.{kv["id"]}.route-replay.'))
            self.assertNotEqual(kv['options'], '-')
            air = s / kv['air.file']
            self.assertEqual(hashlib.sha256(air.read_bytes()).hexdigest(), kv['air.sha256'])
            got.append((kv['entry'], tuple(sorted(consts))))
        self.assertEqual(len(got), len(set(got)))   # one record per distinct compile
        self.assertEqual(set(got), want)
        stats = next(s.glob('.nvmtl-route.*')).read_text()
        self.assertRegex(stats, r'\nfallback=\d+\t[^\t]+\t\[test-refusal @RefuseFrontend\.c:1\] refused by the test: ')
        # #362: each real refusal counts once (one bsn_compile per distinct specialization, then the refusal memo)
        self.assertIn(f'\nnircache.refused={len(got)}\n', stats)
        self.assertIn('\nnircache.deferred=0\n', stats)
        # Each record holds the whole compile: replayed through the real frontend (which the stand-in refused in front
        # of), it compiles.
        rep = self.tmp / 'route-fail-replay'
        subprocess.run(['xcrun', 'clang', '-arch', 'x86_64', '-Wall', '-Wextra', '-Werror', str(METAL / 'tests/RouteFailReplay.c'),
                        '-o', str(rep)], check=True)
        for f in sorted(s.glob('.nvmtl-fail.*')):
            p = subprocess.run(['arch', '-x86_64', str(rep), str(self.tmp / 'real-frontend.dylib'), str(f)], capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr)
            r = json.loads(p.stdout)
            self.assertEqual(r['rc'], 0, (f.name, r))
            self.assertGreater(r['container_bytes'], 0)

    @unittest.skipUnless(ENTRY_BUNDLE.is_dir() and ENTRY_USERLAND.is_dir() and os.path.isfile(COREDISPLAY),
                         'plugin build, userland 017 or CoreDisplay library absent')
    def test_entry_recipe_over_noop_shim(self):
        """#620 through the plugin over the noop xe shim: an unspecialized entry translated on a miss spools an entry
        recipe; replaying it as bigsurf-shaderfill does writes the same SPIR-V file name; a process whose store holds
        that file is served from the store and translates and spools nothing."""
        import struct
        exe = self.tmp / 'route-replay'
        subprocess.run(['xcrun', 'clang', '-target', 'x86_64-apple-macos14.4', '-fobjc-arc', '-O1', '-Wall', '-Wextra', '-Werror',
                        str(METAL / 'tests/RouteReplay.m'), '-o', str(exe), '-framework', 'Foundation', '-framework', 'Metal'], check=True)
        subprocess.run(['codesign', '--force', '--sign', '-', str(exe)], check=True, capture_output=True)
        extra = self.tmp / 'extra'; extra.mkdir(); (self.tmp / 'none').mkdir()
        for stage, entry in (('fragment', 'ColorFill'), ('vertex', 'ViewportToNDC')):   # matched by library and entry
            rid = hashlib.sha256(b'BIGSURF-RECIPE\0' + struct.pack('<I', 1) + bytes(32) + stage.encode() + b'\0' +
                                 entry.encode() + b'\0' + struct.pack('<I', 0)).hexdigest()
            (extra / f'{rid}.json').write_text('{"v":1,"kind":3,"library":"%s","library_sha256":"%s","bitcode_sha256":"%s",'
                                               '"stage":"%s","entry":"%s","constants":[],"state":""}\n' % (COREDISPLAY, '0' * 64, '0' * 64, stage, entry))
        lib = ENTRY_USERLAND / 'stage/lib'
        env = {k: v for k, v in os.environ.items() if not k.startswith(('NVMTL_', 'DYLD_', 'MESA_'))}
        env.update(INTEL_STUB_GPU_PLATFORM='lnl', NVMTL_ICD_LIB=str(lib / 'libvulkan_intel.dylib'), NVMTL_NO_POOL_REUSE='1')
        dyld = [f'DYLD_LIBRARY_PATH={lib}', f'DYLD_INSERT_LIBRARIES={lib / "libintel_noop_drm_shim.dylib"}']
        def run(name, recipes, more=()):
            s = self.tmp / name
            cmd = ['arch', '-x86_64', '/usr/bin/env'] + dyld + [str(exe), '--route', 'spirv', '--scratch', str(s), '--json', str(self.tmp / f'{name}.json'),
                   '--plugin', str(ENTRY_BUNDLE / 'Contents/MacOS/BigSurfMTLDriver')] + list(recipes) + list(more)
            p = subprocess.run(cmd, env=env, capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr[-2000:])
            d = json.loads((self.tmp / f'{name}.json').read_text())
            self.assertEqual(sorted(r['entry'] for r in d['per_recipe'] if r.get('result') == 'ok'), ['ColorFill', 'ViewportToNDC'])
            own = sorted(n.name.split('.')[0] + '.' + n.name.split('.')[1] for n in (s / 'spvcache').glob('*.c3.spv')
                         if n.name.split('.')[1] in ('fragment', 'vertex')) if (s / 'spvcache').is_dir() else []
            return s, own, sorted((s / 'store/spool').glob('*.json'))
        a, own_a, spool_a = run('a', ['--recipes', str(self.tmp / 'none'), '--extra', str(extra)])
        recipes = [json.loads(f.read_text()) for f in spool_a]
        self.assertEqual(sorted((r['kind'], r['entry'], r['constants']) for r in recipes), [(3, 'ColorFill', []), (3, 'ViewportToNDC', [])])
        self.assertEqual(own_a, sorted(f"{r['bitcode_sha256']}.{r['stage']}" for r in recipes))   # the entry key is the bitcode's
        c, own_c, _ = run('c', ['--recipes', str(a / 'store/spool')])                                    # the fill's replay
        self.assertEqual(own_c, own_a)
        d, own_d, spool_d = run('d', ['--recipes', str(a / 'store/spool')], ['--store-from', str(c)])
        self.assertEqual((own_d, spool_d), ([], []))
        hits = [l for l in (d / 'nvmtl.log').read_text(errors='replace').splitlines() if 'shader store: hit' in l]
        self.assertTrue(any(f"spvcache/{r['bitcode_sha256']}.fragment." in l for l in hits for r in recipes if r['entry'] == 'ColorFill'), hits)

    @unittest.skipUnless(LINK_BUNDLE.is_dir() and LINK_USERLAND.is_dir() and (OV_LIBS / RENDERBOX.lstrip('/')).is_file(),
                         'plugin build, userland 018 or the RenderBox library absent')
    def test_visible_function_deferral_over_noop_shim(self):
        """#218 through the plugin over the noop xe shim: RenderBox's custom_effect_fragment calls the visible function
        custom_fn, which only a pipeline's linked functions supply. Made into a function at library time (the
        constant of the Surface's k049 record) under nir and nir-fallback, it is deferred to pipeline creation with
        no refusal counted and no refusal record written."""
        import struct
        exe = self.tmp / 'route-replay'
        subprocess.run(['xcrun', 'clang', '-target', 'x86_64-apple-macos14.4', '-fobjc-arc', '-O1', '-Wall', '-Wextra', '-Werror',
                        str(METAL / 'tests/RouteReplay.m'), '-o', str(exe), '-framework', 'Foundation', '-framework', 'Metal'], check=True)
        subprocess.run(['codesign', '--force', '--sign', '-', str(exe)], check=True, capture_output=True)
        extra = self.tmp / 'extra'; extra.mkdir(); (self.tmp / 'none').mkdir()
        k = bytes.fromhex('65040000820000005e1401000c000000')   # constant 0, MTLDataType 36 (16 bytes)
        rid = hashlib.sha256(b'BIGSURF-RECIPE\0' + struct.pack('<I', 1) + bytes(32) + b'fragment\0custom_effect_fragment\0' +
                             struct.pack('<IIII', 1, 0, 36, len(k)) + k).hexdigest()
        (extra / f'{rid}.json').write_text('{"v":1,"kind":1,"library":"%s","library_sha256":"%s","bitcode_sha256":"%s","stage":"fragment",'
                                           '"entry":"custom_effect_fragment","constants":[[0,36,"%s"]],"state":""}\n'
                                           % (RENDERBOX, '0' * 64, '0' * 64, k.hex()))
        lib = LINK_USERLAND / 'stage/lib'
        env = {k: v for k, v in os.environ.items() if not k.startswith(('NVMTL_', 'DYLD_', 'MESA_'))}
        env.update(INTEL_STUB_GPU_PLATFORM='lnl', NVMTL_ICD_LIB=str(lib / 'libvulkan_intel.dylib'), NVMTL_NO_POOL_REUSE='1',
                   NVMTL_ROUTE_OVERRIDE=str(self.tmp / 'missing.conf'))
        for route in ('nir', 'nir-fallback'):
            s = self.tmp / route
            cmd = ['arch', '-x86_64', '/usr/bin/env', f'DYLD_LIBRARY_PATH={lib}', f'DYLD_INSERT_LIBRARIES={lib / "libintel_noop_drm_shim.dylib"}',
                   str(exe), '--route', route, '--scratch', str(s), '--json', str(self.tmp / f'{route}.json'), '--recipes', str(self.tmp / 'none'),
                   '--extra', str(extra), '--plugin', str(LINK_BUNDLE / 'Contents/MacOS/BigSurfMTLDriver'), '--library-root', str(OV_LIBS)]
            p = subprocess.run(cmd, env=env, capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr[-2000:])
            d = json.loads((self.tmp / f'{route}.json').read_text())
            self.assertEqual([(r['entry'], r['result']) for r in d['per_recipe']], [('custom_effect_fragment', 'ok')])
            self.assertEqual(sorted(s.glob('.nvmtl-fail.*')), [], route)
            log = (s / 'nvmtl.log').read_text(errors='replace')
            self.assertIn('"custom_effect_fragment" has visible-function references - DEFERRED to pipeline creation', log)
            stats = [f.read_text() for f in s.glob('.nvmtl-route.*')]
            for t in stats:
                self.assertNotRegex(t, r'\n(refusals|fallbacks)=[1-9]', route)
                self.assertIn('\nnircache.refused=0\n', t, route)   # #362: the deferral is not a refusal
            self.assertTrue(any(re.search(r'\nnircache\.deferred=[1-9]', t) for t in stats), route)

    @unittest.skipUnless(HOST_FRONTEND.is_file() and RECIPES.is_dir() and AIR.is_dir(), 'host frontend or recipes absent')
    def test_frontend_loader_on_surface_recipes(self):
        exe = self.tmp / 'BsnLibTests'
        subprocess.run(CFLAGS + [str(METAL / 'tests/BsnLibTests.c'), '-o', str(exe)], check=True)
        p = subprocess.run([str(exe), str(HOST_FRONTEND), str(RECIPES), str(AIR)], capture_output=True, text=True)
        self.assertEqual(p.returncode, 0, p.stdout[-2000:] + p.stderr[-2000:])
        self.assertIn('0 refused', p.stdout)

    @unittest.skipUnless(os.environ.get('BIGSURF_PREWARM_BUNDLE') and os.environ.get('BIGSURF_PREWARM_USERLAND'),
                         'set BIGSURF_PREWARM_BUNDLE and BIGSURF_PREWARM_USERLAND for the built plugin/noop shim')
    def test_shared_nir_over_noop_shim(self):
        """Real recipe replay publishes BSN containers, then a fresh process reads shared NIR without compiling."""
        bundle = Path(os.environ['BIGSURF_PREWARM_BUNDLE'])
        userland = Path(os.environ['BIGSURF_PREWARM_USERLAND'])
        source = self.tmp / 'prewarm.m'; exe = self.tmp / 'prewarm'
        source.write_text(r'''
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <objc/runtime.h>
#include <dlfcn.h>
#include "nvmtl_recipe.h"
#include "nvmtl_shader_route.h"
static id field(id o, const char *name) { return object_getIvar(o, class_getInstanceVariable(object_getClass(o), name)); }
int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 3) return 2;
        void *plugin = dlopen(argv[1], RTLD_NOW);
        if (!plugin) { fprintf(stderr, "%s\n", dlerror()); return 3; }
        id<MTLDevice> device = class_createInstance(NSClassFromString(@"BigSurfMTLDevice"), 0);
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(argv[2])] error:&error];
        if (!library) { fprintf(stderr, "%s\n", error.description.UTF8String); return 4; }
        BOOL (*origin)(id, NSString **, NSData **) = dlsym(plugin, "nvmtl_library_origin");
        int (*replay)(id, const nvmtl_recipe *, char *, size_t) = dlsym(plugin, "nvmtl_fill_replay");
        NSString *path = nil; NSData *key = nil;
        if (!origin || !replay || !origin(library, &path, &key) || key.length != 32) return 5;
        nvmtl_recipe *r = calloc(1, sizeof *r);
        r->kind = NVMTL_RECIPE_ENTRY;
        snprintf(r->library, sizeof r->library, "%s", path.fileSystemRepresentation);
        memcpy(r->library_sha, key.bytes, 32);
        snprintf(r->entry, sizeof r->entry, "ColorFill"); snprintf(r->stage, sizeof r->stage, "fragment");
        NSData *bc = field(library, "_fns")[@"ColorFill"];
        if (!bc) return 6;
        CC_SHA256(bc.bytes, (CC_LONG)bc.length, r->bitcode_sha);
        char why[512] = "";
        const int ok = replay(device, r, why, sizeof why); free(r);
        if (!ok) { fprintf(stderr, "%s\n", why); return 7; }
        id fn = [library newFunctionWithName:@"ColorFill" constantValues:[MTLFunctionConstantValues new] error:&error];
        NSData *blob = field(fn, "_spirv");
        // Like RouteReplay's --plugin mode, the noop device was never initialized: skip Metal teardown.
        _exit(nvmtl_store_accept_container(blob.bytes, blob.length) ? 0 : 8);
    }
}
''')
        subprocess.run(['xcrun', 'clang', '-target', 'x86_64-apple-macos14.4', '-fobjc-arc', '-O1', '-Wall', '-Wextra', '-Werror',
                        '-I', str(METAL / 'plugin'), str(source), '-o', str(exe), '-framework', 'Foundation', '-framework', 'Metal'], check=True)
        subprocess.run(['codesign', '--force', '--sign', '-', str(exe)], check=True, capture_output=True)
        store = self.tmp / 'shared'; (store / 'nircache').mkdir(parents=True)
        empty_override = self.tmp / 'override.conf'; empty_override.write_text('')
        env = {k: v for k, v in os.environ.items() if not k.startswith(('NVMTL_', 'DYLD_', 'MESA_'))}
        env.update(NVMTL_SHADER_COMPILER='nir', NVMTL_SHADER_STORE=str(store), NVMTL_ROUTE_OVERRIDE=str(empty_override))
        lib = userland / 'stage/lib'
        def run(cache, name):
            cache.mkdir(parents=True, exist_ok=True)
            log = self.tmp / (name + '.log')
            p = subprocess.run(['arch', '-x86_64', '/usr/bin/env', f'DYLD_LIBRARY_PATH={lib}',
                                f'DYLD_INSERT_LIBRARIES={lib / "libintel_noop_drm_shim.dylib"}', f'NVMTL_AIRCACHE={cache}',
                                f'NVMTL_LOG_PATH={log}', str(exe), str(bundle / 'Contents/MacOS/BigSurfMTLDriver'), COREDISPLAY],
                               env=env, capture_output=True, text=True, timeout=60)
            self.assertEqual(p.returncode, 0, p.stdout + p.stderr + (log.read_text() if log.exists() else ''))
        run(store / 'aircache', 'fill')
        containers = list((store / 'nircache').glob('*.n1.bsn'))
        self.assertTrue(containers)
        own = self.tmp / 'first-use'
        run(own / 'aircache', 'hit')
        self.assertFalse(list((own / 'nircache').glob('*.n1.bsn')))  # no compile/publication in the new process
        # Refusing another compiler tag must compile to the process's own cache, not rewrite the shared layer.
        for p in containers:
            p.rename(p.with_name(p.name.replace('.sha256-', '.other-compiler-')))
        miss = self.tmp / 'new-tag'
        run(miss / 'aircache', 'miss')
        self.assertTrue(list((miss / 'nircache').glob('*.n1.bsn')))
        self.assertEqual(len(list((store / 'nircache').glob('*.n1.bsn'))), len(containers))
        if os.environ.get('BIGSURF_PREWARM_EVIDENCE'):
            shutil.copytree(self.tmp, os.environ['BIGSURF_PREWARM_EVIDENCE'])

    def test_shaderfill_route_state(self):
        """Production fill startup/planning and tag invalidation, with only the plugin/GPU entry points doubled.
        Empty recipe sets need no GPU. The assertions concern cache deletion and completion state, not log formats."""
        exe = self.tmp / 'bigsurf-shaderfill'
        subprocess.run(['xcrun', 'clang', '-fobjc-arc', '-Wall', '-Wextra', '-Werror', str(METAL / 'fill/shaderfill.m'), '-o', str(exe),
                        '-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOKit', '-framework', 'CoreFoundation'], check=True)
        stub = self.tmp / 'stub.c'
        stub.write_text('#include <stdlib.h>\n#include <stdint.h>\n#include <string.h>\n'
                        'const char *nvmtl_translator_tag(void) { return "spirv-tag"; }\n'
                        'const char *nvmtl_nir_cache_tag(void) {\n'
                        '  if (strcmp(getenv("NVMTL_SHADER_COMPILER"), "nir")) abort();\n'
                        '  if (!getenv("NVMTL_SHADER_STORE") || strcmp(getenv("NVMTL_SHADER_STORE"), getenv("TEST_STORE"))) abort();\n'
                        '  return getenv("TEST_NIR_TAG"); }\n'
                        'int nvmtl_fill_replay(void *d, const void *r, char *w, unsigned long n) { (void)d; (void)r; (void)w; (void)n; abort(); }\n'
                        'int nvmtl_vk_pipeline_cache_uuid(uint8_t *u) { (void)u; return -1; }\n')
        subprocess.run(['xcrun', 'clang', '-dynamiclib', str(stub), '-o', str(self.tmp / 'BigSurfMTLDriver')], check=True)
        s = self.tmp / 'store'
        for d in ('aircache', 'spvcache', 'nircache', 'recipes', 'spool'):
            (s / d).mkdir(parents=True)
        spv = s / 'spvcache/x.vertex.spirv-tag.c3.spv'
        old_nir = s / 'nircache/x.vertex.old-nir.n1.bsn'
        new_nir = s / 'nircache/x.vertex.nir-tag.n1.bsn'
        spv.write_bytes(b'\x03\x02\x23\x07' + bytes(16))
        old_nir.write_bytes(b'old'); new_nir.write_bytes(b'current')
        env = {k: v for k, v in os.environ.items() if not k.startswith(('NVMTL_', 'DYLD_'))}
        env.update(TEST_NIR_TAG='nir-tag', TEST_STORE=str(s))
        def run(route, **extra):
            return subprocess.run([str(exe), '--store', str(s), '--budget', '10'],
                                  env=dict(env, NVMTL_SHADER_COMPILER=route, **extra), capture_output=True, text=True, timeout=30)
        p = run('nir')
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertFalse(old_nir.exists()); self.assertTrue(new_nir.exists()); self.assertTrue(spv.exists())
        self.assertFalse((s / 'state.json').exists())
        # Same tag does not restart a completed sweep. A compiler-tag change does.
        old_nir.write_bytes(b'late-old')
        p = run('nir'); self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertTrue(old_nir.exists())
        p = run('nir', TEST_NIR_TAG='next-nir'); self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertFalse(old_nir.exists()); self.assertFalse(new_nir.exists()); self.assertTrue(spv.exists())
        # Fallback fills NIR in a fresh process before the independent SPIR-V pass; both done sets survive a revert.
        p = run('nir-fallback'); self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        nir_state = (s / 'nir-state.json').read_bytes()
        self.assertTrue((s / 'state.json').exists())
        p = run('spirv'); self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual((s / 'nir-state.json').read_bytes(), nir_state); self.assertTrue(spv.exists())
        # Failure to load the NIR compiler must not advance completion or sweep the layer.
        (s / 'nir-state.json').unlink(); old_nir.write_bytes(b'keep')
        p = run('nir', TEST_NIR_TAG='')
        self.assertEqual(p.returncode, 75, p.stdout + p.stderr)
        self.assertFalse((s / 'nir-state.json').exists()); self.assertTrue(old_nir.exists())
        p = run('nir-fallback', TEST_NIR_TAG='')
        self.assertEqual(p.returncode, 75, p.stdout + p.stderr)  # a completed SPIR-V pass cannot hide child failure
        self.assertFalse((s / 'nir-state.json').exists()); self.assertTrue(old_nir.exists())
        # #867: a seeded store's first fill ignores --ac-only; both passes of nir-fallback record the seed, and only
        # the completing top-level run removes the marker.
        (s / 'seed.json').write_text('{"recipes": 0, "sha256": "%s"}\n' % ('0' * 64))
        p = subprocess.run([str(exe), '--store', str(s), '--budget', '10', '--ac-only'],
                           env=dict(env, NVMTL_SHADER_COMPILER='nir-fallback'), capture_output=True, text=True, timeout=30)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertFalse((s / 'seed.json').exists())
        self.assertEqual(json.loads((s / 'state.json').read_text())['seed'], {'recipes': 0, 'sha256': '0' * 64})
        self.assertEqual(json.loads((s / 'nir-state.json').read_text())['seed']['recipes'], 0)   # the child read it
        # #620: an absent GPU still has a bounded service wait and leaves completion untouched.
        (s / 'recipes' / ('ab' * 32 + '.json')).write_text('{}\n')
        (s / 'state.json').unlink()
        t0 = time.monotonic()
        p = subprocess.run([str(exe), '--store', str(s), '--accel-wait', '1'], env=dict(env, NVMTL_SHADER_COMPILER='spirv'),
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertGreaterEqual(time.monotonic() - t0, 1.0)
        self.assertFalse((s / 'state.json').exists())


if __name__ == '__main__':
    unittest.main()
