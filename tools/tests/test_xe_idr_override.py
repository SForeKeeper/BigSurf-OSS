"""Exercise the actual owned LinuxKPI IDR override with allocation and lock doubles."""
import os, subprocess, tempfile, unittest
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
class IdrOverride(unittest.TestCase):
 def test_actual_override(self):
  base=ROOT/'kexts/BigSurfXe/tests/idr'
  with tempfile.TemporaryDirectory() as d:
   sync=(ROOT/'kexts/BigSurfXe/vendor/drm-kmod/drivers/gpu/drm/drm_syncobj.c').read_text(); a=sync.index('int drm_syncobj_get_handle('); b=sync.index('\nEXPORT_SYMBOL(drm_syncobj_get_handle)',a)
   gem=(ROOT/'kexts/BigSurfXe/vendor/drm-kmod/drivers/gpu/drm/drm_gem.c').read_text(); c=gem.index('int\ndrm_gem_handle_create_tail('); e=gem.index('\n/**',c)
   source=(base/'IdrOverrideTests.c').read_text().replace('// ACTUAL_DRM_CALLERS',sync[a:b]+'\n'+gem[c:e]); fixture=Path(d)/'IdrOverrideGenerated.c'; fixture.write_text(source.replace('#include \"../../glue/linuxkpi/linux_idr.c\"', '#include \"'+str(ROOT/'kexts/BigSurfXe/glue/linuxkpi/linux_idr.c')+'\"'))
   exe=Path(d)/'test';subprocess.run(['clang','-std=c11','-fsanitize=address,undefined','-fno-sanitize-recover=all','-pthread','-I'+str(base/'stubs'),str(fixture),'-o',str(exe)],check=True);r=subprocess.run([str(exe)],capture_output=True,text=True,check=True,env=dict(os.environ,ASAN_OPTIONS='detect_leaks=0'));self.assertIn('idr override PASS',r.stdout)
