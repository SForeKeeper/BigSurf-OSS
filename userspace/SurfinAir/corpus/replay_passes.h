// Native multipass replay preserves produced resources between captured encoders.
static id<MTLSamplerState> replaySampler(id<MTLDevice> device,NSDictionary *r) {
    if(r[@"capture_gap"])fail(@"sampler descriptor missing");
    MTLSamplerDescriptor *d=[MTLSamplerDescriptor new];
    d.minFilter=[r[@"min_filter"] unsignedIntegerValue];d.magFilter=[r[@"mag_filter"] unsignedIntegerValue];d.mipFilter=[r[@"mip_filter"] unsignedIntegerValue];
    d.sAddressMode=[r[@"s_address"] unsignedIntegerValue];d.tAddressMode=[r[@"t_address"] unsignedIntegerValue];d.rAddressMode=[r[@"r_address"] unsignedIntegerValue];
    d.normalizedCoordinates=[r[@"normalized"] boolValue];d.lodMinClamp=[r[@"lod_min"] floatValue];d.lodMaxClamp=[r[@"lod_max"] floatValue];
    d.maxAnisotropy=[r[@"anisotropy"] unsignedIntegerValue];d.compareFunction=[r[@"compare"] unsignedIntegerValue];d.borderColor=[r[@"border"] unsignedIntegerValue];
    d.lodAverage=[r[@"lod_average"] boolValue];d.supportArgumentBuffers=[r[@"argument_buffers"] boolValue];
    id result=[device newSamplerStateWithDescriptor:d];[d release];return checked(result,@"sampler creation");
}
static NSDictionary *replaySnapshot(NSDictionary *capture,NSNumber *encoder,NSNumber *identity) {
    for(NSDictionary *r in capture[@"texture_snapshots"])if([r[@"encoder"] isEqual:encoder] && [r[@"resource_id"] isEqual:identity])return r;
    fail(@"missing texture snapshot");return nil;
}
static id<MTLTexture> replayTexture(id<MTLDevice> device,NSDictionary *r) {
    if(r[@"parent_id"])fail(@"texture views require replay mapping");
    MTLTextureDescriptor *d=[MTLTextureDescriptor new];d.textureType=[r[@"type"] unsignedIntegerValue];d.pixelFormat=[r[@"format"] unsignedIntegerValue];
    d.width=[r[@"width"] unsignedIntegerValue];d.height=[r[@"height"] unsignedIntegerValue];d.depth=[r[@"depth"] unsignedIntegerValue];
    d.mipmapLevelCount=[r[@"mips"] unsignedIntegerValue];d.arrayLength=[r[@"array_length"] unsignedIntegerValue];d.sampleCount=[r[@"samples"] unsignedIntegerValue];
    BOOL memoryless=[r[@"storage_mode"] unsignedIntegerValue]==MTLStorageModeMemoryless;
    d.storageMode=memoryless?MTLStorageModeMemoryless:MTLStorageModeShared;
    d.usage=MTLTextureUsageShaderRead;if(d.textureType==MTLTextureType2D)d.usage|=MTLTextureUsageRenderTarget;
    id result=[device newTextureWithDescriptor:d];[d release];return checked(result,@"replay texture allocation");
}
static void uploadSnapshot(id<MTLTexture> texture,NSDictionary *record,NSString *root) {
    if(![record[@"input_equivalent"] boolValue] || record[@"capture_gap"])fail(@"texture input version unresolved");
    for(NSDictionary *part in record[@"levels"]){NSData *data=bytes(root,part);
        [texture replaceRegion:MTLRegionMake2D(0,0,[part[@"width"] unsignedIntegerValue],[part[@"height"] unsignedIntegerValue])
            mipmapLevel:[part[@"level"] unsignedIntegerValue] slice:[part[@"slice"] unsignedIntegerValue] withBytes:data.bytes
            bytesPerRow:[part[@"row_bytes"] unsignedIntegerValue] bytesPerImage:data.length];
    }
}
static void replayDraw(id<MTLRenderCommandEncoder> e,id<MTLDevice> device,NSDictionary *draw,NSString *root,NSDictionary *textures) {
    for(unsigned stage=0;stage<2;stage++) {
        for(NSString *slot in draw[@"buffers"][stage]){NSDictionary *binding=draw[@"buffers"][stage][slot];id<MTLBuffer> buffer=nil;
            if(![binding[@"unbound"] boolValue]){NSData *data=bytes(root,binding);buffer=checked([device newBufferWithBytes:data.bytes length:data.length options:MTLResourceStorageModeShared],@"draw buffer");}
            if(stage==0)[e setVertexBuffer:buffer offset:0 atIndex:slot.integerValue];else [e setFragmentBuffer:buffer offset:0 atIndex:slot.integerValue];[buffer release];
        }
        for(NSString *slot in draw[@"textures"][stage]){NSDictionary *r=draw[@"textures"][stage][slot];id<MTLTexture> t=[r[@"unbound"] boolValue]?nil:textures[r[@"resource_id"]];
            if(stage==0)[e setVertexTexture:t atIndex:slot.integerValue];else [e setFragmentTexture:t atIndex:slot.integerValue];
        }
        for(NSString *slot in draw[@"samplers"][stage]){NSDictionary *r=draw[@"samplers"][stage][slot];id<MTLSamplerState> sampler=[r[@"unbound"] boolValue]?nil:replaySampler(device,r);
            if(r[@"bound_lod_min"]){if(stage==0)[e setVertexSamplerState:sampler lodMinClamp:[r[@"bound_lod_min"] floatValue] lodMaxClamp:[r[@"bound_lod_max"] floatValue] atIndex:slot.integerValue];
                else [e setFragmentSamplerState:sampler lodMinClamp:[r[@"bound_lod_min"] floatValue] lodMaxClamp:[r[@"bound_lod_max"] floatValue] atIndex:slot.integerValue];}
            else {if(stage==0)[e setVertexSamplerState:sampler atIndex:slot.integerValue];else [e setFragmentSamplerState:sampler atIndex:slot.integerValue];}[sampler release];
        }
    }
    NSArray *v=draw[@"viewport"],*s=draw[@"scissor"];if(!v || !s)fail(@"missing raster state");
    [e setViewport:(MTLViewport){[v[0] doubleValue],[v[1] doubleValue],[v[2] doubleValue],[v[3] doubleValue],[v[4] doubleValue],[v[5] doubleValue]}];
    [e setScissorRect:(MTLScissorRect){[s[0] unsignedIntegerValue],[s[1] unsignedIntegerValue],[s[2] unsignedIntegerValue],[s[3] unsignedIntegerValue]}];
    if(draw[@"cull"])[e setCullMode:[draw[@"cull"] unsignedIntegerValue]];if(draw[@"winding"])[e setFrontFacingWinding:[draw[@"winding"] unsignedIntegerValue]];
    if(draw[@"blend_color"]){NSArray *c=draw[@"blend_color"];[e setBlendColorRed:[c[0] floatValue] green:[c[1] floatValue] blue:[c[2] floatValue] alpha:[c[3] floatValue]];}
    if(draw[@"depth_stencil"] || draw[@"depth_clip"] || draw[@"depth_bias"] || draw[@"stencil_reference"])fail(@"captured depth state requires replay support");
    NSDictionary *a=draw[@"arguments"];
    if([a[@"indexed"] boolValue]){NSData *data=bytes(root,draw[@"index_buffer"]);id<MTLBuffer> index=[device newBufferWithBytes:data.bytes length:data.length options:MTLResourceStorageModeShared];
        [e drawIndexedPrimitives:[a[@"primitive"] unsignedIntegerValue] indexCount:[a[@"count"] unsignedIntegerValue] indexType:[a[@"index_type"] unsignedIntegerValue] indexBuffer:index indexBufferOffset:0 instanceCount:[a[@"instances"] unsignedIntegerValue] baseVertex:[a[@"base_vertex"] integerValue] baseInstance:[a[@"base_instance"] unsignedIntegerValue]];[index release];
    }else [e drawPrimitives:[a[@"primitive"] unsignedIntegerValue] vertexStart:[a[@"vertex_start"] unsignedIntegerValue] vertexCount:[a[@"count"] unsignedIntegerValue] instanceCount:[a[@"instances"] unsignedIntegerValue] baseInstance:[a[@"base_instance"] unsignedIntegerValue]];
}
static int replayPasses(const char **argv,BOOL prefix) {
    NSString *root=[NSString stringWithUTF8String:argv[1]],*scene=[NSString stringWithUTF8String:argv[5]],*output=[NSString stringWithUTF8String:argv[3]];
    NSError *error=nil;NSDictionary *capture=checked([NSJSONSerialization JSONObjectWithData:checked([NSData dataWithContentsOfFile:[root stringByAppendingPathComponent:@"capture.json"]],@"capture read") options:0 error:&error],@"capture JSON");
    id<MTLDevice> device=checked(MTLCreateSystemDefaultDevice(),@"device");id<MTLLibrary> library=checked([device newLibraryWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[2]]] error:&error],@"library");
    id<MTLCommandQueue> queue=[device newCommandQueue];NSMutableArray *groups=[NSMutableArray array];
    NSUInteger lastDraw=prefix?strtoull(argv[6],NULL,10):NSUIntegerMax;BOOL found=!prefix;
    for(NSDictionary *draw in capture[@"draws"])if([draw[@"scene"] isEqual:scene]) {
        NSUInteger identity=[draw[@"id"] unsignedIntegerValue];if(identity>lastDraw)continue;
        if(identity==lastDraw)found=YES;
        NSMutableArray *last=groups.lastObject;if(!last || ![last[0][@"encoder_id"] isEqual:draw[@"encoder_id"]]){last=[NSMutableArray array];[groups addObject:last];}[last addObject:draw];
    }
    if(!groups.count || !found)fail(@"scene/prefix draw missing");
    NSMutableDictionary *textures=[NSMutableDictionary dictionary],*states=[NSMutableDictionary dictionary];NSMutableSet *produced=[NSMutableSet set];
    NSData *final=nil;NSUInteger count=0;
    for(NSArray *draws in groups){NSDictionary *first=draws[0];NSNumber *encoderID=first[@"encoder_id"];
        // A draw may sample its own colour attachment (Core Animation's attachment_0 read where framebuffer fetch is off):
        // its input is the attachment as earlier draws of this encoder left it, so it comes from the attachment, not a snapshot.
        NSMutableSet *own=[NSMutableSet set];for(NSDictionary *a in first[@"attachments"])[own addObject:a[@"texture"][@"resource_id"]];
        BOOL feedback=NO;
        for(NSDictionary *draw in draws)for(NSDictionary *stage in draw[@"textures"])for(NSDictionary *r in stage.allValues)if(![r[@"unbound"] boolValue]) {
            NSNumber *identity=r[@"resource_id"];
            if(!textures[identity])textures[identity]=replayTexture(device,capture[@"textures"][identity.unsignedIntegerValue]);
            if([own containsObject:identity]){feedback=YES;continue;}
            if(![produced containsObject:identity])uploadSnapshot(textures[identity],replaySnapshot(capture,encoderID,identity),root);
        }
        MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];id<MTLTexture> target=nil;
        NSArray *size=first[@"render_target_size"];if(!size)fail(@"render pass dimensions missing");pass.renderTargetWidth=[size[0] unsignedIntegerValue];pass.renderTargetHeight=[size[1] unsignedIntegerValue];
        for(NSDictionary *a in first[@"attachments"]){NSNumber *identity=a[@"texture"][@"resource_id"];BOOL fresh=textures[identity]==nil;
            if(fresh)textures[identity]=replayTexture(device,capture[@"textures"][identity.unsignedIntegerValue]);id<MTLTexture> image=textures[identity];
            if(fresh && !a[@"initial_snapshot"] && image.storageMode!=MTLStorageModeMemoryless && image.pixelFormat==MTLPixelFormatBGRA8Unorm){NSMutableData *initial=[NSMutableData dataWithLength:image.width*image.height*4];unsigned char *p=initial.mutableBytes;BOOL alternate=atoi(argv[4])!=0;
                for(NSUInteger i=0;i<initial.length;i+=4){p[i]=alternate?255:0;p[i+1]=alternate?0:255;p[i+2]=alternate?255:0;p[i+3]=alternate?255:0;}
                [image replaceRegion:MTLRegionMake2D(0,0,image.width,image.height) mipmapLevel:0 withBytes:initial.bytes bytesPerRow:image.width*4];}
            if(fresh && !a[@"initial_snapshot"] && [a[@"index"] unsignedIntegerValue]==0 && image.pixelFormat==MTLPixelFormatRGBA16Float){
                NSMutableData *initial=[NSMutableData dataWithLength:image.width*image.height*8];uint16_t *p=initial.mutableBytes;BOOL alternate=atoi(argv[4])!=0;
                for(NSUInteger i=0;i<initial.length/2;i+=4){p[i]=alternate?0x3c00:0;p[i+1]=alternate?0:0x3c00;p[i+2]=alternate?0x3c00:0;p[i+3]=alternate?0x3c00:0;}
                [image replaceRegion:MTLRegionMake2D(0,0,image.width,image.height) mipmapLevel:0 withBytes:initial.bytes bytesPerRow:image.width*8];
            }
            if(a[@"initial_snapshot"]){
                NSUInteger pixelBytes=image.pixelFormat==MTLPixelFormatBGRA8Unorm?4:image.pixelFormat==MTLPixelFormatRGBA16Float?8:0;
                if(!fresh || !pixelBytes || image.textureType!=MTLTextureType2D || image.storageMode==MTLStorageModeMemoryless ||
                   [a[@"load"] unsignedIntegerValue]!=MTLLoadActionLoad || [a[@"level"] unsignedIntegerValue] || [a[@"slice"] unsignedIntegerValue])fail(@"saved attachment contract");
                NSData *initial=bytes(root,a[@"initial_snapshot"]);
                if(initial.length!=image.width*image.height*pixelBytes)fail(@"saved attachment extent");
                [image replaceRegion:MTLRegionMake2D(0,0,image.width,image.height) mipmapLevel:0 withBytes:initial.bytes bytesPerRow:image.width*pixelBytes];
            }
            NSUInteger index=[a[@"index"] unsignedIntegerValue];MTLRenderPassColorAttachmentDescriptor *attachment=pass.colorAttachments[index];attachment.texture=image;
            attachment.level=[a[@"level"] unsignedIntegerValue];attachment.slice=[a[@"slice"] unsignedIntegerValue];attachment.loadAction=[a[@"load"] unsignedIntegerValue];attachment.storeAction=[a[@"store"] unsignedIntegerValue];
            NSArray *c=a[@"clear"];attachment.clearColor=MTLClearColorMake([c[0] doubleValue],[c[1] doubleValue],[c[2] doubleValue],[c[3] doubleValue]);if(index==0)target=image;
        }
        if(feedback)for(NSUInteger i=0;i<8;i++)if(pass.colorAttachments[i].texture){
            if(pass.colorAttachments[i].texture.storageMode==MTLStorageModeMemoryless)fail(@"self-sampled memoryless attachment");pass.colorAttachments[i].storeAction=MTLStoreActionStore;}
        id<MTLCommandBuffer> command=[queue commandBuffer];id<MTLRenderCommandEncoder> encoder=[command renderCommandEncoderWithDescriptor:pass];
        for(NSDictionary *draw in draws){if(![draw[@"attachments"] isEqual:first[@"attachments"]])fail(@"attachment change within encoder");NSNumber *identity=draw[@"pipeline_id"];
            if(!states[identity]){NSDictionary *record=capture[@"pipelines"][identity.unsignedIntegerValue];if([record[@"depth_format"] unsignedIntegerValue] || [record[@"stencil_format"] unsignedIntegerValue])fail(@"depth attachment replay unsupported");states[identity]=pipeline(device,library,record);}
            NSDictionary *bound=textures;NSMutableSet *selfSampled=[NSMutableSet set];
            for(NSDictionary *stage in draw[@"textures"])for(NSDictionary *r in stage.allValues)if(![r[@"unbound"] boolValue] && [own containsObject:r[@"resource_id"]])[selfSampled addObject:r[@"resource_id"]];
            if(selfSampled.count){
                // Apple GPUs keep the attachment in tile memory, so the draw reads a copy taken after the earlier draws complete; the pass resumes with load.
                [encoder endEncoding];[command commit];[command waitUntilCompleted];if(command.status!=MTLCommandBufferStatusCompleted)fail(command.error.description?:@"GPU replay failure");
                NSMutableDictionary *copies=[[textures mutableCopy] autorelease];command=[queue commandBuffer];id<MTLBlitCommandEncoder> blit=[command blitCommandEncoder];
                for(NSNumber *r in selfSampled){id<MTLTexture> copy=[replayTexture(device,capture[@"textures"][r.unsignedIntegerValue]) autorelease];[blit copyFromTexture:textures[r] toTexture:copy];copies[r]=copy;}
                [blit endEncoding];bound=copies;
                for(NSUInteger i=0;i<8;i++)if(pass.colorAttachments[i].texture)pass.colorAttachments[i].loadAction=MTLLoadActionLoad;
                encoder=[command renderCommandEncoderWithDescriptor:pass];
            }
            [encoder setRenderPipelineState:states[identity]];replayDraw(encoder,device,draw,root,bound);count++;
        }
        [encoder endEncoding];[command commit];[command waitUntilCompleted];if(command.status!=MTLCommandBufferStatusCompleted)fail(command.error.description?:@"GPU replay failure");
        for(NSDictionary *a in first[@"attachments"])if([a[@"store"] unsignedIntegerValue]==MTLStoreActionStore)[produced addObject:a[@"texture"][@"resource_id"]];
        NSUInteger bpp=target.pixelFormat==MTLPixelFormatRGBA16Float?8:4;
        if(target.pixelFormat!=MTLPixelFormatBGRA8Unorm && target.pixelFormat!=MTLPixelFormatRGBA16Float)fail(@"primary output format");NSMutableData *pixels=[NSMutableData dataWithLength:target.width*target.height*bpp];
        [target getBytes:pixels.mutableBytes bytesPerRow:target.width*bpp fromRegion:MTLRegionMake2D(0,0,target.width,target.height) mipmapLevel:0];
        if(![pixels writeToFile:[output stringByAppendingFormat:@".encoder-%@.bgra",encoderID] atomically:YES])fail(@"intermediate output write");final=pixels;
    }
    if(![final writeToFile:output atomically:YES])fail(@"final output write");printf("replayed %lu draws in %lu encoders\n",count,groups.count);return 0;
}
