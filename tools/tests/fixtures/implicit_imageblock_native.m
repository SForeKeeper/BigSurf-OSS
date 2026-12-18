#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
int main(int argc,const char **argv) { @autoreleasepool {
 if(argc!=4)return 2;
 id<MTLDevice> device=MTLCreateSystemDefaultDevice();NSError *error=nil;
 id<MTLLibrary> library=[device newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])] error:&error];
 if(!library){NSLog(@"library %@",error);return 2;}
 MTLTileRenderPipelineDescriptor *pd=[MTLTileRenderPipelineDescriptor new];
 pd.tileFunction=[library newFunctionWithName:@"implicit_tile_transform"];
 pd.colorAttachments[0].pixelFormat=MTLPixelFormatRGBA16Float;
 pd.threadgroupSizeMatchesTileSize=YES;
 id<MTLRenderPipelineState> pipeline=[device newRenderPipelineStateWithTileDescriptor:pd options:0 reflection:nil error:&error];
 if(!pipeline){NSLog(@"pipeline %@",error);return 2;}
 const NSUInteger width=32,height=32;
 MTLTextureDescriptor *td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:width height:height mipmapped:NO];
 td.usage=MTLTextureUsageRenderTarget;td.storageMode=MTLStorageModeShared;
 id<MTLTexture> texture=[device newTextureWithDescriptor:td];
 _Float16 initial[32*32*4];
 for(unsigned y=0;y<height;y++)for(unsigned x=0;x<width;x++)for(unsigned c=0;c<4;c++)initial[(y*width+x)*4+c]=(x+y*2+c*3)*0.03125;
 [texture replaceRegion:MTLRegionMake2D(0,0,width,height) mipmapLevel:0 withBytes:initial bytesPerRow:width*8];
 MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
 pass.colorAttachments[0].texture=texture;pass.colorAttachments[0].loadAction=MTLLoadActionLoad;pass.colorAttachments[0].storeAction=MTLStoreActionStore;
 pass.tileWidth=16;pass.tileHeight=16;
 id<MTLCommandQueue> queue=[device newCommandQueue];id<MTLCommandBuffer> command=[queue commandBuffer];
 id<MTLRenderCommandEncoder> encoder=[command renderCommandEncoderWithDescriptor:pass];
 [encoder setRenderPipelineState:pipeline];
 int count=atoi(argv[3]);
 for(int i=0;i<count;i++)[encoder dispatchThreadsPerTile:MTLSizeMake(16,16,1)];
 [encoder endEncoding];[command commit];[command waitUntilCompleted];
 if(command.status!=MTLCommandBufferStatusCompleted){NSLog(@"execution %@",command.error);return 2;}
 _Float16 result[32*32*4];[texture getBytes:result bytesPerRow:width*8 fromRegion:MTLRegionMake2D(0,0,width,height) mipmapLevel:0];
 NSData *data=[NSData dataWithBytes:result length:sizeof(result)];
 if(![data writeToFile:@(argv[2]) atomically:YES])return 2;
 printf("device=%s tile=16x16 extent=32x32 passes=%d bytes=%zu sampleLength=%lu\n",device.name.UTF8String,count,sizeof(result),(unsigned long)pipeline.imageblockSampleLength);
 return 0;
}}
