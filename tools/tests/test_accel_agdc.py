"""Build the production AGDC implementation against host IOKit doubles."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
ROOT=Path(__file__).resolve().parents[2]
class AGDCTests(unittest.TestCase):
 def test_association(self):
  with tempfile.TemporaryDirectory() as tmp:
   src=ROOT/'kexts/BigSurfAccel/tests';out=Path(tmp)/'agdc'
   subprocess.run(['xcrun','clang++','-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',
                   '-I'+str(src/'agdc-stubs'),str(src/'AGDCTests.cpp'),'-o',str(out)],check=True)
   result=subprocess.run([str(out)],text=True,capture_output=True,check=True,env=dict(os.environ,ASAN_OPTIONS='detect_leaks=0'))
   self.assertIn('"FAIL":0',result.stdout)
if __name__=='__main__':unittest.main()
