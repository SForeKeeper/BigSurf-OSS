// Native replay of captured, CPU-backed solid-scene draws. No CARenderer in replay.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static void fail(NSString *message){[NSException raise:@"replay" format:@"%@",message];}
static id checked(id value,NSString *message){if(!value)fail(message);return value;}
static NSData *bytes(NSString *root,NSDictionary *binding){
    NSString *name=binding[@"file"];if(!name || ![name.lastPathComponent isEqual:name])fail(@"missing snapshot");
    NSData *data=checked([NSData dataWithContentsOfFile:[root stringByAppendingPathComponent:name]],@"snapshot read");
    if(data.length!=[binding[@"bytes"] unsignedIntegerValue])fail(@"snapshot extent");return data;
}
static id<MTLFunction> function(id<MTLLibrary> library,NSDictionary *record){
    MTLFunctionConstantValues *values=[MTLFunctionConstantValues new];
    for(NSString *key in record[@"captured_constants"]){NSDictionary *constant=record[@"captured_constants"][key];
        NSString *hex=constant[@"bytes_hex"];if(!hex || hex.length%2 || ![constant[@"byte_order"] isEqual:@"little"])fail(@"constant bytes");
        NSMutableData *data=[NSMutableData dataWithLength:hex.length/2];unsigned char *dst=data.mutableBytes;
        for(NSUInteger i=0;i<data.length;i++){unsigned value;if(sscanf([[hex substringWithRange:NSMakeRange(i*2,2)] UTF8String],"%2x",&value)!=1)fail(@"constant hex");dst[i]=value;}
        MTLDataType type=[constant[@"type"] unsignedIntegerValue];
        if([key hasPrefix:@"name:"])[values setConstantValue:data.bytes type:type withName:[key substringFromIndex:5]];
        else if([key hasPrefix:@"index:"])[values setConstantValue:data.bytes type:type atIndex:[[key substringFromIndex:6] integerValue]];
        else fail(@"constant key");
    }
    NSError *error=nil;id<MTLFunction> result=[library newFunctionWithName:record[@"source_name"] constantValues:values error:&error];
    [values release];return checked(result,error.description?:@"specialized function");
}
static id<MTLRenderPipelineState> pipeline(id<MTLDevice> device,id<MTLLibrary> library,NSDictionary *record){
    MTLRenderPipelineDescriptor *d=[MTLRenderPipelineDescriptor new];
    d.vertexFunction=function(library,record[@"vertex"]);d.fragmentFunction=function(library,record[@"fragment"]);
    d.rasterSampleCount=[record[@"samples"] unsignedIntegerValue];d.alphaToCoverageEnabled=[record[@"alpha_to_coverage"] boolValue];
    d.depthAttachmentPixelFormat=[record[@"depth_format"] unsignedIntegerValue];d.stencilAttachmentPixelFormat=[record[@"stencil_format"] unsignedIntegerValue];
    for(NSDictionary *a in record[@"attachments"]){MTLRenderPipelineColorAttachmentDescriptor *c=d.colorAttachments[[a[@"index"] unsignedIntegerValue]];
        c.pixelFormat=[a[@"format"] unsignedIntegerValue];c.blendingEnabled=[a[@"blend"] boolValue];
        c.sourceRGBBlendFactor=[a[@"src_rgb"] unsignedIntegerValue];c.destinationRGBBlendFactor=[a[@"dst_rgb"] unsignedIntegerValue];c.rgbBlendOperation=[a[@"rgb_op"] unsignedIntegerValue];
        c.sourceAlphaBlendFactor=[a[@"src_alpha"] unsignedIntegerValue];c.destinationAlphaBlendFactor=[a[@"dst_alpha"] unsignedIntegerValue];c.alphaBlendOperation=[a[@"alpha_op"] unsignedIntegerValue];c.writeMask=[a[@"write_mask"] unsignedIntegerValue];
    }
    MTLVertexDescriptor *v=[MTLVertexDescriptor vertexDescriptor];
    for(NSDictionary *a in record[@"attributes"]){MTLVertexAttributeDescriptor *x=v.attributes[[a[@"index"] unsignedIntegerValue]];x.format=[a[@"format"] unsignedIntegerValue];x.offset=[a[@"offset"] unsignedIntegerValue];x.bufferIndex=[a[@"buffer"] unsignedIntegerValue];}
    for(NSDictionary *a in record[@"layouts"]){MTLVertexBufferLayoutDescriptor *x=v.layouts[[a[@"index"] unsignedIntegerValue]];x.stride=[a[@"stride"] unsignedIntegerValue];x.stepFunction=[a[@"step_function"] unsignedIntegerValue];x.stepRate=[a[@"step_rate"] unsignedIntegerValue];}
    d.vertexDescriptor=v;NSError *error=nil;id result=[device newRenderPipelineStateWithDescriptor:d error:&error];[d release];return checked(result,error.description?:@"pipeline");
}
#include "replay_passes.h"
int main(int argc,const char **argv){@autoreleasepool{@try{
    if(argc==6 || argc==7)return replayPasses(argv,argc==7);
    if(argc!=5)fail(@"usage: replay-ca CAPTURE_DIR QUARTZCORE_LIBRARY OUTPUT INITIAL_VARIANT");
    NSString *root=[NSString stringWithUTF8String:argv[1]];NSError *error=nil;
    NSDictionary *capture=checked([NSJSONSerialization JSONObjectWithData:checked([NSData dataWithContentsOfFile:[root stringByAppendingPathComponent:@"capture.json"]],@"capture read") options:0 error:&error],@"capture JSON");
    NSMutableArray *draws=[NSMutableArray array];for(NSDictionary *d in capture[@"draws"])if([d[@"scene"] isEqual:@"solid"])[draws addObject:d];
    if(draws.count!=2)fail(@"expected two captured solid draws");
    id<MTLDevice> device=checked(MTLCreateSystemDefaultDevice(),@"Metal device");
    id<MTLLibrary> library=checked([device newLibraryWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[2]]] error:&error],error.description?:@"library");
    NSMutableDictionary *pipelines=[NSMutableDictionary dictionary];
    for(NSDictionary *d in draws){NSNumber *key=d[@"pipeline_id"];if(!pipelines[key]){
        NSDictionary *record=capture[@"pipelines"][[key unsignedIntegerValue]];
        if([record[@"depth_format"] unsignedIntegerValue] || [record[@"stencil_format"] unsignedIntegerValue])fail(@"depth/stencil not captured");
        pipelines[key]=pipeline(device,library,record);
    }}
    MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];id<MTLTexture> target=nil;
    for(NSDictionary *a in draws[0][@"attachments"]){NSUInteger index=[a[@"index"] unsignedIntegerValue];NSDictionary *t=a[@"texture"];
        MTLTextureDescriptor *td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:[t[@"format"] unsignedIntegerValue] width:[t[@"width"] unsignedIntegerValue] height:[t[@"height"] unsignedIntegerValue] mipmapped:NO];
        td.storageMode=[t[@"storage_mode"] unsignedIntegerValue];td.usage=MTLTextureUsageRenderTarget;
        id<MTLTexture> image=checked([device newTextureWithDescriptor:td],@"attachment allocation");
        pass.colorAttachments[index].texture=image;pass.colorAttachments[index].loadAction=[a[@"load"] unsignedIntegerValue];pass.colorAttachments[index].storeAction=[a[@"store"] unsignedIntegerValue];
        if(index==0){target=image;NSMutableData *initial=[NSMutableData dataWithLength:td.width*td.height*4];
            unsigned char *p=initial.mutableBytes;BOOL alternate=atoi(argv[4])!=0;
            for(NSUInteger i=0;i<initial.length;i+=4){p[i]=alternate?255:0;p[i+1]=alternate?0:255;p[i+2]=alternate?255:0;p[i+3]=alternate?255:0;}
            [image replaceRegion:MTLRegionMake2D(0,0,td.width,td.height) mipmapLevel:0 withBytes:initial.bytes bytesPerRow:td.width*4];
        }
    }
    if(!target || target.pixelFormat!=MTLPixelFormatBGRA8Unorm)fail(@"expected BGRA8 target");
    id<MTLCommandQueue> queue=[device newCommandQueue];id<MTLCommandBuffer> command=[queue commandBuffer];id<MTLRenderCommandEncoder> encoder=[command renderCommandEncoderWithDescriptor:pass];
    for(NSDictionary *d in draws){
        if(![d[@"attachments"] isEqual:draws[0][@"attachments"]])fail(@"multiple render passes not supported");
        for(NSDictionary *textures in d[@"textures"])for(NSDictionary *t in textures.allValues)if(![t[@"unbound"] boolValue])fail(@"texture snapshot missing");
        [encoder setRenderPipelineState:pipelines[d[@"pipeline_id"]]];
        for(unsigned stage=0;stage<2;stage++)for(NSString *slot in d[@"buffers"][stage]){
            NSDictionary *binding=d[@"buffers"][stage][slot];id<MTLBuffer> buffer=nil;
            if(![binding[@"unbound"] boolValue]){NSData *data=bytes(root,binding);buffer=checked([device newBufferWithBytes:data.bytes length:data.length options:MTLResourceStorageModeShared],@"buffer");}
            if(stage==0)[encoder setVertexBuffer:buffer offset:0 atIndex:slot.integerValue];else [encoder setFragmentBuffer:buffer offset:0 atIndex:slot.integerValue];
            [buffer release];
        }
        NSArray *v=d[@"viewport"],*s=d[@"scissor"];if(!v || !s)fail(@"viewport/scissor missing");
        [encoder setViewport:(MTLViewport){[v[0] doubleValue],[v[1] doubleValue],[v[2] doubleValue],[v[3] doubleValue],[v[4] doubleValue],[v[5] doubleValue]}];
        [encoder setScissorRect:(MTLScissorRect){[s[0] unsignedIntegerValue],[s[1] unsignedIntegerValue],[s[2] unsignedIntegerValue],[s[3] unsignedIntegerValue]}];
        if(d[@"cull"])[encoder setCullMode:[d[@"cull"] unsignedIntegerValue]];if(d[@"winding"])[encoder setFrontFacingWinding:[d[@"winding"] unsignedIntegerValue]];
        NSDictionary *a=d[@"arguments"];if(![a[@"indexed"] boolValue])fail(@"expected indexed solid draw");
        NSData *indices=bytes(root,d[@"index_buffer"]);id<MTLBuffer> index=[device newBufferWithBytes:indices.bytes length:indices.length options:MTLResourceStorageModeShared];
        [encoder drawIndexedPrimitives:[a[@"primitive"] unsignedIntegerValue] indexCount:[a[@"count"] unsignedIntegerValue] indexType:[a[@"index_type"] unsignedIntegerValue] indexBuffer:index indexBufferOffset:0 instanceCount:[a[@"instances"] unsignedIntegerValue] baseVertex:[a[@"base_vertex"] integerValue] baseInstance:[a[@"base_instance"] unsignedIntegerValue]];[index release];
    }
    [encoder endEncoding];[command commit];[command waitUntilCompleted];if(command.status!=MTLCommandBufferStatusCompleted)fail(command.error.description?:@"GPU completion");
    NSMutableData *pixels=[NSMutableData dataWithLength:target.width*target.height*4];[target getBytes:pixels.mutableBytes bytesPerRow:target.width*4 fromRegion:MTLRegionMake2D(0,0,target.width,target.height) mipmapLevel:0];
    if(![pixels writeToFile:[NSString stringWithUTF8String:argv[3]] atomically:YES])fail(@"output write");
    printf("replayed %lu captured draws, %lu bytes\n",draws.count,pixels.length);return 0;
}@catch(NSException *e){fprintf(stderr,"replay: %s\n",e.description.UTF8String);return 2;}}}
