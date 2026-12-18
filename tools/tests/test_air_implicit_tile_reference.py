"""Native implicit imageblock attachment load/store and tile persistence."""
import os
from pathlib import Path
import struct
import unittest

ROOT=os.environ.get('BIGSURF_IMPLICIT_TILE_EVIDENCE')

@unittest.skipUnless(ROOT,'set implicit imageblock native evidence directory')
class ImplicitTileReference(unittest.TestCase):
    def test_native_attachment_values(self):
        for name,count in [('one',1),('two',2)]:
            expected=[]
            for y in range(32):
                for x in range(32):
                    value=[(x+2*y+3*c)/32 for c in range(4)]
                    for _ in range(count):
                        value=[value[1]+(x%16)/32,value[2]+(y%16)/32,value[3]+0.125,value[0]+0.25]
                    expected.extend(value)
            self.assertEqual((Path(ROOT)/(name+'.bin')).read_bytes(),struct.pack('<4096e',*expected))

    def test_air_uses_observed_intrinsics(self):
        air=(Path(ROOT)/'probe.ll').read_text()
        self.assertIn('@air.load.implicit_imageblock.v4f16(i32 0,',air)
        self.assertIn('@air.store.implicit_imageblock.v4f16(',air)
        self.assertIn('!"air.imageblock", !"implicit"',air)
        self.assertIn('!"air.render_target", i32 0',air)

if __name__=='__main__':unittest.main()
