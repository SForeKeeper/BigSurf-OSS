// Native Metal reference executor. Test descriptions and resource bytes live in the corpus.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static void die(NSString *message) {
    fprintf(stderr, "%s\n", message.UTF8String);
    exit(1);
}
static id require(id value, NSString *message) {
    if (!value) die(message);
    return value;
}
static NSData *readFile(NSString *root, NSString *path) {
    return require([NSData dataWithContentsOfFile:[root stringByAppendingPathComponent:path]],
                   [@"cannot read " stringByAppendingString:path]);
}
static id<MTLFunction> function(id<MTLLibrary> library, NSString *name, NSDictionary *constants) {
    NSError *error = nil;
    id<MTLFunction> definition = require([library newFunctionWithName:name], name);
    NSDictionary<NSString *, MTLFunctionConstant *> *declared = definition.functionConstantsDictionary;
    if (!constants.count && !declared.count) return definition;
    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    for (NSString *key in constants) {
        MTLFunctionConstant *constant = nil;
        for (MTLFunctionConstant *candidate in declared.allValues)
            if (candidate.index == (NSUInteger)key.integerValue) { constant = candidate; break; }
        require(constant, [@"unknown function constant index " stringByAppendingString:key]);
        switch (constant.type) {
        case MTLDataTypeUInt: {
            uint32_t value = [constants[key] unsignedIntValue];
            [values setConstantValue:&value type:constant.type atIndex:constant.index]; break;
        }
        case MTLDataTypeUChar: {
            uint8_t value = [constants[key] unsignedCharValue];
            [values setConstantValue:&value type:constant.type atIndex:constant.index]; break;
        }
        case MTLDataTypeInt: {
            int32_t value = [constants[key] intValue];
            [values setConstantValue:&value type:constant.type atIndex:constant.index]; break;
        }
        case MTLDataTypeFloat: {
            float value = [constants[key] floatValue];
            [values setConstantValue:&value type:constant.type atIndex:constant.index]; break;
        }
        case MTLDataTypeBool: {
            bool value = [constants[key] boolValue];
            [values setConstantValue:&value type:constant.type atIndex:constant.index]; break;
        }
        default: require(nil, @"unsupported native fixture function constant type");
        }
    }
    id result = [library newFunctionWithName:name constantValues:values error:&error];
    return require(result, error.localizedDescription ?: name);
}

// Sampled textures and samplers of a case (render: fragment stage; compute: the kernel).
static void bindSampled(id<MTLDevice> device, NSString *root, NSDictionary *test, void (^bindTexture)(id<MTLTexture>, NSUInteger),
                        void (^bindSampler)(id<MTLSamplerState>, NSUInteger)) {
    NSArray *textures=test[@"textures"]?: (test[@"texture"]?@[test[@"texture"]]:@[]);
    for(NSDictionary *texture in textures) {
        NSUInteger tw=[texture[@"width"] unsignedIntegerValue],th=[texture[@"height"] unsignedIntegerValue],bpp=4;
        NSString *format=texture[@"format"];MTLPixelFormat pixelFormat=MTLPixelFormatRGBA8Unorm;
        if([format isEqual:@"bgra8unorm"])pixelFormat=MTLPixelFormatBGRA8Unorm;
        else if([format isEqual:@"rgba16float"]){pixelFormat=MTLPixelFormatRGBA16Float;bpp=8;}
        else if([format isEqual:@"rgba8uint"]){pixelFormat=MTLPixelFormatRGBA8Uint;bpp=4;}
        else if([format isEqual:@"rgba16uint"]){pixelFormat=MTLPixelFormatRGBA16Uint;bpp=8;}
        else if([format isEqual:@"rgba32uint"]){pixelFormat=MTLPixelFormatRGBA32Uint;bpp=16;}
        else if([format isEqual:@"depth32float"]){pixelFormat=MTLPixelFormatDepth32Float;bpp=4;}
        else if(![format isEqual:@"rgba8unorm"])die(@"sampled texture format");
        MTLTextureDescriptor *sd=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pixelFormat width:tw height:th mipmapped:NO];
        if([texture[@"type"] isEqual:@"3d"])sd.textureType=MTLTextureType3D;
        if([texture[@"type"] isEqual:@"1d"])sd.textureType=MTLTextureType1D;
        if([texture[@"type"] isEqual:@"1d-array"])sd.textureType=MTLTextureType1DArray;
        if([texture[@"type"] isEqual:@"2d-array"])sd.textureType=MTLTextureType2DArray;
        if([texture[@"type"] isEqual:@"cube"])sd.textureType=MTLTextureTypeCube;
        BOOL oneD=sd.textureType==MTLTextureType1D || sd.textureType==MTLTextureType1DArray;
        BOOL arrayed=sd.textureType==MTLTextureType1DArray || sd.textureType==MTLTextureType2DArray;
        BOOL cube=sd.textureType==MTLTextureTypeCube;
        NSUInteger layers=texture[@"layers"]?[texture[@"layers"] unsignedIntegerValue]:1;
        // A cube's six faces are its layers (slices 0-5, +X -X +Y -Y +Z -Z) in the input.
        if(!layers || (!arrayed && !cube && layers!=1) || (cube && (layers!=6 || tw!=th)) || (oneD && th!=1))die(@"texture array shape");
        sd.arrayLength=cube?1:layers;
        NSUInteger td=texture[@"depth"]?[texture[@"depth"] unsignedIntegerValue]:1;
        if(!td || (sd.textureType!=MTLTextureType3D && td!=1))die(@"texture depth");
        sd.depth=td;
        NSMutableArray *mipInputs=[NSMutableArray arrayWithObject:texture[@"input"]];
        [mipInputs addObjectsFromArray:texture[@"mip_inputs"]?:@[]];
        NSUInteger maxLevels=1;for(NSUInteger size=MAX(MAX(tw,th),td);size>1;size>>=1)++maxLevels;
        if(oneD)maxLevels=1;
        if(mipInputs.count>maxLevels)die(@"texture mip count");
        sd.mipmapLevelCount=mipInputs.count;sd.usage=MTLTextureUsageShaderRead;sd.storageMode=MTLStorageModeShared;
        id<MTLTexture> source=require([device newTextureWithDescriptor:sd],@"sampled texture");
        for(NSUInteger level=0;level<mipInputs.count;++level){
            NSUInteger lw=MAX((NSUInteger)1,tw>>level),lh=MAX((NSUInteger)1,th>>level),ld=MAX((NSUInteger)1,td>>level);
            NSData *pixels=readFile(root,mipInputs[level]);if(pixels.length!=lw*lh*ld*layers*bpp)die(@"texture byte count");
            for(NSUInteger layer=0;layer<layers;++layer)
                [source replaceRegion:MTLRegionMake3D(0,0,0,lw,lh,ld) mipmapLevel:level slice:layer withBytes:(const uint8_t *)pixels.bytes+layer*lw*lh*ld*bpp bytesPerRow:lw*bpp bytesPerImage:lw*lh*bpp];
        }
        bindTexture(source,[texture[@"slot"] unsignedIntegerValue]);
    }
    NSArray *samplers=test[@"samplers"]?: ((test[@"texture"] && ![test[@"texture"][@"sampler"] isEqual:@"constexpr"])?@[test[@"texture"]]:@[]);
    for(NSDictionary *spec in samplers){MTLSamplerDescriptor *sampler=[MTLSamplerDescriptor new];
        sampler.minFilter=sampler.magFilter=[spec[@"filter"] isEqual:@"linear"]?MTLSamplerMinMagFilterLinear:MTLSamplerMinMagFilterNearest;
        // #105 N4: pixel-coordinate samplers (normalized_coordinates false) and their address modes.
        NSDictionary *addresses=@{@"clamp-to-edge":@(MTLSamplerAddressModeClampToEdge),@"clamp-to-zero":@(MTLSamplerAddressModeClampToZero),
            @"repeat":@(MTLSamplerAddressModeRepeat),@"mirrored-repeat":@(MTLSamplerAddressModeMirrorRepeat)};
        if(!addresses[spec[@"address"]] || (![spec[@"address"] isEqual:@"clamp-to-edge"] && [spec[@"normalized_coordinates"] boolValue]))die(@"sampler mode");
        sampler.sAddressMode=sampler.tAddressMode=sampler.rAddressMode=(MTLSamplerAddressMode)[addresses[spec[@"address"]] unsignedIntegerValue];
        sampler.normalizedCoordinates=[spec[@"normalized_coordinates"] boolValue];
        NSString *mip=spec[@"mip_filter"]?:@"none";
        if(![mip isEqual:@"none"] && ![mip isEqual:@"nearest"] && ![mip isEqual:@"linear"])die(@"mip filter");
        sampler.mipFilter=[mip isEqual:@"none"]?MTLSamplerMipFilterNotMipmapped:[mip isEqual:@"nearest"]?MTLSamplerMipFilterNearest:MTLSamplerMipFilterLinear;
        sampler.lodMinClamp=spec[@"min_lod"]?[spec[@"min_lod"] floatValue]:0;
        sampler.lodMaxClamp=spec[@"max_lod"]?[spec[@"max_lod"] floatValue]:1000;
        NSDictionary *compares=@{@"never":@(MTLCompareFunctionNever),@"less":@(MTLCompareFunctionLess),@"equal":@(MTLCompareFunctionEqual),
            @"lessequal":@(MTLCompareFunctionLessEqual),@"greater":@(MTLCompareFunctionGreater),@"notequal":@(MTLCompareFunctionNotEqual),
            @"greaterequal":@(MTLCompareFunctionGreaterEqual),@"always":@(MTLCompareFunctionAlways)};
        if(spec[@"compare"]){if(!compares[spec[@"compare"]])die(@"sampler compare function");sampler.compareFunction=[compares[spec[@"compare"]] unsignedIntegerValue];}
        if(!isfinite(sampler.lodMinClamp) || !isfinite(sampler.lodMaxClamp) || sampler.lodMinClamp<0 || sampler.lodMaxClamp<sampler.lodMinClamp)die(@"sampler LOD range");
        NSNumber *slot=test[@"samplers"]?spec[@"slot"]:spec[@"sampler_slot"];
        bindSampler(require([device newSamplerStateWithDescriptor:sampler],@"sampler"),slot.unsignedIntegerValue);
    }
}

int main(int argc, const char **argv) { @autoreleasepool {
    if (argc != 2) die(@"usage: native CORPUS_DIRECTORY");
    NSString *root = @(argv[1]);
    NSError *error = nil;
    NSDictionary *manifest = require([NSJSONSerialization JSONObjectWithData:readFile(root, @"cases.json")
                                    options:0 error:&error], @"invalid cases.json");
    id<MTLDevice> device = require(MTLCreateSystemDefaultDevice(), @"no Metal device");
    id<MTLCommandQueue> queue = require([device newCommandQueue], @"no command queue");
    NSMutableArray *results = [NSMutableArray array];
    for (NSDictionary *test in manifest[@"cases"]) {
        NSString *name = test[@"id"];
        NSURL *url = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:test[@"library"]]];
        id<MTLLibrary> library = [device newLibraryWithURL:url error:&error];
        require(library, error.localizedDescription ?: @"cannot load library");
        NSMutableDictionary<NSNumber *, id<MTLBuffer>> *buffers = [NSMutableDictionary dictionary];
        for (NSDictionary *spec in test[@"buffers"]) {
            NSData *bytes = readFile(root, spec[@"input"]);
            buffers[spec[@"slot"]] = require([device newBufferWithBytes:bytes.bytes length:bytes.length
                                                        options:MTLResourceStorageModeShared], @"buffer allocation");
        }
        id<MTLCommandBuffer> command = require([queue commandBuffer], @"command buffer");
        id<MTLBuffer> readback = nil;
        id<MTLTexture> storageImage = nil;
        NSUInteger storageBpp=0;
        if(test[@"implicit_tile"]) {
            NSDictionary *tile=test[@"implicit_tile"],*image=test[@"storage_image"];
            NSUInteger tw=[tile[@"width"] unsignedIntegerValue],th=[tile[@"height"] unsignedIntegerValue];
            NSUInteger w=[image[@"width"] unsignedIntegerValue],h=[image[@"height"] unsignedIntegerValue],passes=[tile[@"passes"] unsignedIntegerValue];
            if(!tw || !th || !w || !h || !passes || w%tw || h%th || ![image[@"format"] isEqual:@"rgba16float"] || image[@"mip_inputs"])
                die(@"implicit tile attachment geometry/format");
            MTLTileRenderPipelineDescriptor *pd=[MTLTileRenderPipelineDescriptor new];
            pd.tileFunction=function(library,test[@"entry"],test[@"constants"]);pd.threadgroupSizeMatchesTileSize=YES;
            pd.colorAttachments[0].pixelFormat=MTLPixelFormatRGBA16Float;
            id<MTLRenderPipelineState> pipeline=require([device newRenderPipelineStateWithTileDescriptor:pd options:0 reflection:nil error:&error],@"tile pipeline");
            MTLTextureDescriptor *td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:w height:h mipmapped:NO];
            td.usage=MTLTextureUsageRenderTarget;td.storageMode=MTLStorageModeShared;
            storageImage=require([device newTextureWithDescriptor:td],@"tile attachment");storageBpp=8;
            NSData *initial=readFile(root,image[@"input"]);if(initial.length!=w*h*8)die(@"tile attachment size");
            [storageImage replaceRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0 withBytes:initial.bytes bytesPerRow:w*8];
            MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture=storageImage;pass.colorAttachments[0].loadAction=MTLLoadActionLoad;pass.colorAttachments[0].storeAction=MTLStoreActionStore;
            pass.tileWidth=tw;pass.tileHeight=th;
            id<MTLRenderCommandEncoder> encoder=require([command renderCommandEncoderWithDescriptor:pass],@"tile encoder");
            [encoder setRenderPipelineState:pipeline];
            for(NSUInteger i=0;i<passes;i++)[encoder dispatchThreadsPerTile:MTLSizeMake(tw,th,1)];
            [encoder endEncoding];readback=buffers[test[@"output_slot"]];
        } else if ([test[@"kind"] isEqual:@"compute"]) {
            id<MTLFunction> fn = function(library, test[@"entry"], test[@"constants"]);
            id<MTLComputePipelineState> pipeline = nil;
            if ([test[@"linked"] count]) {
                // #105 N4: visible functions the kernel references, as RenderBox links IconRendering's: a function of
                // another library renamed to the symbol by specializedName, among the private linked functions.
                NSMutableArray *privateFunctions = [NSMutableArray array];
                for (NSDictionary *l in test[@"linked"]) {
                    NSURL *lurl = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:l[@"library"]]];
                    id<MTLLibrary> ll = require([device newLibraryWithURL:lurl error:&error], error.localizedDescription ?: @"cannot load linked library");
                    MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
                    fd.name = l[@"function"]; if (![l[@"symbol"] isEqual:l[@"function"]]) fd.specializedName = l[@"symbol"];
                    [privateFunctions addObject:require([ll newFunctionWithDescriptor:fd error:&error], error.localizedDescription ?: @"linked function")];
                }
                MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
                cd.computeFunction = fn;
                MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions]; lf.privateFunctions = privateFunctions; cd.linkedFunctions = lf;
                pipeline = [device newComputePipelineStateWithDescriptor:cd options:MTLPipelineOptionNone reflection:nil error:&error];
            } else pipeline = [device newComputePipelineStateWithFunction:fn error:&error];
            require(pipeline, error.localizedDescription ?: @"compute pipeline");
            id<MTLComputeCommandEncoder> encoder = require([command computeCommandEncoder], @"compute encoder");
            [encoder setComputePipelineState:pipeline];
            for (NSNumber *slot in buffers) [encoder setBuffer:buffers[slot] offset:0 atIndex:slot.unsignedIntegerValue];
            NSDictionary *image=test[@"storage_image"];
            if(image) {
                MTLPixelFormat storageFormat=MTLPixelFormatInvalid;
                if([image[@"format"] isEqual:@"rgba16float"]){storageFormat=MTLPixelFormatRGBA16Float;storageBpp=8;}
                else if([image[@"format"] isEqual:@"rgba32float"]){storageFormat=MTLPixelFormatRGBA32Float;storageBpp=16;}
                else if([image[@"format"] isEqual:@"rgba8unorm"]){storageFormat=MTLPixelFormatRGBA8Unorm;storageBpp=4;}
                else die(@"compute storage image format");
                NSUInteger w=[image[@"width"] unsignedIntegerValue],h=[image[@"height"] unsignedIntegerValue];
                MTLTextureDescriptor *desc=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:storageFormat width:w height:h mipmapped:NO];
                NSMutableArray *inputs=[NSMutableArray arrayWithObject:image[@"input"]];
                if(image[@"mip_inputs"])[inputs addObjectsFromArray:image[@"mip_inputs"]];
                NSUInteger maxLevels=1;for(NSUInteger size=MAX(w,h);size>1;size>>=1)maxLevels++;
                if(!w || !h || inputs.count>maxLevels)die(@"compute storage mip count");
                desc.mipmapLevelCount=inputs.count;desc.storageMode=MTLStorageModeShared;desc.usage=MTLTextureUsageShaderWrite;
                storageImage=require([device newTextureWithDescriptor:desc],@"compute storage image");
                for(NSUInteger level=0;level<inputs.count;level++) {
                    NSUInteger lw=MAX(1,w>>level),lh=MAX(1,h>>level);
                    NSData *bytes=readFile(root,inputs[level]);if(bytes.length!=lw*lh*storageBpp)die(@"compute storage image extent");
                    [storageImage replaceRegion:MTLRegionMake2D(0,0,lw,lh) mipmapLevel:level withBytes:bytes.bytes bytesPerRow:lw*storageBpp];
                }
                [encoder setTexture:storageImage atIndex:[image[@"slot"] unsignedIntegerValue]];
            }
            bindSampled(device,root,test,^(id<MTLTexture> t,NSUInteger i){[encoder setTexture:t atIndex:i];},
                        ^(id<MTLSamplerState> t,NSUInteger i){[encoder setSamplerState:t atIndex:i];});
            if(test[@"imageblock"]) {
                NSDictionary *block=test[@"imageblock"];
                NSUInteger width=[block[@"width"] unsignedIntegerValue],height=[block[@"height"] unsignedIntegerValue];
                if(!width || !height)die(@"imageblock extent");
                [encoder setImageblockWidth:width height:height];
            }
            NSUInteger threads = [test[@"threads"] unsignedIntegerValue];
            NSUInteger group = [test[@"group"] unsignedIntegerValue];
            if (group > pipeline.maxTotalThreadsPerThreadgroup) die(@"threadgroup too large");
            [encoder dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(group, 1, 1)];
            [encoder endEncoding];
            readback = buffers[test[@"output_slot"]];
        } else if ([test[@"kind"] isEqual:@"render"]) {
            NSUInteger width = [test[@"width"] unsignedIntegerValue], height = [test[@"height"] unsignedIntegerValue];
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            id<MTLLibrary> vertexLibrary = library;
            if (test[@"vertex_library"]) {
                NSURL *vertexURL = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:test[@"vertex_library"]]];
                vertexLibrary = require([device newLibraryWithURL:vertexURL error:&error], error.localizedDescription ?: @"cannot load vertex library");
            }
            pd.vertexFunction = function(vertexLibrary, test[@"vertex"], @{});
            pd.fragmentFunction = function(library, test[@"fragment"], @{});
            MTLPixelFormat targetFormat=[test[@"format"] isEqual:@"rgba16float"]?MTLPixelFormatRGBA16Float:[test[@"format"] isEqual:@"bgra8unorm"]?MTLPixelFormatBGRA8Unorm:MTLPixelFormatRGBA8Unorm;
            NSUInteger primaryBpp=targetFormat==MTLPixelFormatRGBA16Float?8:4;
            pd.colorAttachments[0].pixelFormat = targetFormat;
            if([test[@"blend"] boolValue]) {
                NSDictionary *state=require(test[@"blend_state"], @"blend_state");
                NSArray *factors=@[@"zero",@"one",@"src_color",@"one_minus_src_color",@"dst_color",@"one_minus_dst_color",@"src_alpha",@"one_minus_src_alpha",@"dst_alpha",@"one_minus_dst_alpha"];
                const MTLBlendFactor values[]={MTLBlendFactorZero,MTLBlendFactorOne,MTLBlendFactorSourceColor,MTLBlendFactorOneMinusSourceColor,
                  MTLBlendFactorDestinationColor,MTLBlendFactorOneMinusDestinationColor,MTLBlendFactorSourceAlpha,MTLBlendFactorOneMinusSourceAlpha,MTLBlendFactorDestinationAlpha,MTLBlendFactorOneMinusDestinationAlpha};
                NSArray *ops=@[@"add",@"subtract",@"reverse_subtract",@"min",@"max"];
                const MTLBlendOperation operations[]={MTLBlendOperationAdd,MTLBlendOperationSubtract,MTLBlendOperationReverseSubtract,MTLBlendOperationMin,MTLBlendOperationMax};
                NSUInteger sr=[factors indexOfObject:state[@"src_rgb"]],dr=[factors indexOfObject:state[@"dst_rgb"]];
                NSUInteger sa=[factors indexOfObject:state[@"src_alpha"]],da=[factors indexOfObject:state[@"dst_alpha"]];
                NSUInteger ro=[ops indexOfObject:state[@"rgb_op"]],ao=[ops indexOfObject:state[@"alpha_op"]];
                if(sr==NSNotFound || dr==NSNotFound || sa==NSNotFound || da==NSNotFound || ro==NSNotFound || ao==NSNotFound)abort();
                MTLRenderPipelineColorAttachmentDescriptor *a=pd.colorAttachments[0];a.blendingEnabled=YES;
                a.sourceRGBBlendFactor=values[sr];a.destinationRGBBlendFactor=values[dr];a.rgbBlendOperation=operations[ro];
                a.sourceAlphaBlendFactor=values[sa];a.destinationAlphaBlendFactor=values[da];a.alphaBlendOperation=operations[ao];
            }
            if ([test[@"vertex_layout"] isEqual:@"skylight_color"]) {
                MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
                vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0;
                vd.attributes[0].bufferIndex = 0;
                vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 16;
                vd.attributes[1].bufferIndex = 0; vd.layouts[0].stride = 24;
                pd.vertexDescriptor = vd;
            }
            NSDictionary *aux=test[@"auxiliary_target"];
            if(aux){if([aux[@"index"] unsignedIntegerValue]!=1 || ![aux[@"format"] isEqual:@"rgba16float"])die(@"auxiliary target contract");pd.colorAttachments[1].pixelFormat=MTLPixelFormatRGBA16Float;
                NSUInteger mask=aux[@"write_mask"]?[aux[@"write_mask"] unsignedIntegerValue]:15;if(mask>15)die(@"auxiliary write mask range");
                pd.colorAttachments[1].writeMask=((mask&1)?MTLColorWriteMaskRed:0)|((mask&2)?MTLColorWriteMaskGreen:0)|((mask&4)?MTLColorWriteMaskBlue:0)|((mask&8)?MTLColorWriteMaskAlpha:0);}
            NSDictionary *scalar=test[@"scalar_target"];
            if(scalar){if(!aux || [scalar[@"index"] unsignedIntegerValue]!=2 || ![scalar[@"format"] isEqual:@"r32float"])die(@"scalar target contract");
                NSUInteger mask=scalar[@"write_mask"]?[scalar[@"write_mask"] unsignedIntegerValue]:1;if(mask>1)die(@"scalar write mask");
                pd.colorAttachments[2].pixelFormat=MTLPixelFormatR32Float;pd.colorAttachments[2].writeMask=mask?MTLColorWriteMaskRed:MTLColorWriteMaskNone;}
            id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pd error:&error];
            require(pipeline, error.localizedDescription ?: @"render pipeline");
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:targetFormat
                                      width:width height:height mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModePrivate;
            id<MTLTexture> target = require([device newTextureWithDescriptor:td], @"render target");
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            NSArray *clear=test[@"clear_color"];
            pass.colorAttachments[0].clearColor = clear ? MTLClearColorMake([clear[0] doubleValue], [clear[1] doubleValue], [clear[2] doubleValue], [clear[3] doubleValue]) : MTLClearColorMake(0, 0, 0, 0);
            if(test[@"initial_target"]){NSData *data=readFile(root,test[@"initial_target"]);if(data.length!=width*height*primaryBpp)die(@"initial target extent");
                id<MTLBuffer> upload=require([device newBufferWithBytes:data.bytes length:data.length options:MTLResourceStorageModeShared],@"primary upload");
                id<MTLBlitCommandEncoder> blit=require([command blitCommandEncoder],@"primary upload encoder");
                [blit copyFromBuffer:upload sourceOffset:0 sourceBytesPerRow:width*primaryBpp sourceBytesPerImage:width*height*primaryBpp sourceSize:MTLSizeMake(width,height,1)
                     toTexture:target destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];[blit endEncoding];
                pass.colorAttachments[0].loadAction=MTLLoadActionLoad;}
            id<MTLTexture> auxiliary=nil;
            if(aux){td.pixelFormat=MTLPixelFormatRGBA16Float;auxiliary=require([device newTextureWithDescriptor:td],@"auxiliary target");
                pass.colorAttachments[1].texture=auxiliary;pass.colorAttachments[1].loadAction=MTLLoadActionClear;pass.colorAttachments[1].storeAction=MTLStoreActionStore;
                pass.colorAttachments[1].clearColor=MTLClearColorMake(0,0,0,0);
                if(aux[@"input"]){NSData *data=readFile(root,aux[@"input"]);if(data.length!=width*height*8)die(@"auxiliary input extent");
                    id<MTLBuffer> upload=require([device newBufferWithBytes:data.bytes length:data.length options:MTLResourceStorageModeShared],@"auxiliary upload");
                    id<MTLBlitCommandEncoder> blit=require([command blitCommandEncoder],@"auxiliary upload encoder");
                    [blit copyFromBuffer:upload sourceOffset:0 sourceBytesPerRow:width*8 sourceBytesPerImage:width*height*8 sourceSize:MTLSizeMake(width,height,1)
                         toTexture:auxiliary destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];[blit endEncoding];
                    pass.colorAttachments[1].loadAction=MTLLoadActionLoad;}}
            id<MTLTexture> scalarTexture=nil;
            if(scalar){td.pixelFormat=MTLPixelFormatR32Float;scalarTexture=require([device newTextureWithDescriptor:td],@"scalarTexture target");
                pass.colorAttachments[2].texture=scalarTexture;pass.colorAttachments[2].loadAction=MTLLoadActionClear;pass.colorAttachments[2].storeAction=MTLStoreActionStore;
                pass.colorAttachments[2].clearColor=MTLClearColorMake(0,0,0,0);
                if(scalar[@"input"]){NSData *data=readFile(root,scalar[@"input"]);if(data.length!=width*height*4)die(@"scalarTexture input extent");
                    id<MTLBuffer> upload=require([device newBufferWithBytes:data.bytes length:data.length options:MTLResourceStorageModeShared],@"scalarTexture upload");
                    id<MTLBlitCommandEncoder> blit=require([command blitCommandEncoder],@"scalarTexture upload encoder");
                    [blit copyFromBuffer:upload sourceOffset:0 sourceBytesPerRow:width*4 sourceBytesPerImage:width*height*4 sourceSize:MTLSizeMake(width,height,1)
                         toTexture:scalarTexture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];[blit endEncoding];
                    pass.colorAttachments[2].loadAction=MTLLoadActionLoad;}}
            id<MTLRenderCommandEncoder> encoder = require([command renderCommandEncoderWithDescriptor:pass], @"render encoder");
            [encoder setRenderPipelineState:pipeline];
            NSArray *scissor=test[@"scissor"];if(scissor){
                if(scissor.count!=4)die(@"scissor shape");
                MTLScissorRect rect={[scissor[0] unsignedIntegerValue],[scissor[1] unsignedIntegerValue],[scissor[2] unsignedIntegerValue],[scissor[3] unsignedIntegerValue]};
                if(rect.x>width || rect.y>height || rect.width>width-rect.x || rect.height>height-rect.y)die(@"scissor extent");
                [encoder setScissorRect:rect];}

            for (NSNumber *slot in buffers) {[encoder setVertexBuffer:buffers[slot] offset:0 atIndex:slot.unsignedIntegerValue];[encoder setFragmentBuffer:buffers[slot] offset:0 atIndex:slot.unsignedIntegerValue];}
            bindSampled(device,root,test,^(id<MTLTexture> t,NSUInteger i){[encoder setFragmentTexture:t atIndex:i];},
                        ^(id<MTLSamplerState> t,NSUInteger i){[encoder setFragmentSamplerState:t atIndex:i];});
            NSUInteger draws=test[@"draw_count"] ? [test[@"draw_count"] unsignedIntegerValue] : 1;
            for(NSUInteger i=0;i<draws;i++) [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:[test[@"vertex_count"] unsignedIntegerValue]];
            [encoder endEncoding];
            readback = require([device newBufferWithLength:width*height*(primaryBpp+(aux?8:0)+(scalar?4:0)) options:MTLResourceStorageModeShared], @"readback");
            id<MTLBlitCommandEncoder> blit = require([command blitCommandEncoder], @"blit encoder");
            [blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                      sourceSize:MTLSizeMake(width,height,1) toBuffer:readback destinationOffset:0
                      destinationBytesPerRow:width*primaryBpp destinationBytesPerImage:width*height*primaryBpp];
            if(aux){if((width*height*primaryBpp)%256)die(@"auxiliary readback requires aligned primary byte extent");
                [blit copyFromTexture:auxiliary sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(width,height,1)
                    toBuffer:readback destinationOffset:width*height*primaryBpp destinationBytesPerRow:width*8 destinationBytesPerImage:width*height*8];}
            if(scalar){if((width*height*(primaryBpp+8))%256)die(@"scalar readback alignment");
                [blit copyFromTexture:scalarTexture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(width,height,1)
                    toBuffer:readback destinationOffset:width*height*(primaryBpp+8) destinationBytesPerRow:width*4 destinationBytesPerImage:width*height*4];}
            [blit endEncoding];
        } else die(@"unknown case kind");
        [command commit]; [command waitUntilCompleted];
        if (command.status != MTLCommandBufferStatusCompleted) die(command.error.localizedDescription ?: @"GPU execution failed");
        require(readback, @"missing output buffer");
        NSData *actual = [NSData dataWithBytes:readback.contents length:readback.length];
        if(storageImage) {
            NSMutableData *pixels=[NSMutableData data];
            for(NSUInteger level=0;level<storageImage.mipmapLevelCount;level++) {
                NSUInteger w=MAX(1,storageImage.width>>level),h=MAX(1,storageImage.height>>level),offset=pixels.length;
                [pixels increaseLengthBy:w*h*storageBpp];
                [storageImage getBytes:(uint8_t *)pixels.mutableBytes+offset bytesPerRow:w*storageBpp
                           fromRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:level];
            }
            actual=pixels;
        }
        NSString *path = [root stringByAppendingPathComponent:[NSString stringWithFormat:@"outputs/%@.bin", name]];
        if (![actual writeToFile:path options:NSDataWritingAtomic error:&error]) die(error.localizedDescription);
        [results addObject:@{@"id":name, @"completed":@YES, @"bytes":@(actual.length)}];
    }
    NSDictionary *report = @{@"device":device.name, @"registry_id":@(device.registryID),
                             @"unified_memory":@(device.hasUnifiedMemory), @"cases":results};
    NSData *json = [NSJSONSerialization dataWithJSONObject:report options:NSJSONWritingPrettyPrinted error:&error];
    if (![json writeToFile:[root stringByAppendingPathComponent:@"native.json"] options:NSDataWritingAtomic error:&error]) die(error.localizedDescription);
    return 0;
} }
