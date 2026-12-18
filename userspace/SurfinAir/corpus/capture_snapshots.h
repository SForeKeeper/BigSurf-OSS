// Copies are encoded after the observed render pass in the same command buffer.
static NSMutableArray *textureSnapshots,*snapshotTransfers;
static IMP endRenderOriginal;
static NSDictionary *textureRoot(NSNumber *identity) {
    NSDictionary *record=textureRecords[identity.unsignedIntegerValue];
    while(record[@"parent_id"]){identity=record[@"parent_id"];record=textureRecords[identity.unsignedIntegerValue];}
    return record;
}
static NSString *textureBacking(NSNumber *identity) {
    NSDictionary *record=textureRoot(identity);
    return record[@"buffer_id"]?[NSString stringWithFormat:@"buffer:%@",record[@"buffer_id"]]:[NSString stringWithFormat:@"texture:%@",record[@"id"]];
}
static BOOL reflectedReadOnly(NSDictionary *pipeline,unsigned stage,NSString *slot,MTLBindingType type) {
    if(![pipeline[@"binding_reflection_observed"] boolValue])return NO;
    BOOL found=NO;
    for(NSDictionary *binding in pipeline[@"bindings"][stage])if([binding[@"type"] integerValue]==type){
        NSUInteger start=[binding[@"index"] unsignedIntegerValue],length=MAX((NSUInteger)1,[binding[@"array_length"] unsignedIntegerValue]),i=slot.integerValue;
        if(i>=start && i<start+length){found=YES;if([binding[@"used"] boolValue] && [binding[@"access"] unsignedIntegerValue]!=MTLBindingAccessReadOnly)return NO;}
    }
    return found;
}
static BOOL readOnlyBindings(NSNumber *identity,NSArray *drawIDs) {
    BOOL seen=NO;NSString *backing=textureBacking(identity);NSDictionary *root=textureRoot(identity);
    NSNumber *bufferID=root[@"buffer_id"];
    if([root[@"heap_backed"] boolValue] || (bufferID && [bufferRecords[bufferID.unsignedIntegerValue][@"heap_backed"] boolValue]))return NO;
    for(NSNumber *index in drawIDs){NSDictionary *draw=capturedDraws[index.unsignedIntegerValue];NSDictionary *pipeline=pipelines[[draw[@"pipeline_id"] unsignedIntegerValue]];
        for(unsigned stage=0;stage<2;stage++){
            for(NSString *slot in draw[@"textures"][stage]){
                NSDictionary *bound=draw[@"textures"][stage][slot];if(!bound[@"resource_id"] || ![textureBacking(bound[@"resource_id"]) isEqual:backing])continue;
                seen=YES;NSDictionary *descriptor=textureRecords[[bound[@"resource_id"] unsignedIntegerValue]];
                if((bufferID || ([descriptor[@"usage"] unsignedIntegerValue]&MTLTextureUsageShaderWrite)) && !reflectedReadOnly(pipeline,stage,slot,MTLBindingTypeTexture))return NO;
            }
            if(bufferID)for(NSString *slot in draw[@"buffers"][stage]){
                NSDictionary *bound=draw[@"buffers"][stage][slot];
                if(bound[@"capture_gap"] && !bound[@"buffer_id"])return NO;
                if([bound[@"buffer_id"] isEqual:bufferID] && !reflectedReadOnly(pipeline,stage,slot,MTLBindingTypeBuffer))return NO;
            }
        }
    }
    return seen;
}
static void endRender(id encoder,SEL selector) {
    NSMutableDictionary *state=encoderState(encoder);
    ((void(*)(id,SEL))endRenderOriginal)(encoder,selector);
    if(![state[@"draw_ids"] count])return;
    id<MTLCommandBuffer> command=[state[@"command"] nonretainedObjectValue];
    NSMutableSet *sampled=[NSMutableSet set],*outputs=[NSMutableSet set],*writtenBacking=[NSMutableSet set];
    for(NSNumber *index in state[@"draw_ids"]){NSDictionary *draw=capturedDraws[index.unsignedIntegerValue];
        for(NSDictionary *stage in draw[@"textures"])for(NSDictionary *t in stage.allValues)if(t[@"resource_id"])[sampled addObject:t[@"resource_id"]];
        for(NSDictionary *a in draw[@"attachments"]){NSNumber *identity=a[@"texture"][@"resource_id"];[outputs addObject:identity];[writtenBacking addObject:textureBacking(identity)];}
    }
    NSMutableSet *all=[sampled mutableCopy];[all unionSet:outputs];
    id<MTLBlitCommandEncoder> blit=nil;
    for(NSNumber *identity in [[all allObjects] sortedArrayUsingSelector:@selector(compare:)]) {
        id<MTLTexture> texture=textureObjects[identity];
        BOOL readOnly=readOnlyBindings(identity,state[@"draw_ids"]);
        NSMutableDictionary *record=[@{@"read_only_binding_proof":@(readOnly),@"encoder":state[@"encoder_id"],@"resource_id":identity,@"draw_ids":state[@"draw_ids"],
            @"phase":@"after render encoder, before subsequent command-buffer work",@"sampled":@([sampled containsObject:identity]),@"attachment":@([outputs containsObject:identity]),
            @"input_equivalent":@([sampled containsObject:identity] && ![writtenBacking containsObject:textureBacking(identity)] && readOnly)} mutableCopy];
        [textureSnapshots addObject:record];
        NSUInteger bytesPerPixel=texture.pixelFormat==MTLPixelFormatBGRA8Unorm?4:texture.pixelFormat==MTLPixelFormatRGBA16Float?8:0;
        if(texture.storageMode==MTLStorageModeMemoryless || texture.sampleCount!=1 || !bytesPerPixel || (texture.textureType!=MTLTextureType2D && texture.textureType!=MTLTextureType2DArray && !(texture.textureType==MTLTextureType3D && texture.depth==1))) {
            record[@"capture_gap"]=@"snapshot requires stored single-sample 2D/array or depth-one 3D BGRA8 or RGBA16Float";[record release];continue;
        }
        if(![record[@"input_equivalent"] boolValue] && [record[@"sampled"] boolValue])record[@"input_gap"]=@"attachment alias or missing read-only binding proof: end-pass bytes are not asserted to be draw inputs";
        NSMutableArray *levels=[NSMutableArray array];record[@"levels"]=levels;
        if(!blit)blit=[command blitCommandEncoder];
        for(NSUInteger slice=0;slice<texture.arrayLength;slice++)for(NSUInteger level=0;level<texture.mipmapLevelCount;level++) {
            NSUInteger width=MAX((NSUInteger)1,texture.width>>level),height=MAX((NSUInteger)1,texture.height>>level),row=width*bytesPerPixel,pitch=(row+255)&~255ul;
            id<MTLBuffer> buffer=[command.device newBufferWithLength:pitch*height options:MTLResourceStorageModeShared];
            if(!buffer)[NSException raise:@"capture" format:@"snapshot buffer allocation"];
            [blit copyFromTexture:texture sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(width,height,1)
                toBuffer:buffer destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:pitch*height];
            NSString *file=[NSString stringWithFormat:@"encoder-%04lu-texture-%lu-s%lu-l%lu.bin",[state[@"encoder_id"] unsignedIntegerValue],identity.unsignedIntegerValue,slice,level];
            NSMutableDictionary *part=[@{@"slice":@(slice),@"level":@(level),@"width":@(width),@"height":@(height),@"row_bytes":@(row),@"bytes":@(row*height),@"file":file,@"complete":@NO} mutableCopy];
            [levels addObject:part];[snapshotTransfers addObject:@{@"buffer":buffer,@"pitch":@(pitch),@"part":part,@"command":command}];
            [part release];[buffer release];
        }
        [record release];
    }
    if(blit)[blit endEncoding];[all release];
}
static void finishTextureSnapshots(void) {
    for(NSDictionary *transfer in snapshotTransfers){id<MTLCommandBuffer> command=transfer[@"command"];
        if(command.status!=MTLCommandBufferStatusCompleted)[NSException raise:@"capture" format:@"snapshot command incomplete: %@",command.error];
        NSMutableDictionary *part=transfer[@"part"];id<MTLBuffer> buffer=transfer[@"buffer"];
        NSUInteger row=[part[@"row_bytes"] unsignedIntegerValue],height=[part[@"height"] unsignedIntegerValue],pitch=[transfer[@"pitch"] unsignedIntegerValue];
        NSMutableData *bytes=[NSMutableData dataWithLength:row*height];
        for(NSUInteger y=0;y<height;y++)memcpy((char *)bytes.mutableBytes+y*row,(char *)buffer.contents+y*pitch,row);
        if(![bytes writeToFile:[drawOutput stringByAppendingPathComponent:part[@"file"]] atomically:YES])[NSException raise:@"capture" format:@"texture snapshot write"];
        part[@"complete"]=@YES;
    }
    [snapshotTransfers removeAllObjects];
}
