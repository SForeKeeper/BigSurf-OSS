import os,re,subprocess,tempfile,unittest
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
class NoCopyDeallocator(unittest.TestCase):
 def test_original_range_after_binding_retirement(self):
  metal = ROOT/'userspace/BigSurfMetal'
  contract = (metal/'plugin/NVMTLDevice_contract.m').read_text()
  constructor = contract[contract.index('- (id)newBufferWithBytesNoCopy:'):contract.index('\n- (id)newBufferWithDescriptor:')]
  objects = (metal/'plugin/NVMTLObjects.m').read_text()
  standin_start = objects.index('- (instancetype)initStandinWithDevice:(id)device bytesNoCopy:')
  standin_method = objects[standin_start:objects.index('\n- (NSUInteger)allocatedSize', standin_start)]
  purge_start = objects.index('- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)s {')
  purge_method = objects[purge_start:objects.index('\n- (void)addDebugMarker:', purge_start)]
  dealloc_start = objects.index('- (void)dealloc {', objects.index('void nvmtl_vk_buffer_retire(nvk_buffer *b);'))
  dealloc = objects[dealloc_start:objects.index('\n- (MTLStorageMode)storageMode', dealloc_start)]
  body_start = objects.index('- (MTLStorageMode)storageMode {', dealloc_start)
  buffer_methods = objects[body_start:objects.index('\n- (NSString *)label', body_start)]
  sync_start = objects.index('static void nvmtl_buffer_sync_in(BigSurfMTLBuffer *b)\n{')
  sync_funcs = objects[sync_start:objects.index('\n\n// Apple\'s Metal Performance HUD', sync_start)]
  evsync = (metal/'plugin/NVMTLEventSync.m').read_text()
  copies_start = evsync.index('static NSArray<BigSurfMTLBuffer *> *nvmtl_submission_copies(')
  submission_copies = evsync[copies_start:evsync.index('\n// The resources of a part going early', copies_start)]
  header = (metal/'plugin/NVMTLObjects.h').read_text()
  ivars = re.search(r'@interface BigSurfMTLBuffer : NSObject <MTLBuffer> (\{.*?\}) @end', header, re.S).group(1)
  extensions = '\n'.join(re.findall(r'@interface BigSurfMTLBuffer \(\).*?@end', header, re.S))
  settle = header[header.index('#include <sched.h>'):header.index('\n@interface BigSurfMTLTexture')]
  purge_helper = header[header.index('static inline MTLPurgeableState nvmtl_purge('):header.index('\nstatic inline kern_return_t nvmtl_owner_check')]
  fixture = (metal/'tests/NoCopyDeallocatorTests.m').read_text()
  for marker, production in [
   ('BUFFER_IVARS', ivars),
   ('BUFFER_EXTENSIONS', extensions),
   ('HEADER_HELPERS', settle + '\n' + purge_helper),
   ('SYNC_FUNCTIONS', sync_funcs),
   ('SUBMISSION_COPIES', submission_copies),
   ('STANDIN_METHOD', standin_method),
   ('PURGE_METHOD', purge_method),
   ('DEALLOC', dealloc),
   ('BUFFER_METHODS', buffer_methods),
   ('CONSTRUCTOR', constructor),
  ]:
   assert '// ' + marker in fixture, marker
   fixture = fixture.replace('// '+marker, production)
  with tempfile.TemporaryDirectory() as d:
   env = dict(os.environ, TMPDIR=d)
   src = Path(d)/'test.m'; src.write_text(fixture); out = Path(d)/'test'
   subprocess.run(['xcrun', 'clang', '-mmacosx-version-min=14.4', '-fobjc-arc', '-fblocks', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', str(src), '-framework', 'Foundation', '-framework', 'Metal', '-o', str(out)], check=True, env=env)
   subprocess.run([str(out)], check=True, env=env)

class Readback(unittest.TestCase):
 def test_returned_read_failures_preserve_previous_pixels(self):
  source=(ROOT/'userspace/BigSurfMetal/plugin/nvmtl_vk.c').read_text(); method=source[source.index('static int nvmtl_vk_image_read_rect_impl('):source.index('\nstatic void img_to(',source.index('int nvmtl_vk_image_read('))]
  fixture=(ROOT/'userspace/BigSurfMetal/tests/ReadbackFailureTests.cpp').read_text().replace('// ACTUAL_METHOD',method)
  with tempfile.TemporaryDirectory() as d:
   env = dict(os.environ, TMPDIR=d)
   src=Path(d)/'test.cpp';src.write_text(fixture);out=Path(d)/'test';subprocess.run(['xcrun','clang++','-std=c++17','-fsanitize=address,undefined','-I',str(ROOT/'userspace/BigSurfMetal/plugin'),str(src),'-o',str(out)],check=True,env=env);subprocess.run([str(out)],check=True,env=env)

if __name__ == '__main__':
 unittest.main()
