"""#256: capture-ca's pipeline-creation hooks on a device whose entry points call one another.

The BigSurf plugin implements newRenderPipelineStateWithDescriptor:options:reflection:error: through
newRenderPipelineStateWithDescriptor:error: (NVMTLDevice.m:2093-2102) and its compute variants the same way
(:2155-2157, :2199-2212, :2228-2230). The collector's source is compiled with a double device class that does
the same; each entry point must return the double's pipeline and leave exactly one record.
"""
import os, subprocess, tempfile, unittest
from pathlib import Path

CORPUS = Path(__file__).resolve().parents[2]/'userspace/SurfinAir/corpus'

DRIVER = r'''
#define main capture_ca_main
#include "capture_ca.m"
#undef main
@interface DoubleDevice : NSObject @end
@implementation DoubleDevice
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)e {return [NSObject new];}
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)o
                                reflection:(MTLAutoreleasedRenderPipelineReflection *)r error:(NSError **)e {
    return [self newRenderPipelineStateWithDescriptor:d error:e];}
- (id)newComputePipelineStateWithFunction:(id<MTLFunction>)f error:(NSError **)e {return [NSObject new];}
- (id)newComputePipelineStateWithFunction:(id<MTLFunction>)f options:(MTLPipelineOption)o
                               reflection:(MTLAutoreleasedComputePipelineReflection *)r error:(NSError **)e {
    return [self newComputePipelineStateWithFunction:f error:e];}
- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)o
                                 reflection:(MTLAutoreleasedComputePipelineReflection *)r error:(NSError **)e {
    return [self newComputePipelineStateWithFunction:d.computeFunction error:e];}
- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d error:(NSError **)e {
    return [self newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:nil error:e];}
@end
int main(void) {@autoreleasepool {
    pipelines=[NSMutableArray new];pending=dispatch_group_create();
    computePipelines=[NSMutableArray new];
    Class cls=[DoubleDevice class];
    pipelineOriginal=hook(cls,@selector(newRenderPipelineStateWithDescriptor:error:),(IMP)pipeline);
    pipelineReflectionOriginal=hook(cls,@selector(newRenderPipelineStateWithDescriptor:options:reflection:error:),(IMP)pipelineReflection);
    computeDescriptorOriginal=hook(cls,@selector(newComputePipelineStateWithDescriptor:error:),(IMP)computeDescriptor);
    computeDescriptorReflectionOriginal=hook(cls,@selector(newComputePipelineStateWithDescriptor:options:reflection:error:),(IMP)computeDescriptorReflection);
    computeFunctionOriginal=hook(cls,@selector(newComputePipelineStateWithFunction:error:),(IMP)computeFunction);
    computeFunctionReflectionOriginal=hook(cls,@selector(newComputePipelineStateWithFunction:options:reflection:error:),(IMP)computeFunctionReflection);
    DoubleDevice *device=[DoubleDevice new];
    MTLRenderPipelineDescriptor *render=[MTLRenderPipelineDescriptor new];
    MTLComputePipelineDescriptor *compute=[MTLComputePipelineDescriptor new];
    NSError *error=nil;MTLAutoreleasedRenderPipelineReflection rr=nil;MTLAutoreleasedComputePipelineReflection cr=nil;
    id results[6]={
        [(id)device newRenderPipelineStateWithDescriptor:render error:&error],
        [(id)device newRenderPipelineStateWithDescriptor:render options:0 reflection:&rr error:&error],
        [(id)device newComputePipelineStateWithFunction:nil error:&error],
        [(id)device newComputePipelineStateWithFunction:nil options:0 reflection:&cr error:&error],
        [(id)device newComputePipelineStateWithDescriptor:compute error:&error],
        [(id)device newComputePipelineStateWithDescriptor:compute options:0 reflection:&cr error:&error]};
    unsigned created=0;for(int i=0;i<6;i++)created+=results[i]!=nil;
    printf("created %u render %lu compute %lu\n",created,(unsigned long)pipelines.count,(unsigned long)computePipelines.count);
    return 0;
}}
'''


class PipelineHookReentryTest(unittest.TestCase):
    def test_entry_points_calling_each_other_record_once_each(self):
        with tempfile.TemporaryDirectory() as tmp:
            source, binary = Path(tmp)/'driver.m', Path(tmp)/'driver'
            source.write_text(DRIVER)
            corpus = Path(os.environ.get('CAPTURE_CA_CORPUS', CORPUS))
            build = subprocess.run(['/usr/bin/clang', '-fno-objc-arc', '-fblocks', '-w', '-I', str(corpus), str(source),
                                    '-framework', 'Foundation', '-framework', 'Metal', '-framework', 'QuartzCore',
                                    '-framework', 'CoreGraphics', '-framework', 'ImageIO', '-o', str(binary)],
                                   capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr[-2000:])
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stderr[-2000:])
            self.assertEqual(run.stdout.strip(), 'created 6 render 2 compute 4')


if __name__ == '__main__':
    unittest.main()
