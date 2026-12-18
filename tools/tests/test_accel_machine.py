"""Exercise the actual display-machine start/stop with small family doubles."""
import subprocess, tempfile, unittest
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
class MachineTests(unittest.TestCase):
 def test_factory_readiness_and_terminal_failure(self):
  source=(ROOT/'kexts/BigSurfAccel/src/Machines.cpp').read_text(); methods=source[source.index('bool BigSurfDisplayMachine::start('):source.index('// ICL: stop/start')]
  accel=(ROOT/'kexts/BigSurfAccel/src/Accelerator.cpp').read_text()
  for signature in ('void BigSurfAccel::populateAccelConfig(','OSObject *BigSurfAccel::createDisplayPipe('):
   start=accel.index(signature); methods+=accel[start:accel.index('\n}\n',start)+3]
  fixture=(ROOT/'kexts/BigSurfAccel/tests/MachineTests.cpp').read_text().replace('// ACTUAL_METHODS',methods)
  with tempfile.TemporaryDirectory() as d:
   src=Path(d)/'test.cpp'; src.write_text(fixture); exe=Path(d)/'test'
   subprocess.run(['clang++','-std=c++17','-fsanitize=address,undefined',str(src),'-o',str(exe)],check=True)
   subprocess.run([str(exe)],check=True)


if __name__ == '__main__':
    unittest.main()
