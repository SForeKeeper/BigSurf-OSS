import subprocess, tempfile, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

class PrecompileTests(unittest.TestCase):
    def test_recipes_store_lookup_and_fill_plan(self):
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / 'precompile'; work = Path(d) / 'work'; work.mkdir()
            subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                            str(ROOT / 'userspace/BigSurfMetal/tests/PrecompileTests.c'), '-o', str(exe)], check=True)
            subprocess.run([str(exe), str(work)], check=True, capture_output=True)
            # #605: under a sandbox that refuses the store spool the real gate answers and nothing is created there.
            boxed = Path(d) / 'boxed'; boxed.mkdir(); boxed = boxed.resolve()
            (boxed / 'store-spool').mkdir(); (boxed / 'alt-spool').mkdir()
            profile = ('(version 1)(allow default)(deny file-write-create (subpath "%s"))' % (boxed / 'store-spool'))
            subprocess.run(['/usr/bin/sandbox-exec', '-p', profile, str(exe), str(boxed), 'sandboxed'],
                           check=True, capture_output=True)
            # #168/#721: a sandbox that refuses both spools and the first own spool: the second own spool takes it.
            both = Path(d) / 'both'; both.mkdir(); both = both.resolve()
            for n in ('store-spool', 'alt-spool', 'own-spool', 'own-refused'): (both / n).mkdir()
            profile = '(version 1)(allow default)' + ''.join('(deny file-write-create (subpath "%s"))' % (both / n)
                                                             for n in ('store-spool', 'alt-spool', 'own-refused'))
            subprocess.run(['/usr/bin/sandbox-exec', '-p', profile, str(exe), str(both), 'sandboxed-both'],
                           check=True, capture_output=True)

if __name__ == '__main__':
    unittest.main()
