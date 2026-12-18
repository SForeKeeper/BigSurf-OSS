// Process-local compute and tile pipeline observations. Pipeline creation records
// the function, typed specialization and descriptor state; dispatches record their
// pipeline, encoder order, grid and bound buffers/bytes/textures/samplers/memory.
// Texture contents at dispatch time are not captured and remain replay gaps.
static NSMutableArray *computePipelines,*computeDispatches,*uncapturedPipelineCalls;
static char computeEncoderKey;
static NSMutableDictionary *uncapturedOriginal;
static IMP computeDescriptorOriginal,computeDescriptorReflectionOriginal,computeFunctionOriginal,computeFunctionReflectionOriginal;
static IMP tileOriginal,tileReflectionOriginal,tileDispatchOriginal;
static IMP computeBindOriginal,computeGroupsOriginal,computeThreadsOriginal,computeIndirectOriginal,computeThreadsIndirectOriginal;
static NSMutableDictionary *bindingOriginal;
static NSUInteger computeEncoderSequence;

static NSArray *sizeArray(MTLSize size){return @[@(size.width),@(size.height),@(size.depth)];}
static NSMutableDictionary *kernelRecord(NSString *kind,id<MTLFunction> function,NSString *label,NSDictionary *details) {
    NSMutableDictionary *record=[@{@"scene":scene?:@"setup",@"kind":kind,@"label":label?:@"",@"function":functionRecord(function),
        @"details":details} mutableCopy];
    @synchronized(computePipelines){record[@"id"]=@(computePipelines.count);[computePipelines addObject:record];}
    return [record autorelease];
}
static NSDictionary *computeDetails(MTLComputePipelineDescriptor *d) {
    return @{@"threadgroup_size_is_multiple_of_execution_width":@(d.threadGroupSizeIsMultipleOfThreadExecutionWidth),
             @"max_total_threads_per_threadgroup":@(d.maxTotalThreadsPerThreadgroup),@"stage_input_descriptor":@(d.stageInputDescriptor!=nil)};
}
static NSDictionary *tileDetails(MTLTileRenderPipelineDescriptor *d) {
    NSMutableArray *attachments=[NSMutableArray array];
    for(NSUInteger i=0;i<8;i++){MTLPixelFormat format=d.colorAttachments[i].pixelFormat;if(format!=MTLPixelFormatInvalid)[attachments addObject:@{@"index":@(i),@"format":@(format)}];}
    return @{@"attachments":attachments,@"samples":@(d.rasterSampleCount),@"threadgroup_size_matches_tile_size":@(d.threadgroupSizeMatchesTileSize),
             @"max_total_threads_per_threadgroup":@(d.maxTotalThreadsPerThreadgroup)};
}
static void finishKernel(NSMutableDictionary *record,id result,NSArray *bindings,NSError **error) {
    @synchronized(computePipelines){record[@"created"]=@(result!=nil);record[@"binding_reflection_observed"]=@(bindings!=nil);
        if(bindings)record[@"bindings"]=bindingRecords(bindings);
        if(!result)record[@"error"]=(error && *error)?(*error).description:@"pipeline failed";}
    if(result)objc_setAssociatedObject(result,&computeRecordKey,record,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
typedef id (*ReflectFn)(id,SEL,id,MTLPipelineOption,id *,NSError **);
static id computeKernel(id device,SEL selector,IMP original,id argument,BOOL descriptor,MTLPipelineOption options,id *reflection,NSError **error) {
    atomic_fetch_add(&creationCalls,1);dispatch_group_enter(pending);
    id<MTLFunction> function=descriptor?((MTLComputePipelineDescriptor *)argument).computeFunction:argument;
    NSMutableDictionary *record=kernelRecord(@"compute",function,descriptor?((MTLComputePipelineDescriptor *)argument).label:nil,
        descriptor?computeDetails(argument):@{@"function_only":@YES});
    MTLComputePipelineReflection *observed=nil;
    pipelineHookDepth++;
    id result=((ReflectFn)original)(device,selector,argument,options|MTLPipelineOptionBindingInfo,&observed,error);
    pipelineHookDepth--;
    if(reflection)*reflection=observed;
    finishKernel(record,result,observed.bindings,error);
    dispatch_group_leave(pending);return result;
}
static id computeDescriptor(id d,SEL c,id a,NSError **e){if(pipelineHookDepth)return ((id(*)(id,SEL,id,NSError **))computeDescriptorOriginal)(d,c,a,e);return computeKernel(d,@selector(newComputePipelineStateWithDescriptor:options:reflection:error:),computeDescriptorReflectionOriginal,a,YES,0,NULL,e);}
static id computeDescriptorReflection(id d,SEL c,id a,MTLPipelineOption o,id *r,NSError **e){if(pipelineHookDepth)return ((ReflectFn)computeDescriptorReflectionOriginal)(d,c,a,o,r,e);return computeKernel(d,c,computeDescriptorReflectionOriginal,a,YES,o,r,e);}
static id computeFunction(id d,SEL c,id a,NSError **e){if(pipelineHookDepth)return ((id(*)(id,SEL,id,NSError **))computeFunctionOriginal)(d,c,a,e);return computeKernel(d,@selector(newComputePipelineStateWithFunction:options:reflection:error:),computeFunctionReflectionOriginal,a,NO,0,NULL,e);}
static id computeFunctionReflection(id d,SEL c,id a,MTLPipelineOption o,id *r,NSError **e){if(pipelineHookDepth)return ((ReflectFn)computeFunctionReflectionOriginal)(d,c,a,o,r,e);return computeKernel(d,c,computeFunctionReflectionOriginal,a,NO,o,r,e);}
static id tileKernel(id device,SEL selector,MTLTileRenderPipelineDescriptor *descriptor,MTLPipelineOption options,id *reflection,NSError **error) {
    atomic_fetch_add(&creationCalls,1);dispatch_group_enter(pending);
    NSMutableDictionary *record=kernelRecord(@"tile",descriptor.tileFunction,descriptor.label,tileDetails(descriptor));
    MTLRenderPipelineReflection *observed=nil;
    id result=((ReflectFn)tileReflectionOriginal)(device,selector,descriptor,options|MTLPipelineOptionBindingInfo,&observed,error);
    if(reflection)*reflection=observed;
    finishKernel(record,result,observed.tileBindings,error);
    dispatch_group_leave(pending);return result;
}
static id tile(id d,SEL c,id a,NSError **e){return tileKernel(d,@selector(newRenderPipelineStateWithTileDescriptor:options:reflection:error:),a,0,NULL,e);}
static id tileReflection(id d,SEL c,id a,MTLPipelineOption o,id *r,NSError **e){return tileKernel(d,c,a,o,r,e);}

// Every other pipeline-creation entry point (asynchronous, mesh, precompiled and
// private variants) is recorded as uncaptured and forwarded unchanged. The
// forwarder is restricted to integer/pointer/object/block arguments, which arm64
// passes in x2-x5 regardless of the declared count, so one signature forwards all.
static id uncaptured(id device,SEL cmd,void *a,void *b,void *c,void *d) {
    @synchronized(uncapturedPipelineCalls){[uncapturedPipelineCalls addObject:@{@"scene":scene?:@"setup",@"selector":NSStringFromSelector(cmd)}];}
    IMP original=[uncapturedOriginal[NSStringFromSelector(cmd)] pointerValue];
    return ((id(*)(id,SEL,void *,void *,void *,void *))original)(device,cmd,a,b,c,d);
}
static void hookUncaptured(Class cls,NSSet *captured) {
    for(Class c=cls;c;c=class_getSuperclass(c)) {
        unsigned count;Method *methods=class_copyMethodList(c,&count);
        for(unsigned i=0;i<count;i++) {
            NSString *name=NSStringFromSelector(method_getName(methods[i]));
            if(![name hasPrefix:@"new"] || ![name containsString:@"PipelineState"] || [captured containsObject:name] || uncapturedOriginal[name]) continue;
            Method method=class_getInstanceMethod(cls,method_getName(methods[i]));
            char *returned=method_copyReturnType(method);
            NSUInteger arguments=method_getNumberOfArguments(method);
            BOOL forwardable=arguments<=6 && (returned[0]=='@' || returned[0]=='v');free(returned);
            for(unsigned j=2;j<arguments && forwardable;j++){char *type=method_copyArgumentType(method,j);
                forwardable=type[0]=='@' || type[0]=='Q' || type[0]=='^' || (type[0]=='r' && type[1]=='^');free(type);}
            if(!forwardable) [NSException raise:@"capture" format:@"pipeline entry point cannot be forwarded: %@",name];
            uncapturedOriginal[name]=[NSValue valueWithPointer:method_setImplementation(method,(IMP)uncaptured)];
        }
        free(methods);
    }
}

static NSMutableDictionary *kernelBindings(void) {
    return [NSMutableDictionary dictionaryWithDictionary:@{@"buffers":[NSMutableDictionary dictionary],@"textures":[NSMutableDictionary dictionary],
        @"samplers":[NSMutableDictionary dictionary],@"threadgroup_memory":[NSMutableDictionary dictionary],@"unrecorded":[NSMutableArray array]}];
}
static NSMutableDictionary *computeState(id encoder) {
    NSMutableDictionary *state=objc_getAssociatedObject(encoder,&computeEncoderKey);
    if(!state){state=[NSMutableDictionary dictionaryWithObject:@(computeEncoderSequence++) forKey:@"compute_encoder_id"];
        state[@"bindings"]=kernelBindings();
        // Render and compute encoders are created in submission order on one queue.
        state[@"after_render_encoder"]=encoderSequence?@(encoderSequence-1):(id)[NSNull null];
        objc_setAssociatedObject(encoder,&computeEncoderKey,state,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
    return state;
}
// Compute encoders bind through the plain selectors, render encoders' tile stage through setTile*.
static NSMutableDictionary *bindingsFor(id encoder) {
    if([NSStringFromClass(object_getClass(encoder)) isEqual:bindingOriginal[@"compute_class"]]) return computeState(encoder)[@"bindings"];
    NSMutableDictionary *state=encoderState(encoder);
    if(!state[@"tile_bindings"])state[@"tile_bindings"]=kernelBindings();
    return state[@"tile_bindings"];
}
static IMP originalFor(id encoder,SEL cmd) {
    return [bindingOriginal[[NSStringFromClass(object_getClass(encoder)) stringByAppendingString:NSStringFromSelector(cmd)]] pointerValue];
}
static NSString *slot(NSUInteger index){return [NSString stringWithFormat:@"%lu",index];}
static void bindBuffer(id e,SEL c,id buffer,NSUInteger offset,NSUInteger index) {
    bindingsFor(e)[@"buffers"][slot(index)]=buffer?@{@"buffer":buffer,@"offset":@(offset)}:@{@"unbound":@YES};
    ((void(*)(id,SEL,id,NSUInteger,NSUInteger))originalFor(e,c))(e,c,buffer,offset,index);
}
static void bindBuffers(id e,SEL c,const id *buffers,const NSUInteger *offsets,NSRange range) {
    for(NSUInteger i=0;i<range.length;i++)bindingsFor(e)[@"buffers"][slot(range.location+i)]=buffers[i]?@{@"buffer":buffers[i],@"offset":@(offsets[i])}:@{@"unbound":@YES};
    ((void(*)(id,SEL,const id *,const NSUInteger *,NSRange))originalFor(e,c))(e,c,buffers,offsets,range);
}
static void bindOffset(id e,SEL c,NSUInteger offset,NSUInteger index) {
    NSMutableDictionary *buffers=bindingsFor(e)[@"buffers"];NSMutableDictionary *binding=[[buffers[slot(index)] mutableCopy] autorelease];
    if(binding[@"buffer"]){binding[@"offset"]=@(offset);buffers[slot(index)]=binding;}
    else buffers[slot(index)]=@{@"capture_gap":@"offset changed without a recorded buffer"};
    ((void(*)(id,SEL,NSUInteger,NSUInteger))originalFor(e,c))(e,c,offset,index);
}
static void bindBytes(id e,SEL c,const void *bytes,NSUInteger length,NSUInteger index) {
    bindingsFor(e)[@"buffers"][slot(index)]=@{@"bytes":[NSData dataWithBytes:bytes length:length],@"offset":@0};
    ((void(*)(id,SEL,const void *,NSUInteger,NSUInteger))originalFor(e,c))(e,c,bytes,length,index);
}
static void bindTexture(id e,SEL c,id texture,NSUInteger index) {
    bindingsFor(e)[@"textures"][slot(index)]=textureInfo(texture);
    ((void(*)(id,SEL,id,NSUInteger))originalFor(e,c))(e,c,texture,index);
}
static void bindTextures(id e,SEL c,const id *textures,NSRange range) {
    for(NSUInteger i=0;i<range.length;i++)bindingsFor(e)[@"textures"][slot(range.location+i)]=textureInfo(textures[i]);
    ((void(*)(id,SEL,const id *,NSRange))originalFor(e,c))(e,c,textures,range);
}
static NSDictionary *samplerInfo(id sampler) {
    return sampler?(objc_getAssociatedObject(sampler,&samplerDescriptorKey)?:@{@"capture_gap":@"sampler creation not observed"}):@{@"unbound":@YES};
}
static void bindSampler(id e,SEL c,id sampler,NSUInteger index) {
    bindingsFor(e)[@"samplers"][slot(index)]=samplerInfo(sampler);
    ((void(*)(id,SEL,id,NSUInteger))originalFor(e,c))(e,c,sampler,index);
}
static void bindSamplers(id e,SEL c,const id *samplers,NSRange range) {
    for(NSUInteger i=0;i<range.length;i++)bindingsFor(e)[@"samplers"][slot(range.location+i)]=samplerInfo(samplers[i]);
    ((void(*)(id,SEL,const id *,NSRange))originalFor(e,c))(e,c,samplers,range);
}
static void bindSamplerLOD(id e,SEL c,id sampler,float min,float max,NSUInteger index) {
    NSMutableDictionary *record=[[samplerInfo(sampler) mutableCopy] autorelease];record[@"bound_lod_min"]=@(min);record[@"bound_lod_max"]=@(max);
    bindingsFor(e)[@"samplers"][slot(index)]=record;
    ((void(*)(id,SEL,id,float,float,NSUInteger))originalFor(e,c))(e,c,sampler,min,max,index);
}
static void bindMemory(id e,SEL c,NSUInteger length,NSUInteger index) {
    bindingsFor(e)[@"threadgroup_memory"][slot(index)]=@{@"length":@(length)};
    ((void(*)(id,SEL,NSUInteger,NSUInteger))originalFor(e,c))(e,c,length,index);
}
static void bindTileMemory(id e,SEL c,NSUInteger length,NSUInteger offset,NSUInteger index) {
    bindingsFor(e)[@"threadgroup_memory"][slot(index)]=@{@"length":@(length),@"offset":@(offset)};
    ((void(*)(id,SEL,NSUInteger,NSUInteger,NSUInteger))originalFor(e,c))(e,c,length,offset,index);
}
static void bindImageblock(id e,SEL c,NSUInteger width,NSUInteger height) {
    bindingsFor(e)[@"imageblock"]=@[@(width),@(height)];
    ((void(*)(id,SEL,NSUInteger,NSUInteger))originalFor(e,c))(e,c,width,height);
}
// Binding entry points without a recorder mark the encoder's bindings incomplete.
// Same arm64 integer/pointer-only forwarding restriction as uncaptured().
static id unrecordedBinding(id e,SEL c,void *a,void *b,void *d,void *f) {
    [bindingsFor(e)[@"unrecorded"] addObject:NSStringFromSelector(c)];
    return ((id(*)(id,SEL,void *,void *,void *,void *))originalFor(e,c))(e,c,a,b,d,f);
}
static void unrecordedRange3(id e,SEL c,const void *a,const void *b,const void *d,NSRange range) {
    [bindingsFor(e)[@"unrecorded"] addObject:NSStringFromSelector(c)];
    ((void(*)(id,SEL,const void *,const void *,const void *,NSRange))originalFor(e,c))(e,c,a,b,d,range);
}
static void unrecordedRange1(id e,SEL c,const void *a,NSRange range) {
    [bindingsFor(e)[@"unrecorded"] addObject:NSStringFromSelector(c)];
    ((void(*)(id,SEL,const void *,NSRange))originalFor(e,c))(e,c,a,range);
}
static void unrecordedRegion(id e,SEL c,MTLRegion region) {
    [bindingsFor(e)[@"unrecorded"] addObject:NSStringFromSelector(c)];
    ((void(*)(id,SEL,MTLRegion))originalFor(e,c))(e,c,region);
}
static void hookBinding(Class cls,NSString *selector,IMP replacement) {
    SEL sel=NSSelectorFromString(selector);Method method=class_getInstanceMethod(cls,sel);
    if(!method) return; // not offered by this encoder class
    if(replacement==(IMP)unrecordedBinding) {
        char *returned=method_copyReturnType(method);BOOL ok=returned[0]=='v' && method_getNumberOfArguments(method)<=6;free(returned);
        for(unsigned j=2;j<method_getNumberOfArguments(method) && ok;j++){char *type=method_copyArgumentType(method,j);
            ok=type[0]=='@' || type[0]=='Q' || type[0]=='q' || type[0]=='^' || (type[0]=='r' && type[1]=='^');free(type);}
        if(!ok) [NSException raise:@"capture" format:@"binding entry point cannot be forwarded: %@",selector];
    }
    bindingOriginal[[NSStringFromClass(cls) stringByAppendingString:selector]]=[NSValue valueWithPointer:method_setImplementation(method,replacement)];
}
static NSDictionary *dispatchBindings(NSDictionary *bindings,NSUInteger dispatch,NSString *kind) {
    NSMutableDictionary *buffers=[NSMutableDictionary dictionary];
    for(NSString *index in bindings[@"buffers"])
        buffers[index]=snapshotBinding(bindings[@"buffers"][index],dispatch,[@"dispatch-" stringByAppendingString:kind],index);
    NSMutableDictionary *record=[NSMutableDictionary dictionaryWithDictionary:@{@"buffers":buffers,
        @"textures":[[bindings[@"textures"] copy] autorelease],@"samplers":[[bindings[@"samplers"] copy] autorelease],
        @"threadgroup_memory":[[bindings[@"threadgroup_memory"] copy] autorelease],
        @"unrecorded_bindings":[[bindings[@"unrecorded"] copy] autorelease]}];
    if(bindings[@"imageblock"])record[@"imageblock"]=bindings[@"imageblock"];
    return record;
}
static void recordDispatch(NSDictionary *pipeline,NSDictionary *bindings,NSDictionary *fields) {
    NSMutableDictionary *record=[[fields mutableCopy] autorelease];
    record[@"scene"]=scene?:@"setup";record[@"pipeline_id"]=pipeline[@"id"]?:[NSNull null];record[@"replay_complete"]=@NO;
    record[@"capture_gaps"]=@[@"texture contents at dispatch time are not captured"];
    @synchronized(computeDispatches){NSUInteger index=computeDispatches.count;record[@"id"]=@(index);
        record[@"bindings"]=dispatchBindings(bindings?:kernelBindings(),index,fields[@"kind"]);[computeDispatches addObject:record];}
}
static void computeBind(id encoder,SEL cmd,id pipeline) {
    computeState(encoder)[@"pipeline"]=objc_getAssociatedObject(pipeline,&computeRecordKey)?:@{};
    ((void(*)(id,SEL,id))computeBindOriginal)(encoder,cmd,pipeline);
}
static void computeGroups(id encoder,SEL cmd,MTLSize groups,MTLSize threads) {
    NSMutableDictionary *state=computeState(encoder);
    recordDispatch(state[@"pipeline"],state[@"bindings"],@{@"kind":@"compute",@"compute_encoder_id":state[@"compute_encoder_id"],@"after_render_encoder":state[@"after_render_encoder"],@"threadgroups":sizeArray(groups),@"threads_per_threadgroup":sizeArray(threads)});
    ((void(*)(id,SEL,MTLSize,MTLSize))computeGroupsOriginal)(encoder,cmd,groups,threads);
}
static void computeThreads(id encoder,SEL cmd,MTLSize grid,MTLSize threads) {
    NSMutableDictionary *state=computeState(encoder);
    recordDispatch(state[@"pipeline"],state[@"bindings"],@{@"kind":@"compute",@"compute_encoder_id":state[@"compute_encoder_id"],@"after_render_encoder":state[@"after_render_encoder"],@"threads":sizeArray(grid),@"threads_per_threadgroup":sizeArray(threads)});
    ((void(*)(id,SEL,MTLSize,MTLSize))computeThreadsOriginal)(encoder,cmd,grid,threads);
}
static void computeIndirect(id encoder,SEL cmd,id buffer,NSUInteger offset,MTLSize threads) {
    NSMutableDictionary *state=computeState(encoder);
    recordDispatch(state[@"pipeline"],state[@"bindings"],@{@"kind":@"compute",@"compute_encoder_id":state[@"compute_encoder_id"],@"after_render_encoder":state[@"after_render_encoder"],@"indirect":@YES,@"threads_per_threadgroup":sizeArray(threads)});
    ((void(*)(id,SEL,id,NSUInteger,MTLSize))computeIndirectOriginal)(encoder,cmd,buffer,offset,threads);
}
static void computeThreadsIndirect(id encoder,SEL cmd,id buffer,NSUInteger offset) {
    NSMutableDictionary *state=computeState(encoder);
    recordDispatch(state[@"pipeline"],state[@"bindings"],@{@"kind":@"compute",@"compute_encoder_id":state[@"compute_encoder_id"],@"after_render_encoder":state[@"after_render_encoder"],@"indirect":@YES});
    ((void(*)(id,SEL,id,NSUInteger))computeThreadsIndirectOriginal)(encoder,cmd,buffer,offset);
}
static void tileDispatch(id encoder,SEL cmd,MTLSize threads) {
    NSMutableDictionary *state=encoderState(encoder);
    if(!state[@"tile_bindings"])state[@"tile_bindings"]=kernelBindings();
    recordDispatch(state[@"tile_pipeline"]?:@{},state[@"tile_bindings"],@{@"kind":@"tile",@"encoder_id":state[@"encoder_id"]?:[NSNull null],
        @"after_draw":[state[@"draw_ids"] lastObject]?:[NSNull null],@"tile_size":state[@"tile_size"]?:[NSNull null],@"threads_per_tile":sizeArray(threads)});
    ((void(*)(id,SEL,MTLSize))tileDispatchOriginal)(encoder,cmd,threads);
}
static void installComputeCapture(id<MTLDevice> device,id<MTLCommandQueue> queue,id<MTLTexture> target) {
    computePipelines=[NSMutableArray new];computeDispatches=[NSMutableArray new];uncapturedPipelineCalls=[NSMutableArray new];
    uncapturedOriginal=[NSMutableDictionary new];
    Class cls=object_getClass(device);
    computeDescriptorOriginal=hook(cls,@selector(newComputePipelineStateWithDescriptor:error:),(IMP)computeDescriptor);
    computeDescriptorReflectionOriginal=hook(cls,@selector(newComputePipelineStateWithDescriptor:options:reflection:error:),(IMP)computeDescriptorReflection);
    computeFunctionOriginal=hook(cls,@selector(newComputePipelineStateWithFunction:error:),(IMP)computeFunction);
    computeFunctionReflectionOriginal=hook(cls,@selector(newComputePipelineStateWithFunction:options:reflection:error:),(IMP)computeFunctionReflection);
    tileOriginal=hook(cls,@selector(newRenderPipelineStateWithTileDescriptor:error:),(IMP)tile);
    tileReflectionOriginal=hook(cls,@selector(newRenderPipelineStateWithTileDescriptor:options:reflection:error:),(IMP)tileReflection);
    hookUncaptured(cls,[NSSet setWithArray:@[@"newRenderPipelineStateWithDescriptor:error:",@"newRenderPipelineStateWithDescriptor:options:reflection:error:",
        @"newComputePipelineStateWithDescriptor:error:",@"newComputePipelineStateWithDescriptor:options:reflection:error:",
        @"newComputePipelineStateWithFunction:error:",@"newComputePipelineStateWithFunction:options:reflection:error:",
        @"newRenderPipelineStateWithTileDescriptor:error:",@"newRenderPipelineStateWithTileDescriptor:options:reflection:error:"]]);
    id<MTLCommandBuffer> command=[queue commandBuffer];MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];pass.colorAttachments[0].texture=target;
    id<MTLRenderCommandEncoder> render=[command renderCommandEncoderWithDescriptor:pass];Class renderClass=object_getClass(render);[render endEncoding];
    tileDispatchOriginal=hook(renderClass,@selector(dispatchThreadsPerTile:),(IMP)tileDispatch);
    id<MTLComputeCommandEncoder> probe=[command computeCommandEncoder];Class computeClass=object_getClass(probe);[probe endEncoding];
    computeBindOriginal=hook(computeClass,@selector(setComputePipelineState:),(IMP)computeBind);
    computeGroupsOriginal=hook(computeClass,@selector(dispatchThreadgroups:threadsPerThreadgroup:),(IMP)computeGroups);
    computeThreadsOriginal=hook(computeClass,@selector(dispatchThreads:threadsPerThreadgroup:),(IMP)computeThreads);
    computeIndirectOriginal=hook(computeClass,@selector(dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:),(IMP)computeIndirect);
    computeThreadsIndirectOriginal=hook(computeClass,@selector(dispatchThreadsWithIndirectBuffer:indirectBufferOffset:),(IMP)computeThreadsIndirect);
    bindingOriginal=[NSMutableDictionary dictionaryWithObject:NSStringFromClass(computeClass) forKey:@"compute_class"];[bindingOriginal retain];
    NSDictionary *compute=@{@"setBuffer:offset:atIndex:":[NSValue valueWithPointer:(IMP)bindBuffer],@"setBuffers:offsets:withRange:":[NSValue valueWithPointer:(IMP)bindBuffers],
        @"setBufferOffset:atIndex:":[NSValue valueWithPointer:(IMP)bindOffset],@"setBytes:length:atIndex:":[NSValue valueWithPointer:(IMP)bindBytes],
        @"setTexture:atIndex:":[NSValue valueWithPointer:(IMP)bindTexture],@"setTextures:withRange:":[NSValue valueWithPointer:(IMP)bindTextures],
        @"setSamplerState:atIndex:":[NSValue valueWithPointer:(IMP)bindSampler],@"setSamplerStates:withRange:":[NSValue valueWithPointer:(IMP)bindSamplers],
        @"setSamplerState:lodMinClamp:lodMaxClamp:atIndex:":[NSValue valueWithPointer:(IMP)bindSamplerLOD],
        @"setThreadgroupMemoryLength:atIndex:":[NSValue valueWithPointer:(IMP)bindMemory],@"setImageblockWidth:height:":[NSValue valueWithPointer:(IMP)bindImageblock]};
    NSDictionary *tile=@{@"setTileBuffer:offset:atIndex:":[NSValue valueWithPointer:(IMP)bindBuffer],@"setTileBuffers:offsets:withRange:":[NSValue valueWithPointer:(IMP)bindBuffers],
        @"setTileBufferOffset:atIndex:":[NSValue valueWithPointer:(IMP)bindOffset],@"setTileBytes:length:atIndex:":[NSValue valueWithPointer:(IMP)bindBytes],
        @"setTileTexture:atIndex:":[NSValue valueWithPointer:(IMP)bindTexture],@"setTileTextures:withRange:":[NSValue valueWithPointer:(IMP)bindTextures],
        @"setTileSamplerState:atIndex:":[NSValue valueWithPointer:(IMP)bindSampler],@"setTileSamplerStates:withRange:":[NSValue valueWithPointer:(IMP)bindSamplers],
        @"setTileSamplerState:lodMinClamp:lodMaxClamp:atIndex:":[NSValue valueWithPointer:(IMP)bindSamplerLOD],
        @"setThreadgroupMemoryLength:offset:atIndex:":[NSValue valueWithPointer:(IMP)bindTileMemory]};
    for(NSString *name in compute)hookBinding(computeClass,name,[compute[name] pointerValue]);
    for(NSString *name in tile)hookBinding(renderClass,name,[tile[name] pointerValue]);
    for(NSString *name in @[@"setBuffer:offset:attributeStride:atIndex:",@"setBufferOffset:attributeStride:atIndex:",
            @"setBytes:length:attributeStride:atIndex:",@"setStageInRegionWithIndirectBuffer:indirectBufferOffset:",
            @"setAccelerationStructure:atBufferIndex:",@"setVisibleFunctionTable:atBufferIndex:",@"setIntersectionFunctionTable:atBufferIndex:"])
        hookBinding(computeClass,name,(IMP)unrecordedBinding);
    for(NSString *name in @[@"setBuffers:offsets:attributeStrides:withRange:",@"setSamplerStates:lodMinClamps:lodMaxClamps:withRange:"])
        hookBinding(computeClass,name,(IMP)unrecordedRange3);
    for(NSString *name in @[@"setVisibleFunctionTables:withBufferRange:",@"setIntersectionFunctionTables:withBufferRange:"])
        hookBinding(computeClass,name,(IMP)unrecordedRange1);
    hookBinding(computeClass,@"setStageInRegion:",(IMP)unrecordedRegion);
    for(NSString *name in @[@"setTileAccelerationStructure:atBufferIndex:",@"setTileVisibleFunctionTable:atBufferIndex:",@"setTileIntersectionFunctionTable:atBufferIndex:"])
        hookBinding(renderClass,name,(IMP)unrecordedBinding);
    hookBinding(renderClass,@"setTileSamplerStates:lodMinClamps:lodMaxClamps:withRange:",(IMP)unrecordedRange3);
    for(NSString *name in @[@"setTileVisibleFunctionTables:withBufferRange:",@"setTileIntersectionFunctionTables:withBufferRange:"])
        hookBinding(renderClass,name,(IMP)unrecordedRange1);
}
