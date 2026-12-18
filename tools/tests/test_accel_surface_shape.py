"""Exercise the actual legacy-surface shape, level-pitch and unified-memory config bodies (#99)."""
import subprocess, tempfile, unittest
from pathlib import Path
ROOT = Path(__file__).resolve().parents[2]
ACCEL = ROOT / 'kexts/BigSurfAccel'


def body(unit, signature):
    source = (ACCEL / 'src' / unit).read_text()
    start = source.index(signature)
    return source[start:source.index('\n}\n', start) + 3]


class SurfaceShapeTests(unittest.TestCase):
    def test_shape_sizes_buffers_and_lock_pitch(self):
        methods = '\n'.join([
            body('Surfaces.cpp', 'void BigSurfSurface::shapeSurface('),
            body('Memory.cpp', 'uint64_t BigSurfResource::getLevelOffset('),
            body('Memory.cpp', 'void BigSurfResource::calculateIOSurfaceDeviceCacheVRAMBytes('),
            body('Accelerator.cpp', 'void BigSurfAccel::populateAccelConfig('),
        ])
        fixture = (ACCEL / 'tests/SurfaceShapeTests.cpp').read_text().replace('// ACTUAL_METHODS', methods)
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / 'test.cpp'; src.write_text(fixture); exe = Path(d) / 'test'
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                            '-I', str(ACCEL / 'src'), str(src), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()
