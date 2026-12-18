// Immutable resource descriptors and stable process-local texture identities.
static char textureIdentityKey,bufferIdentityKey,samplerDescriptorKey,depthDescriptorKey;
static NSMutableArray *textureRecords,*bufferRecords;
static NSMutableDictionary *textureObjects,*bufferObjects;
static IMP samplerCreateOriginal,depthCreateOriginal;
static IMP samplerOriginal[2],samplersOriginal[2],samplerLODOriginal[2],samplersLODOriginal[2],texturesOriginal[2];
static IMP depthBindOriginal,depthClipOriginal,depthBiasOriginal,stencilOriginal,stencilSeparateOriginal;
static NSNumber *bufferIdentity(id<MTLBuffer> buffer) {
    if(!buffer)return nil;
    @synchronized(bufferRecords){
        NSNumber *identity=objc_getAssociatedObject(buffer,&bufferIdentityKey);
        if(identity)return identity;
        identity=@(bufferRecords.count);bufferObjects[identity]=buffer;
        objc_setAssociatedObject(buffer,&bufferIdentityKey,identity,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        [bufferRecords addObject:@{@"id":identity,@"length":@(buffer.length),@"storage_mode":@(buffer.storageMode),@"heap_backed":@(buffer.heap!=nil)}];
        return identity;
    }
}
static NSNumber *textureIdentity(id<MTLTexture> texture) {
    if(!texture)return nil;
    @synchronized(textureRecords) {
        NSNumber *identity=objc_getAssociatedObject(texture,&textureIdentityKey);
        if(identity)return identity;
        identity=@(textureRecords.count);
        textureObjects[identity]=texture;
        objc_setAssociatedObject(texture,&textureIdentityKey,identity,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        NSMutableDictionary *record=[@{@"id":identity,@"width":@(texture.width),@"height":@(texture.height),@"depth":@(texture.depth),
            @"format":@(texture.pixelFormat),@"type":@(texture.textureType),@"mips":@(texture.mipmapLevelCount),
            @"array_length":@(texture.arrayLength),@"samples":@(texture.sampleCount),@"storage_mode":@(texture.storageMode),
            @"usage":@(texture.usage),@"heap_backed":@(texture.heap!=nil),@"capture_gap":@"texture contents require ordered GPU snapshot"} mutableCopy];
        [textureRecords addObject:record];
        if(texture.parentTexture){record[@"parent_id"]=textureIdentity(texture.parentTexture);record[@"parent_level"]=@(texture.parentRelativeLevel);record[@"parent_slice"]=@(texture.parentRelativeSlice);}
        if(texture.buffer){
            record[@"buffer_id"]=bufferIdentity(texture.buffer);record[@"buffer_offset"]=@(texture.bufferOffset);
            record[@"buffer_bytes_per_row"]=@(texture.bufferBytesPerRow);
            if(texture.buffer.heap)record[@"buffer_backing_gap"]=@"heap-backed buffer alias scope unresolved";
        }
        [record release];return identity;
    }
}
static id samplerCreate(id device,SEL selector,MTLSamplerDescriptor *d) {
    NSDictionary *record=@{@"min_filter":@(d.minFilter),@"mag_filter":@(d.magFilter),@"mip_filter":@(d.mipFilter),
        @"s_address":@(d.sAddressMode),@"t_address":@(d.tAddressMode),@"r_address":@(d.rAddressMode),
        @"normalized":@(d.normalizedCoordinates),@"lod_min":@(d.lodMinClamp),@"lod_max":@(d.lodMaxClamp),
        @"anisotropy":@(d.maxAnisotropy),@"compare":@(d.compareFunction),@"border":@(d.borderColor),
        @"lod_average":@(d.lodAverage),@"argument_buffers":@(d.supportArgumentBuffers)};
    id result=((id(*)(id,SEL,id))samplerCreateOriginal)(device,selector,d);
    if(result)objc_setAssociatedObject(result,&samplerDescriptorKey,record,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return result;
}
static NSDictionary *stencilDescriptor(MTLStencilDescriptor *d) {
    if(!d)return @{@"absent":@YES};
    return @{@"compare":@(d.stencilCompareFunction),@"failure":@(d.stencilFailureOperation),
        @"depth_failure":@(d.depthFailureOperation),@"pass":@(d.depthStencilPassOperation),@"read_mask":@(d.readMask),@"write_mask":@(d.writeMask)};
}
static id depthCreate(id device,SEL selector,MTLDepthStencilDescriptor *d) {
    NSDictionary *record=@{@"depth_compare":@(d.depthCompareFunction),@"depth_write":@(d.depthWriteEnabled),
        @"front":stencilDescriptor(d.frontFaceStencil),@"back":stencilDescriptor(d.backFaceStencil)};
    id result=((id(*)(id,SEL,id))depthCreateOriginal)(device,selector,d);
    if(result)objc_setAssociatedObject(result,&depthDescriptorKey,record,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return result;
}
// #256: a driver may implement one sampler setter through another (the BigSurf plugin's LOD setters call
// setVertexSamplerState:atIndex:, NVMTLObjects.m:3740-3767); only the outermost hooked call records, so the inner call
// does not overwrite the bound LOD clamps the application set.
static _Thread_local unsigned samplerHookDepth;
#define SAMPLER_FORWARD(CALL) do{samplerHookDepth++;CALL;samplerHookDepth--;}while(0)
static void setSampler(id encoder,unsigned stage,id sampler,NSUInteger index,NSNumber *min,NSNumber *max) {
    if(samplerHookDepth)return;
    NSMutableDictionary *record=[[(sampler?(objc_getAssociatedObject(sampler,&samplerDescriptorKey)?:@{@"capture_gap":@"sampler creation not observed"}):@{@"unbound":@YES}) mutableCopy] autorelease];
    if(min){record[@"bound_lod_min"]=min;record[@"bound_lod_max"]=max;}
    encoderState(encoder)[@"samplers"][stage][[NSString stringWithFormat:@"%lu",index]]=record;
}
#define SAMPLER_HOOK(NAME,STAGE) \
static void NAME(id e,SEL c,id s,NSUInteger i){setSampler(e,STAGE,s,i,nil,nil);SAMPLER_FORWARD(((void(*)(id,SEL,id,NSUInteger))samplerOriginal[STAGE])(e,c,s,i));}
SAMPLER_HOOK(vertexSampler,0)
SAMPLER_HOOK(fragmentSampler,1)
#define SAMPLERS_HOOK(NAME,STAGE) \
static void NAME(id e,SEL c,const id *s,NSRange r){for(NSUInteger i=0;i<r.length;i++)setSampler(e,STAGE,s[i],r.location+i,nil,nil);SAMPLER_FORWARD(((void(*)(id,SEL,const id *,NSRange))samplersOriginal[STAGE])(e,c,s,r));}
SAMPLERS_HOOK(vertexSamplers,0)
SAMPLERS_HOOK(fragmentSamplers,1)
#define SAMPLER_LOD_HOOK(NAME,STAGE) \
static void NAME(id e,SEL c,id s,float min,float max,NSUInteger i){setSampler(e,STAGE,s,i,@(min),@(max));SAMPLER_FORWARD(((void(*)(id,SEL,id,float,float,NSUInteger))samplerLODOriginal[STAGE])(e,c,s,min,max,i));}
SAMPLER_LOD_HOOK(vertexSamplerLOD,0)
SAMPLER_LOD_HOOK(fragmentSamplerLOD,1)
#define SAMPLERS_LOD_HOOK(NAME,STAGE) \
static void NAME(id e,SEL c,const id *s,const float *min,const float *max,NSRange r){for(NSUInteger i=0;i<r.length;i++)setSampler(e,STAGE,s[i],r.location+i,@(min[i]),@(max[i]));SAMPLER_FORWARD(((void(*)(id,SEL,const id *,const float *,const float *,NSRange))samplersLODOriginal[STAGE])(e,c,s,min,max,r));}
SAMPLERS_LOD_HOOK(vertexSamplersLOD,0)
SAMPLERS_LOD_HOOK(fragmentSamplersLOD,1)
#define TEXTURES_HOOK(NAME,STAGE) \
static void NAME(id e,SEL c,const id *t,NSRange r){for(NSUInteger i=0;i<r.length;i++)encoderState(e)[@"textures"][STAGE][[NSString stringWithFormat:@"%lu",r.location+i]]=textureInfo(t[i]);((void(*)(id,SEL,const id *,NSRange))texturesOriginal[STAGE])(e,c,t,r);}
TEXTURES_HOOK(vertexTextures,0)
TEXTURES_HOOK(fragmentTextures,1)
static void depthBind(id e,SEL c,id state){encoderState(e)[@"depth_stencil"]=state?(objc_getAssociatedObject(state,&depthDescriptorKey)?:@{@"capture_gap":@"depth creation not observed"}):@{@"unbound":@YES};((void(*)(id,SEL,id))depthBindOriginal)(e,c,state);}
static void depthClip(id e,SEL c,MTLDepthClipMode mode){encoderState(e)[@"depth_clip"]=@(mode);((void(*)(id,SEL,MTLDepthClipMode))depthClipOriginal)(e,c,mode);}
static void depthBias(id e,SEL c,float bias,float slope,float clamp){encoderState(e)[@"depth_bias"]=@[@(bias),@(slope),@(clamp)];((void(*)(id,SEL,float,float,float))depthBiasOriginal)(e,c,bias,slope,clamp);}
static void stencil(id e,SEL c,uint32_t value){encoderState(e)[@"stencil_reference"]=@[@(value),@(value)];((void(*)(id,SEL,uint32_t))stencilOriginal)(e,c,value);}
static void stencilSeparate(id e,SEL c,uint32_t front,uint32_t back){encoderState(e)[@"stencil_reference"]=@[@(front),@(back)];((void(*)(id,SEL,uint32_t,uint32_t))stencilSeparateOriginal)(e,c,front,back);}
static void installResourceCapture(id<MTLDevice> device,Class cls) {
    textureRecords=[NSMutableArray new];textureObjects=[NSMutableDictionary new];
    bufferRecords=[NSMutableArray new];bufferObjects=[NSMutableDictionary new];
    samplerCreateOriginal=hook(object_getClass(device),@selector(newSamplerStateWithDescriptor:),(IMP)samplerCreate);
    depthCreateOriginal=hook(object_getClass(device),@selector(newDepthStencilStateWithDescriptor:),(IMP)depthCreate);
    samplerOriginal[0]=hook(cls,@selector(setVertexSamplerState:atIndex:),(IMP)vertexSampler);samplerOriginal[1]=hook(cls,@selector(setFragmentSamplerState:atIndex:),(IMP)fragmentSampler);
    samplersOriginal[0]=hook(cls,@selector(setVertexSamplerStates:withRange:),(IMP)vertexSamplers);samplersOriginal[1]=hook(cls,@selector(setFragmentSamplerStates:withRange:),(IMP)fragmentSamplers);
    samplerLODOriginal[0]=hook(cls,@selector(setVertexSamplerState:lodMinClamp:lodMaxClamp:atIndex:),(IMP)vertexSamplerLOD);samplerLODOriginal[1]=hook(cls,@selector(setFragmentSamplerState:lodMinClamp:lodMaxClamp:atIndex:),(IMP)fragmentSamplerLOD);
    samplersLODOriginal[0]=hook(cls,@selector(setVertexSamplerStates:lodMinClamps:lodMaxClamps:withRange:),(IMP)vertexSamplersLOD);samplersLODOriginal[1]=hook(cls,@selector(setFragmentSamplerStates:lodMinClamps:lodMaxClamps:withRange:),(IMP)fragmentSamplersLOD);
    texturesOriginal[0]=hook(cls,@selector(setVertexTextures:withRange:),(IMP)vertexTextures);texturesOriginal[1]=hook(cls,@selector(setFragmentTextures:withRange:),(IMP)fragmentTextures);
    depthBindOriginal=hook(cls,@selector(setDepthStencilState:),(IMP)depthBind);depthClipOriginal=hook(cls,@selector(setDepthClipMode:),(IMP)depthClip);
    depthBiasOriginal=hook(cls,@selector(setDepthBias:slopeScale:clamp:),(IMP)depthBias);stencilOriginal=hook(cls,@selector(setStencilReferenceValue:),(IMP)stencil);
    stencilSeparateOriginal=hook(cls,@selector(setStencilFrontReferenceValue:backReferenceValue:),(IMP)stencilSeparate);
}

static NSDictionary *probeResourceCapture(id<MTLCommandQueue> queue,id<MTLTexture> target) {
    id<MTLDevice> device=queue.device;
    MTLSamplerDescriptor *sd=[MTLSamplerDescriptor new];sd.minFilter=MTLSamplerMinMagFilterLinear;sd.lodMinClamp=2;sd.lodMaxClamp=7;
    id<MTLSamplerState> sampler=[device newSamplerStateWithDescriptor:sd];sd.lodMinClamp=0;[sd release];
    MTLDepthStencilDescriptor *dd=[MTLDepthStencilDescriptor new];dd.depthCompareFunction=MTLCompareFunctionGreater;dd.depthWriteEnabled=YES;
    id<MTLDepthStencilState> depth=[device newDepthStencilStateWithDescriptor:dd];[dd release];
    id<MTLCommandBuffer> command=[queue commandBuffer];MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];pass.colorAttachments[0].texture=target;
    id<MTLRenderCommandEncoder> e=[command renderCommandEncoderWithDescriptor:pass];
    id<MTLSamplerState> samplers[]={sampler,nil};float min[]={3,0},max[]={6,1};id<MTLTexture> textures[]={target,nil};
    [e setVertexSamplerState:sampler atIndex:0];[e setFragmentSamplerState:sampler atIndex:0];
    [e setVertexSamplerStates:samplers withRange:NSMakeRange(1,2)];[e setFragmentSamplerStates:samplers withRange:NSMakeRange(1,2)];
    [e setVertexSamplerState:sampler lodMinClamp:4 lodMaxClamp:5 atIndex:3];[e setFragmentSamplerState:sampler lodMinClamp:4 lodMaxClamp:5 atIndex:3];
    [e setVertexSamplerStates:samplers lodMinClamps:min lodMaxClamps:max withRange:NSMakeRange(4,2)];[e setFragmentSamplerStates:samplers lodMinClamps:min lodMaxClamps:max withRange:NSMakeRange(4,2)];
    [e setVertexTextures:textures withRange:NSMakeRange(1,2)];[e setFragmentTextures:textures withRange:NSMakeRange(1,2)];
    [e setDepthStencilState:depth];[e setDepthClipMode:MTLDepthClipModeClamp];[e setDepthBias:1 slopeScale:2 clamp:3];
    [e setStencilReferenceValue:5];[e setStencilFrontReferenceValue:6 backReferenceValue:7];
    NSDictionary *state=encoderState(e);BOOL ok=YES;
    for(unsigned i=0;i<2;i++) {NSDictionary *v=state[@"samplers"][i];
        ok=ok && [v[@"0"][@"lod_min"] intValue]==2 && [v[@"1"][@"min_filter"] intValue]==MTLSamplerMinMagFilterLinear && [v[@"2"][@"unbound"] boolValue];
        ok=ok && [v[@"3"][@"bound_lod_min"] intValue]==4 && [v[@"4"][@"bound_lod_max"] intValue]==6 && [v[@"5"][@"unbound"] boolValue];
        ok=ok && [state[@"textures"][i][@"1"][@"resource_id"] isEqual:textureIdentity(target)] && [state[@"textures"][i][@"2"][@"unbound"] boolValue];
    }
    ok=ok && [state[@"depth_stencil"][@"depth_write"] boolValue] && [state[@"depth_stencil"][@"depth_compare"] intValue]==MTLCompareFunctionGreater;
    ok=ok && [state[@"depth_clip"] intValue]==MTLDepthClipModeClamp && [state[@"depth_bias"] isEqual:@[@1,@2,@3]] && [state[@"stencil_reference"] isEqual:@[@6,@7]];
    [e setDepthStencilState:nil];ok=ok && [encoderState(e)[@"depth_stencil"][@"unbound"] boolValue];[e endEncoding];
    e=[command renderCommandEncoderWithDescriptor:pass];ok=ok && [encoderState(e)[@"samplers"][0] count]==0 && !encoderState(e)[@"depth_stencil"];[e endEncoding];
    [sampler release];[depth release];
    if(!ok)[NSException raise:@"capture" format:@"resource hook probe mismatch"];
    return @{@"pass":@YES,@"coverage":@"sampler descriptors survive mutation; single/range/LOD bindings; texture range identity/unbind; depth/stencil state; encoder reset"};
}
