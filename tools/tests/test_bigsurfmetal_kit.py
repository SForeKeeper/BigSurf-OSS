"""Metal kit producer and verifier, with signed-app boundary controlled in host tests."""
import hashlib
import importlib.util
import json
from pathlib import Path
import plistlib
import subprocess
import tempfile
import unittest
from unittest import mock

ROOT=Path(__file__).resolve().parents[2]
def load(name,path):
    spec=importlib.util.spec_from_file_location(name,ROOT/path); mod=importlib.util.module_from_spec(spec); spec.loader.exec_module(mod); return mod
prep=load('metal_prepare','userspace/BigSurfMetal/probe/prepare-kit.py')
st=load('metal_stage','tools/stage-xe.py')
def sha(path):return hashlib.sha256(path.read_bytes()).hexdigest()

class KitTests(unittest.TestCase):
    def setUp(self):
        self.tmp=tempfile.TemporaryDirectory(); self.addCleanup(self.tmp.cleanup); self.root=Path(self.tmp.name).resolve()
        self.build=self.root/'build'; self.build.mkdir(); self.out=self.root/'metal-kit'
        self.apps=prep.APPS
        for app,ident in self.apps.items():
            contents=self.build/app/'Contents'; (contents/'MacOS').mkdir(parents=True); (contents/'Resources').mkdir()
            (contents/'Info.plist').write_bytes(plistlib.dumps({'CFBundleIdentifier':ident,'CFBundleExecutable':'bsmtl-probe'}))
            (contents/'MacOS/bsmtl-probe').write_bytes(b'executable'); (contents/'Resources/probe.metallib').write_bytes(b'metallib')
            mac=contents/'Frameworks/BigSurfMTLDriver.bundle/Contents/MacOS'; mac.mkdir(parents=True)
            for name in ('BigSurfMTLDriver','libnvmtl_translate.dylib','libdrm.2.dylib','libvulkan_intel.dylib'):
                (mac/name).write_bytes(name.encode())
        self.record={'pass':True,'kit_sha256':'a'*64,'files':prep.tree(self.build)}; self.save()
        self.bad_signature=False; self.bad_entitlements=False
        self.patcher=mock.patch.object(subprocess,'run',side_effect=self.codesign); self.patcher.start(); self.addCleanup(self.patcher.stop)

    def save(self): (self.build/'build.json').write_text(json.dumps(self.record))
    def codesign(self,argv,**kwargs):
        if argv[0]!='codesign': raise AssertionError(argv)
        sandbox='Sandbox.app' in str(argv[-1]); ent={} if 'Discovery' in str(argv[-1]) else {'com.apple.security.cs.disable-library-validation':True}
        if sandbox:ent['com.apple.security.app-sandbox']=True
        if self.bad_entitlements:ent['com.apple.security.temporary-exception.iokit-user-client-class']=['x']
        return subprocess.CompletedProcess(argv,1 if self.bad_signature and '--verify' in argv else 0,
                                           plistlib.dumps(ent) if '-d' in argv else b'',b'')

    def test_prepare_truth_and_stage_verify(self):
        m=prep.prepare(self.build,self.out); self.assertEqual(m['tool'],'userspace/BigSurfMetal/probe/prepare-kit.py')
        self.assertEqual(m['d36_build_sha256'],'a'*64); self.assertEqual(m['source_build_sha256'],sha(self.build/'build.json'))
        self.assertEqual(st.verify_userland_kit(self.out)[1]['files'],m['files'])
        with self.assertRaises(ValueError):prep.prepare(self.build,self.out)
        victim=self.out/'BigSurfMetalProbe.app/Contents/MacOS/bsmtl-probe'; victim.write_bytes(b'changed')
        with self.assertRaises(st.StageError):st.verify_userland_kit(self.out)

    def test_prepare_refuses_changed_missing_extra_symlink_and_signatures(self):
        for case in ('changed','missing','extra','symlink','signature','entitlements'):
            with self.subTest(case=case):
                victim=self.build/'BigSurfMetalProbe.app/Contents/MacOS/bsmtl-probe'; old=victim.read_bytes()
                extra=self.build/'extra'; link=self.build/'link'
                if case=='changed':victim.write_bytes(b'changed')
                if case=='missing':victim.unlink()
                if case=='extra':extra.write_bytes(b'extra')
                if case=='symlink':link.symlink_to(victim)
                self.bad_signature=case=='signature'; self.bad_entitlements=case=='entitlements'
                with self.assertRaises((ValueError,OSError)):prep.prepare(self.build,self.root/('out-'+case))
                self.assertFalse((self.root/('out-'+case)).exists())
                victim.write_bytes(old); extra.unlink(missing_ok=True); link.unlink(missing_ok=True)
                self.bad_signature=self.bad_entitlements=False

    def test_metadata_and_producer_cannot_masquerade(self):
        prep.prepare(self.build,self.out); path=self.out/'kit.json'; original=json.loads(path.read_text())
        for change in ({'kind':'wrong'},{'d36_build_sha256':'bad'},{'apps':{}},{'schema':2},
                       {'tool':'userspace/BigSurfXe/bundle/build.py'}):
            with self.subTest(change=change):
                meta=dict(original,**change); path.write_text(json.dumps(meta))
                with self.assertRaises(st.StageError):st.verify_userland_kit(self.out)
        forged=dict(original,tool='userspace/BigSurfXe/bundle/build.py'); forged.pop('kind'); forged.pop('apps')
        path.write_text(json.dumps(forged))
        with self.assertRaises(st.StageError):st.verify_userland_kit(self.out)
        path.write_text(json.dumps(original))
        self.bad_entitlements=True
        with self.assertRaises(st.StageError):st.verify_userland_kit(self.out)

if __name__=='__main__':unittest.main()
