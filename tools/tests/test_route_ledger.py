"""#619 follow-up: tools/route-ledger.py's merge (one entry per failing function, reruns add nothing, a record's code
replaces one taken from text) and verify's marking, and one replay through the host frontend. Run with python3 -I."""
import hashlib, importlib.util, json, shutil, tempfile, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('route_ledger', ROOT / 'tools/route-ledger.py')
L = importlib.util.module_from_spec(spec); spec.loader.exec_module(L)

AIR = b'BC\xc0\xde not really bitcode'
SHA = hashlib.sha256(AIR).hexdigest()


def counters(program, why, extra=''):
    return (f'=== /private/var/tmp/BigSurfShaderSpool/.nvmtl-route.{program}.501\nnvmtl-route-stats 1\nroute=nir-fallback\n'
            f'program={program}\npid=1\nfallbacks=3\nfallback=3\tkernel k\t{why}\n'
            f'fn=kernel\tk\t0e4e2b7f1718\t{SHA[:12]}\tspirv\nfn=kernel\tok\t0e4e2b7f1718\t111111111111\tnir\n{extra}')


def record(program, code='unsupported-intrinsic', site='translator_calls.cpp:472'):
    rid = hashlib.sha256(program.encode()).hexdigest()[:32]
    return rid, (f'nvmtl-route-fail 1\nid={rid}\nprogram={program}\npid=1\nuid=501\nroute=nir-fallback\nplugin=X\nfrontend=F\n'
                 f'written=1\nstage=kernel\nentry=k\ncode={code}\nsite={site}\nstatus=-2\ndetail=AIR intrinsic not implemented: air.x\n'
                 f'air.sha256={SHA}\nair.bytes={len(AIR)}\nair.file=.nvmtl-air.{SHA}\nlibrary=-\nlibrary.sha256=-\nconstants=1\n'
                 f'constant=0\t29\t4\t01000000\noptions=-\nlinked=0\n')


class LedgerTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.inputs = self.tmp / 'ledger/inputs'

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def session(self, name, files):
        d = self.tmp / name
        for rel, text in files.items():
            (d / rel).parent.mkdir(parents=True, exist_ok=True)
            (d / rel).write_bytes(text if isinstance(text, bytes) else text.encode())
        return d

    def test_merge_once_per_function(self):
        why = 'bsn_compile -2: AIR intrinsic not implemented in prototype: air.x'   # a plugin without codes
        s1 = self.session('s1', {'counters.txt': counters('Dock', why) + counters('WindowServer', why)})
        led = L.load(self.tmp / 'none.json')
        L.ingest(led, s1, 's1', self.inputs)
        self.assertEqual(list(led['entries']), [f'kernel\tk\t{SHA[:12]}'])
        e = led['entries'][f'kernel\tk\t{SHA[:12]}']
        self.assertEqual((e['code'], e['code_from'], e['processes'], e['count']), ('unsupported-intrinsic', 'legacy-text', ['Dock', 'WindowServer'], 6))
        before = json.dumps(led, sort_keys=True)
        L.ingest(led, s1, 's1', self.inputs)              # a rerun of the same session adds nothing
        self.assertEqual(json.dumps(led, sort_keys=True), before)
        rid, rec = record('mediaanalysisd')
        s2 = self.session('s2', {f'records/c/.nvmtl-fail.{rid}.mediaanalysisd.501': rec, f'records/c/.nvmtl-air.{SHA}': AIR,
                                 'counters.txt': counters('Dock', '[unsupported-intrinsic @translator_calls.cpp:472] AIR intrinsic not implemented: air.x')})
        L.ingest(led, s2, 's2', self.inputs)
        L.ingest(led, s2, 's2', self.inputs)
        self.assertEqual(len(led['entries']), 1)
        e = led['entries'][f'kernel\tk\t{SHA[:12]}']
        self.assertEqual((e['code'], e['code_from'], e['site'], e['air']), ('unsupported-intrinsic', 'record', 'translator_calls.cpp:472', SHA))
        self.assertEqual((e['first_seen'], e['last_seen'], e['processes']), ('s1', 's2', ['Dock', 'WindowServer', 'mediaanalysisd']))
        self.assertEqual(e['count'], 6 + 3 + 1)
        self.assertEqual(list(e['inputs']), [rid])
        self.assertEqual((self.inputs / f'.nvmtl-air.{SHA}').read_bytes(), AIR)
        q = L.queue(led)
        self.assertEqual([(g['code'], g['functions'], len(g['processes'])) for g in q], [('unsupported-intrinsic', 1, 3)])

    def test_unnamed_spirv_functions(self):
        # A function made only as SPIR-V that no fallback line names takes the file's one reason for its stage; an
        # override line is the owner's record, with its note.
        extra = f'fn=kernel\tk2\t0e4e2b7f1718\t222222222222\tspirv\noverride=2\tfragment\tbad\t333333333333\tline 2\n'
        s = self.session('s', {'counters.txt': counters('Dock', '[constant-buffer-range @frontend.cpp:144] UBO 30', extra),
                               'override.conf': '# list\nbad   # hangs the GPU in Dock (run 12)\n'})
        led = L.load(self.tmp / 'none.json'); L.ingest(led, s, 's', self.inputs)
        k2 = led['entries']['kernel\tk2\t222222222222']
        self.assertEqual((k2['code'], k2['site']), ('constant-buffer-range', 'frontend.cpp:144'))
        ov = led['entries']['fragment\tbad\t333333333333']
        self.assertEqual((ov['code'], ov['detail']), ('override', 'hangs the GPU in Dock (run 12)'))
        self.assertNotIn('kernel\tok\t111111111111', led['entries'])

    def test_current_reason_and_logs(self):
        # A newer session's reason replaces an older one's; one that says only how the function became SPIR-V does not.
        # A function the counter file names without a reason takes the plugin log's; one only the log names is entered
        # under the program its pid names, and joins its AIR when a later session gives it.
        tex = 'bsn_compile -2: texture index 64 >= 16 (ABI v1 non-bindless T# limit)'
        extra = 'fn=kernel\tk3\t0e4e2b7f1718\t333333333333\tspirv\n'
        log = ('pid 1 NVMTL: nir-fallback: k3 (kernel) refused by the NIR route (bsn_compile -6: calls f.MTL_VISIBLE_FN_REF, '
               'which no linked function resolves) - its module is SPIR-V; a pipeline that uses it is built from SPIR-V\n'
               'pid 1 NVMTL: nir-fallback: k4 (kernel) refused by the NIR route (bsn_compile -4: post-tessellation vertex '
               'function k4 (tessellation is not carried))\n')
        led = L.load(self.tmp / 'none.json')
        L.ingest(led, self.session('s1', {'counters.txt': counters('Dock', 'bsn_compile -2: constant buffer(30): selected '
                                                                   'resource contract supports only UBO 0..15', extra),
                                          'nvmtl.log': log}), 's1', self.inputs)
        L.ingest(led, self.session('s2', {'counters.txt': counters('Dock', tex)}), 's2', self.inputs)
        L.ingest(led, self.session('s3', {'counters.txt': counters('Dock', 'its module is SPIR-V from a path the NIR route does not carry')}),
                 's3', self.inputs)
        e = led['entries'][f'kernel\tk\t{SHA[:12]}']
        self.assertEqual((e['code'], e['code_session']), ('translator_args.setupArgs', 's2'))
        self.assertEqual(list(e['codes']), ['constant-buffer-range', 'translator_args.setupArgs', 'route.spirv-path'])
        k3 = led['entries']['kernel\tk3\t333333333333']
        self.assertEqual((k3['code'], k3['code_from']), ('linked-extern', 'log'))
        k4 = led['entries']['kernel\tk4\t-']
        self.assertEqual((k4['code'], k4['processes']), ('tessellation', ['Dock']))
        rid, rec = record('Dock', code='tessellation', site='bsn.cpp:90')
        rec = rec.replace('entry=k\n', 'entry=k4\n').replace('linked=0\n', 'linked=1\nlink=f\tf\t.nvmtl-air.' + 'ab' * 32 + '\n')
        L.ingest(led, self.session('s4', {f'r/.nvmtl-fail.{rid}.Dock.501': rec, f'r/.nvmtl-air.{SHA}': AIR,
                                          'r/.nvmtl-air.' + 'ab' * 32: b'not those bytes'}), 's4', self.inputs)
        self.assertNotIn('kernel\tk4\t-', led['entries'])
        k4 = led['entries'][f'kernel\tk4\t{SHA[:12]}']
        self.assertEqual((k4['code'], k4['code_from'], k4['first_seen'], k4['count']), ('tessellation', 'record', 's1', 2))
        self.assertIsNone(k4['inputs'][rid]['air'])   # a linked function's AIR that is not what its name says: no replay
        self.assertFalse((self.inputs / ('.nvmtl-air.' + 'ab' * 32)).exists())

    def test_verify_marks(self):
        led = {'schema': 1, 'sessions': ['s'], 'entries': {}}
        def entry(code, inputs=True):
            return {'stage': 'kernel', 'entry': code, 'air': SHA, 'code': code, 'status': 'open', 'processes': ['p'], 'count': 1,
                    'inputs': {'r': {'id': 'r', 'record': 'rec', 'air': 'a'}} if inputs else {}}
        led['entries'] = {'a': entry('unsupported-intrinsic'), 'b': entry('unsupported-type'), 'c': entry('route.spirv-path'),
                          'd': entry('frontend.parse', inputs=False)}
        results = {'unsupported-intrinsic': {'rc': 0, 'code': ''}, 'unsupported-type': {'rc': -2, 'code': 'unsupported-type'},
                   'route.spirv-path': {'rc': 0, 'code': ''}}
        current = {}
        def runner(rec):
            return results[current['code']]
        for k, e in led['entries'].items():   # one entry per call, so the stub knows which it replays
            current['code'] = e['code']
            L.verify({'entries': {k: e}}, self.tmp, self.tmp / 'frontend.dylib', runner=runner)
        a, b, c, d = (led['entries'][k] for k in 'abcd')
        self.assertEqual((a['status'], a['verify']['result']), ('fixed', 'accepted'))
        self.assertEqual((b['status'], b['verify']['result'], b['verify']['reproduced']), ('open', 'refused', True))
        self.assertEqual((c['status'], c['verify']['result']), ('open', 'accepted'))   # the plugin's check, not the compiler's
        self.assertEqual((d['status'], 'verify' in d), ('open', False))
        results['unsupported-intrinsic'] = {'rc': -2, 'code': 'unsupported-pointer'}   # a later compiler refuses it again
        current['code'] = 'unsupported-intrinsic'
        L.verify({'entries': {'a': a}}, self.tmp, self.tmp / 'frontend.dylib', runner=runner)
        self.assertEqual((a['status'], a['verify']['code'], a['verify']['reproduced']), ('open', 'unsupported-pointer', False))

    def test_record_of_an_uncoded_frontend(self):
        # A frontend without refusal codes gives the plugin only its status: the entry takes the code the text maps to,
        # and a host replay that refuses with the same status reproduces it.
        rid, rec = record('WindowServer', code='frontend', site='-')
        rec = rec.replace('detail=AIR intrinsic not implemented: air.x', 'detail=bsn_compile -2: texture index 64 >= 16 (ABI v1 non-bindless T# limit)')
        led = L.load(self.tmp / 'none.json')
        L.ingest(led, self.session('s', {f'r/.nvmtl-fail.{rid}.WindowServer.88': rec, f'r/.nvmtl-air.{SHA}': AIR}), 's', self.inputs)
        e = led['entries'][f'kernel\tk\t{SHA[:12]}']
        self.assertEqual((e['code'], e['code_from'], e['inputs'][rid]['status_code']), ('translator_args.setupArgs', 'record', 'frontend'))
        L.verify(led, self.inputs, self.tmp / 'f.dylib', runner=lambda rec: {'rc': -2, 'code': 'translator_args.bindTextures'})
        self.assertEqual((e['status'], e['verify']['reproduced']), ('open', True))
        L.verify(led, self.inputs, self.tmp / 'f.dylib', runner=lambda rec: {'rc': -3, 'code': 'plugin_adapter.lower'})
        self.assertEqual((e['status'], e['verify']['reproduced']), ('open', False))

    @unittest.skipUnless(L.HOST_FRONTEND.is_file(), 'host frontend build absent')
    def test_replay_through_host_frontend(self):
        """The replay tool gives the input to the host compiler: bytes that are not bitcode are refused with the
        frontend's code."""
        rid, rec = record('Dock', code='frontend.air_frontend_mem', site='frontend.cpp:1')
        s = self.session('s', {f'r/.nvmtl-fail.{rid}.Dock.501': rec, f'r/.nvmtl-air.{SHA}': AIR})
        led = L.load(self.tmp / 'none.json'); L.ingest(led, s, 's', self.inputs)
        (self.tmp / 'ledger/bin').mkdir(parents=True)
        self.assertEqual(L.verify(led, self.inputs, L.HOST_FRONTEND), 1)
        e = next(iter(led['entries'].values()))
        self.assertEqual((e['status'], e['verify']['result']), ('open', 'refused'))
        self.assertTrue(e['verify']['code'] and e['verify']['site'].endswith(tuple('0123456789')), e['verify'])


if __name__ == '__main__':
    unittest.main()
