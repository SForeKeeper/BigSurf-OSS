// Process-local render-encoder observations; incomplete resources remain explicit gaps.
static NSMutableArray *capturedDraws;
static NSString *drawOutput;
static char encoderStateKey;
static IMP encoderOriginal,bindPipelineOriginal,viewportOriginal,scissorOriginal,cullOriginal,windingOriginal,blendColorOriginal;
static IMP bufferOriginal[2],buffersOriginal[2],offsetOriginal[2],bytesOriginal[2],textureOriginal[2];
static IMP drawOriginal[3],indexedOriginal[3];
static __thread unsigned drawDepth;
static NSUInteger encoderSequence;
static NSNumber *textureIdentity(id<MTLTexture> texture);
static NSNumber *bufferIdentity(id<MTLBuffer> buffer);
static NSMutableDictionary *encoderState(id encoder) {
    NSMutableDictionary *state=objc_getAssociatedObject(encoder,&encoderStateKey);
    if(!state){state=[NSMutableDictionary dictionary];
        state[@"buffers"]=@[[NSMutableDictionary dictionary],[NSMutableDictionary dictionary]];
        state[@"textures"]=@[[NSMutableDictionary dictionary],[NSMutableDictionary dictionary]];
        state[@"samplers"]=@[[NSMutableDictionary dictionary],[NSMutableDictionary dictionary]];
        objc_setAssociatedObject(encoder,&encoderStateKey,state,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
    return state;
}
static NSDictionary *textureInfo(id<MTLTexture> texture) {
    if(!texture)return @{@"unbound":@YES};
    return @{@"resource_id":textureIdentity(texture),@"width":@(texture.width),@"height":@(texture.height),@"depth":@(texture.depth),
        @"format":@(texture.pixelFormat),@"type":@(texture.textureType),@"mips":@(texture.mipmapLevelCount),
        @"samples":@(texture.sampleCount),@"storage_mode":@(texture.storageMode),
        @"capture_gap":@"texture content at draw time requires GPU snapshot"};
}
static id renderEncoder(id command,SEL cmd,MTLRenderPassDescriptor *descriptor) {
    id encoder=((id(*)(id,SEL,id))encoderOriginal)(command,cmd,descriptor);
    if(encoder){objc_setAssociatedObject(encoder,&encoderStateKey,nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        NSMutableArray *attachments=[NSMutableArray array];
        for(unsigned i=0;i<8;i++){MTLRenderPassColorAttachmentDescriptor *a=descriptor.colorAttachments[i];if(!a.texture)continue;
            [attachments addObject:@{@"index":@(i),@"texture":textureInfo(a.texture),@"load":@(a.loadAction),@"store":@(a.storeAction),
                @"level":@(a.level),@"slice":@(a.slice),@"clear":@[@(a.clearColor.red),@(a.clearColor.green),@(a.clearColor.blue),@(a.clearColor.alpha)]}];}
        encoderState(encoder)[@"attachments"]=attachments;
        encoderState(encoder)[@"render_target_size"]=@[@(descriptor.renderTargetWidth),@(descriptor.renderTargetHeight)];
        encoderState(encoder)[@"tile_size"]=@[@(descriptor.tileWidth),@(descriptor.tileHeight)];
        encoderState(encoder)[@"command"]=[NSValue valueWithNonretainedObject:command];
        encoderState(encoder)[@"encoder_id"]=@(encoderSequence++);
        encoderState(encoder)[@"draw_ids"]=[NSMutableArray array];
    }return encoder;
}
static void bindPipeline(id encoder,SEL cmd,id pipeline) {
    encoderState(encoder)[@"pipeline"]=objc_getAssociatedObject(pipeline,&pipelineRecordKey)?:@{};
    encoderState(encoder)[@"tile_pipeline"]=objc_getAssociatedObject(pipeline,&computeRecordKey)?:@{};
    ((void(*)(id,SEL,id))bindPipelineOriginal)(encoder,cmd,pipeline);
}
static void viewport(id e,SEL c,MTLViewport v){encoderState(e)[@"viewport"]=@[@(v.originX),@(v.originY),@(v.width),@(v.height),@(v.znear),@(v.zfar)];((void(*)(id,SEL,MTLViewport))viewportOriginal)(e,c,v);}
static void scissor(id e,SEL c,MTLScissorRect r){encoderState(e)[@"scissor"]=@[@(r.x),@(r.y),@(r.width),@(r.height)];((void(*)(id,SEL,MTLScissorRect))scissorOriginal)(e,c,r);}
static void cull(id e,SEL c,MTLCullMode mode){encoderState(e)[@"cull"]=@(mode);((void(*)(id,SEL,MTLCullMode))cullOriginal)(e,c,mode);}
static void winding(id e,SEL c,MTLWinding mode){encoderState(e)[@"winding"]=@(mode);((void(*)(id,SEL,MTLWinding))windingOriginal)(e,c,mode);}
static void blendColor(id e,SEL c,float r,float g,float b,float a){encoderState(e)[@"blend_color"]=@[@(r),@(g),@(b),@(a)];((void(*)(id,SEL,float,float,float,float))blendColorOriginal)(e,c,r,g,b,a);}
static void setBuffer(id encoder,unsigned stage,id buffer,NSUInteger offset,NSUInteger index) {
    NSMutableDictionary *bindings=encoderState(encoder)[@"buffers"][stage];
    NSString *key=[NSString stringWithFormat:@"%lu",index];
    bindings[key]=buffer?@{@"buffer":buffer,@"offset":@(offset)}:@{@"unbound":@YES};
}
#define BUFFER_HOOK(NAME,STAGE) \
static void NAME(id e,SEL c,id b,NSUInteger o,NSUInteger i){setBuffer(e,STAGE,b,o,i);((void(*)(id,SEL,id,NSUInteger,NSUInteger))bufferOriginal[STAGE])(e,c,b,o,i);}
BUFFER_HOOK(vertexBuffer,0)
BUFFER_HOOK(fragmentBuffer,1)
#define BUFFERS_HOOK(NAME,STAGE) \
static void NAME(id e,SEL c,const id *buffers,const NSUInteger *offsets,NSRange range){for(NSUInteger i=0;i<range.length;i++)setBuffer(e,STAGE,buffers[i],offsets[i],range.location+i);((void(*)(id,SEL,const id *,const NSUInteger *,NSRange))buffersOriginal[STAGE])(e,c,buffers,offsets,range);}
BUFFERS_HOOK(vertexBuffers,0)
BUFFERS_HOOK(fragmentBuffers,1)
#define OFFSET_HOOK(NAME,STAGE) \
static void NAME(id e,SEL c,NSUInteger offset,NSUInteger index){NSMutableDictionary *bindings=encoderState(e)[@"buffers"][STAGE];NSString *key=[NSString stringWithFormat:@"%lu",index];NSMutableDictionary *binding=[bindings[key] mutableCopy];if(binding){binding[@"offset"]=@(offset);bindings[key]=binding;[binding release];}else bindings[key]=@{@"capture_gap":@"offset update without observed binding"};((void(*)(id,SEL,NSUInteger,NSUInteger))offsetOriginal[STAGE])(e,c,offset,index);}
OFFSET_HOOK(vertexOffset,0)
OFFSET_HOOK(fragmentOffset,1)
#define BYTES_HOOK(NAME,STAGE) \
static void NAME(id e,SEL c,const void *bytes,NSUInteger length,NSUInteger index){NSMutableDictionary *bindings=encoderState(e)[@"buffers"][STAGE];bindings[[NSString stringWithFormat:@"%lu",index]]=@{@"bytes":[NSData dataWithBytes:bytes length:length],@"offset":@0};((void(*)(id,SEL,const void *,NSUInteger,NSUInteger))bytesOriginal[STAGE])(e,c,bytes,length,index);}
BYTES_HOOK(vertexBytes,0)
BYTES_HOOK(fragmentBytes,1)
#define TEXTURE_HOOK(NAME,STAGE) \
static void NAME(id e,SEL c,id texture,NSUInteger index){NSMutableDictionary *bindings=encoderState(e)[@"textures"][STAGE];bindings[[NSString stringWithFormat:@"%lu",index]]=textureInfo(texture);((void(*)(id,SEL,id,NSUInteger))textureOriginal[STAGE])(e,c,texture,index);}
TEXTURE_HOOK(vertexTexture,0)
TEXTURE_HOOK(fragmentTexture,1)
#include "capture_resources.h"
#include "capture_snapshots.h"
static NSDictionary *snapshotBinding(NSDictionary *binding,NSUInteger draw,NSString *stage,NSString *slot) {
    if(binding[@"unbound"] || binding[@"capture_gap"])return binding;
    NSData *bytes=binding[@"bytes"];NSUInteger offset=[binding[@"offset"] unsignedIntegerValue];
    NSString *origin=@"inline bytes";NSNumber *identity=nil;
    if(!bytes){id<MTLBuffer> buffer=binding[@"buffer"];identity=bufferIdentity(buffer);origin=@"CPU-visible buffer at encoding time";
        if(buffer.storageMode==MTLStorageModePrivate || !buffer.contents)return @{@"capture_gap":@"buffer not CPU visible",@"buffer_id":identity,@"length":@(buffer.length),@"offset":@(offset)};
        if(offset>buffer.length)return @{@"capture_gap":@"buffer offset beyond length",@"buffer_id":identity};
        bytes=[NSData dataWithBytes:(const char *)buffer.contents+offset length:buffer.length-offset];
    }
    NSString *file=[NSString stringWithFormat:@"draw-%04lu-%@-%@.bin",draw,stage,slot];
    if(![bytes writeToFile:[drawOutput stringByAppendingPathComponent:file] atomically:YES])[NSException raise:@"capture" format:@"buffer snapshot write failed"];
    NSMutableDictionary *record=[NSMutableDictionary dictionaryWithDictionary:@{@"file":file,@"bytes":@(bytes.length),@"original_offset":@(offset),@"origin":origin}];
    if(identity)record[@"buffer_id"]=identity;return record;
}
static void recordDraw(id encoder,NSDictionary *arguments,id indexBuffer,NSUInteger indexOffset) {
    NSMutableDictionary *state=encoderState(encoder);
    @synchronized(capturedDraws){NSUInteger index=capturedDraws.count;
        NSMutableArray *buffers=[NSMutableArray array],*textures=[NSMutableArray array];
        for(unsigned stage=0;stage<2;stage++){
            NSMutableDictionary *copy=[NSMutableDictionary dictionary];NSDictionary *bindings=state[@"buffers"][stage];
            for(NSString *slot in bindings)copy[slot]=snapshotBinding(bindings[slot],index,stage?@"fragment":@"vertex",slot);
            [buffers addObject:copy];[textures addObject:[[state[@"textures"][stage] copy] autorelease]];
        }
        NSDictionary *pipeline=state[@"pipeline"];
        NSMutableDictionary *record=[@{@"id":@(index),@"encoder_id":state[@"encoder_id"],@"scene":scene?:@"setup",@"arguments":arguments,
            @"buffers":buffers,@"textures":textures,@"samplers":@[[[state[@"samplers"][0] copy] autorelease],[[state[@"samplers"][1] copy] autorelease]],@"attachments":state[@"attachments"]?:@[],
            @"pipeline_id":pipeline[@"id"]?:[NSNull null],@"replay_complete":@NO,
            @"capture_gaps":@[@"multi-viewport/scissor entry points and GPU-produced inputs not yet captured"]} mutableCopy];
        for(NSString *key in @[@"viewport",@"scissor",@"cull",@"winding",@"blend_color",@"depth_stencil",@"depth_clip",@"depth_bias",@"stencil_reference",@"render_target_size"])if(state[key])record[key]=state[key];
        if(indexBuffer)record[@"index_buffer"]=snapshotBinding(@{@"buffer":indexBuffer,@"offset":@(indexOffset)},index,@"index",@"0");
        [state[@"draw_ids"] addObject:@(index)];
        [capturedDraws addObject:record];[record release];
    }
}
static NSDictionary *drawArgs(MTLPrimitiveType type,NSUInteger start,NSUInteger count,NSUInteger instances,NSUInteger base) {
    return @{@"primitive":@(type),@"vertex_start":@(start),@"count":@(count),@"instances":@(instances),@"base_instance":@(base)};
}
static void draw(id e,SEL c,MTLPrimitiveType t,NSUInteger s,NSUInteger n){if(!drawDepth++)recordDraw(e,drawArgs(t,s,n,1,0),nil,0);((void(*)(id,SEL,MTLPrimitiveType,NSUInteger,NSUInteger))drawOriginal[0])(e,c,t,s,n);drawDepth--;}
static void drawInstances(id e,SEL c,MTLPrimitiveType t,NSUInteger s,NSUInteger n,NSUInteger instances){if(!drawDepth++)recordDraw(e,drawArgs(t,s,n,instances,0),nil,0);((void(*)(id,SEL,MTLPrimitiveType,NSUInteger,NSUInteger,NSUInteger))drawOriginal[1])(e,c,t,s,n,instances);drawDepth--;}
static void drawBase(id e,SEL c,MTLPrimitiveType t,NSUInteger s,NSUInteger n,NSUInteger instances,NSUInteger base){if(!drawDepth++)recordDraw(e,drawArgs(t,s,n,instances,base),nil,0);((void(*)(id,SEL,MTLPrimitiveType,NSUInteger,NSUInteger,NSUInteger,NSUInteger))drawOriginal[2])(e,c,t,s,n,instances,base);drawDepth--;}
static NSDictionary *indexedArgs(MTLPrimitiveType t,NSUInteger count,MTLIndexType type,NSUInteger instances,NSInteger vertex,NSUInteger base){NSMutableDictionary *args=[[drawArgs(t,0,count,instances,base) mutableCopy] autorelease];args[@"indexed"]=@YES;args[@"index_type"]=@(type);args[@"base_vertex"]=@(vertex);return args;}
static void indexed(id e,SEL c,MTLPrimitiveType t,NSUInteger n,MTLIndexType type,id buffer,NSUInteger off){if(!drawDepth++)recordDraw(e,indexedArgs(t,n,type,1,0,0),buffer,off);((void(*)(id,SEL,MTLPrimitiveType,NSUInteger,MTLIndexType,id,NSUInteger))indexedOriginal[0])(e,c,t,n,type,buffer,off);drawDepth--;}
static void indexedInstances(id e,SEL c,MTLPrimitiveType t,NSUInteger n,MTLIndexType type,id buffer,NSUInteger off,NSUInteger instances){if(!drawDepth++)recordDraw(e,indexedArgs(t,n,type,instances,0,0),buffer,off);((void(*)(id,SEL,MTLPrimitiveType,NSUInteger,MTLIndexType,id,NSUInteger,NSUInteger))indexedOriginal[1])(e,c,t,n,type,buffer,off,instances);drawDepth--;}
static void indexedBase(id e,SEL c,MTLPrimitiveType t,NSUInteger n,MTLIndexType type,id buffer,NSUInteger off,NSUInteger instances,NSInteger vertex,NSUInteger base){if(!drawDepth++)recordDraw(e,indexedArgs(t,n,type,instances,vertex,base),buffer,off);((void(*)(id,SEL,MTLPrimitiveType,NSUInteger,MTLIndexType,id,NSUInteger,NSUInteger,NSInteger,NSUInteger))indexedOriginal[2])(e,c,t,n,type,buffer,off,instances,vertex,base);drawDepth--;}
static void installDrawCapture(id<MTLCommandQueue> queue,id<MTLTexture> target,NSString *out) {
    capturedDraws=[NSMutableArray new];drawOutput=[out copy];
    id<MTLCommandBuffer> command=[queue commandBuffer];MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];pass.colorAttachments[0].texture=target;
    id<MTLRenderCommandEncoder> probe=[command renderCommandEncoderWithDescriptor:pass];Class cls=object_getClass(probe);[probe endEncoding];
    installResourceCapture(queue.device,cls);
    textureSnapshots=[NSMutableArray new];snapshotTransfers=[NSMutableArray new];
    endRenderOriginal=hook(cls,@selector(endEncoding),(IMP)endRender);
    encoderOriginal=hook(object_getClass(command),@selector(renderCommandEncoderWithDescriptor:),(IMP)renderEncoder);
    viewportOriginal=hook(cls,@selector(setViewport:),(IMP)viewport);scissorOriginal=hook(cls,@selector(setScissorRect:),(IMP)scissor);
    cullOriginal=hook(cls,@selector(setCullMode:),(IMP)cull);windingOriginal=hook(cls,@selector(setFrontFacingWinding:),(IMP)winding);
    blendColorOriginal=hook(cls,@selector(setBlendColorRed:green:blue:alpha:),(IMP)blendColor);
    bindPipelineOriginal=hook(cls,@selector(setRenderPipelineState:),(IMP)bindPipeline);
    bufferOriginal[0]=hook(cls,@selector(setVertexBuffer:offset:atIndex:),(IMP)vertexBuffer);bufferOriginal[1]=hook(cls,@selector(setFragmentBuffer:offset:atIndex:),(IMP)fragmentBuffer);
    buffersOriginal[0]=hook(cls,@selector(setVertexBuffers:offsets:withRange:),(IMP)vertexBuffers);buffersOriginal[1]=hook(cls,@selector(setFragmentBuffers:offsets:withRange:),(IMP)fragmentBuffers);
    offsetOriginal[0]=hook(cls,@selector(setVertexBufferOffset:atIndex:),(IMP)vertexOffset);offsetOriginal[1]=hook(cls,@selector(setFragmentBufferOffset:atIndex:),(IMP)fragmentOffset);
    bytesOriginal[0]=hook(cls,@selector(setVertexBytes:length:atIndex:),(IMP)vertexBytes);bytesOriginal[1]=hook(cls,@selector(setFragmentBytes:length:atIndex:),(IMP)fragmentBytes);
    textureOriginal[0]=hook(cls,@selector(setVertexTexture:atIndex:),(IMP)vertexTexture);textureOriginal[1]=hook(cls,@selector(setFragmentTexture:atIndex:),(IMP)fragmentTexture);
    drawOriginal[0]=hook(cls,@selector(drawPrimitives:vertexStart:vertexCount:),(IMP)draw);drawOriginal[1]=hook(cls,@selector(drawPrimitives:vertexStart:vertexCount:instanceCount:),(IMP)drawInstances);
    drawOriginal[2]=hook(cls,@selector(drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:),(IMP)drawBase);
    indexedOriginal[0]=hook(cls,@selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:),(IMP)indexed);
    indexedOriginal[1]=hook(cls,@selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:),(IMP)indexedInstances);
    indexedOriginal[2]=hook(cls,@selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:),(IMP)indexedBase);
}
