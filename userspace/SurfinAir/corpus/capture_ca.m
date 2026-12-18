// Process-local Core Animation pipeline inventory. No WindowServer injection.
// Build without ARC: interposed new/copy methods preserve their original ownership.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <ImageIO/ImageIO.h>
#import <objc/runtime.h>
#import <dispatch/dispatch.h>
#include <dlfcn.h>
#include <math.h>
#include <stdatomic.h>
#include <unistd.h>

static NSMutableArray *pipelines;
static NSString *scene;

// #105 N3.5 physical display transitions (--display-transitions): the main display is switched to another
// mode with the same pixel size and refresh rate (a backing-scale change, no panel modeset) and back, and each
// scene renders with the display's colour space and backing scale as they are after the switch. The switch
// is made for this process only (kCGConfigureForAppOnly): the system restores the mode when the process exits.
static NSDictionary *modeRecord(CGDisplayModeRef m) {
    return @{ @"width":@(CGDisplayModeGetWidth(m)),@"height":@(CGDisplayModeGetHeight(m)),@"pixel_width":@(CGDisplayModeGetPixelWidth(m)),
              @"pixel_height":@(CGDisplayModeGetPixelHeight(m)),@"refresh_hz":@(CGDisplayModeGetRefreshRate(m)),@"io_mode_id":@(CGDisplayModeGetIODisplayModeID(m)) };
}
static NSArray *displayModes(CGDirectDisplayID display) {
    CFArrayRef all=CGDisplayCopyAllDisplayModes(display,(CFDictionaryRef)@{(id)kCGDisplayShowDuplicateLowResolutionModes:@YES});
    NSArray *modes=[(NSArray *)all copy];if(all)CFRelease(all);return [modes autorelease];
}
static CGDisplayModeRef alternateMode(CGDirectDisplayID display,CGDisplayModeRef current) {
    CGDisplayModeRef best=NULL;
    for(id item in displayModes(display)) {
        CGDisplayModeRef m=(CGDisplayModeRef)item;
        if(!CGDisplayModeIsUsableForDesktopGUI(m) || CGDisplayModeGetPixelWidth(m)!=CGDisplayModeGetPixelWidth(current) ||
           CGDisplayModeGetPixelHeight(m)!=CGDisplayModeGetPixelHeight(current) || CGDisplayModeGetRefreshRate(m)!=CGDisplayModeGetRefreshRate(current) ||
           CGDisplayModeGetWidth(m)==CGDisplayModeGetWidth(current))continue;
        long d=labs((long)CGDisplayModeGetWidth(m)-(long)CGDisplayModeGetWidth(current));
        if(!best || d<labs((long)CGDisplayModeGetWidth(best)-(long)CGDisplayModeGetWidth(current)))best=m;
    }
    return best;
}
static BOOL sameMode(CGDisplayModeRef a,CGDisplayModeRef b) {
    return CGDisplayModeGetIODisplayModeID(a)==CGDisplayModeGetIODisplayModeID(b) && CGDisplayModeGetWidth(a)==CGDisplayModeGetWidth(b) &&
           CGDisplayModeGetHeight(a)==CGDisplayModeGetHeight(b);
}
// Switch and wait until the display reports the mode, then let the reconfiguration settle for 1 s.
static double switchDisplayMode(CGDirectDisplayID display,CGDisplayModeRef mode) {
    uint64_t start=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);CGDisplayConfigRef config=NULL;
    if(CGBeginDisplayConfiguration(&config)!=kCGErrorSuccess) [NSException raise:@"capture" format:@"CGBeginDisplayConfiguration failed"];
    if(CGConfigureDisplayWithDisplayMode(config,display,mode,NULL)!=kCGErrorSuccess) {CGCancelDisplayConfiguration(config);[NSException raise:@"capture" format:@"CGConfigureDisplayWithDisplayMode failed"];}
    CGError done=CGCompleteDisplayConfiguration(config,kCGConfigureForAppOnly);
    if(done!=kCGErrorSuccess) [NSException raise:@"capture" format:@"CGCompleteDisplayConfiguration failed: %d",done];
    for(;;) {
        CGDisplayModeRef now=CGDisplayCopyDisplayMode(display);BOOL ok=now && sameMode(now,mode);CGDisplayModeRelease(now);
        if(ok)break;
        if(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-start>10*NSEC_PER_SEC) [NSException raise:@"capture" format:@"display did not report the requested mode within 10 s"];
        CFRunLoopRunInMode(kCFRunLoopDefaultMode,0.05,false);
    }
    CFRunLoopRunInMode(kCFRunLoopDefaultMode,1.0,false);
    return (clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-start)/1e6;
}
static char constantsKey, functionKey, sourceNameKey, pipelineRecordKey, computeRecordKey;
static dispatch_group_t pending;
// #362 run Z1: Core Animation draws a scene with its generic fc program and asks for the specialised program on
// its own queue (newFunctionWithDescriptor: then newRenderPipelineStateWithDescriptor:). On the SPIR-V route a cold
// specialised fragment takes 3.8 s, so that request ran past the last frame: run 1 exited inside it (its pipelines
// were never recorded and the next functions never reached the route's cache), run 2 wrote capture.json while
// PBGRABsovXb_Xh was inside its hook (recorded without created). Every function and pipeline hook counts here and
// holds `pending`; the capture ends only after `pending` is empty and no new call arrived for CREATION_QUIET_US.
static _Atomic unsigned long creationCalls;
#define CREATION_QUIET_US 1000000
#define CREATION_SETTLE_LIMIT_NS (60*NSEC_PER_SEC)
static NSMutableArray *missingHooks;   // "Class selector" the device's classes do not implement (nothing to record there)
static IMP setIndexOriginal, setNameOriginal, setRangeOriginal, resetOriginal, copyOriginal;
static IMP functionOriginal, functionDescriptorOriginal, pipelineOriginal, pipelineReflectionOriginal;
// #256: a driver may implement one pipeline-creation entry point through another (the BigSurf plugin's
// newRenderPipelineStateWithDescriptor:options:reflection:error: calls newRenderPipelineStateWithDescriptor:error:,
// NVMTLDevice.m:2093-2102, and its compute variants do the same, :2155-2157, :2199-2212, :2228-2230). The plain hooks
// forward to the reflection original, so on such a driver the hooks re-entered each other until the stack overflowed.
// Only the outermost hooked call records; an inner call goes straight to its own original.
static _Thread_local unsigned pipelineHookDepth;

static NSUInteger typeSize(MTLDataType type) {
    switch (type) {
    case MTLDataTypeBool: case MTLDataTypeChar: case MTLDataTypeUChar: return 1;
    case MTLDataTypeChar2: case MTLDataTypeUChar2: case MTLDataTypeShort: case MTLDataTypeUShort: case MTLDataTypeHalf: return 2;
    case MTLDataTypeChar4: case MTLDataTypeUChar4: case MTLDataTypeShort2: case MTLDataTypeUShort2:
    case MTLDataTypeHalf2: case MTLDataTypeInt: case MTLDataTypeUInt: case MTLDataTypeFloat: return 4;
    case MTLDataTypeShort4: case MTLDataTypeUShort4: case MTLDataTypeHalf4: case MTLDataTypeInt2:
    case MTLDataTypeUInt2: case MTLDataTypeFloat2: return 8;
    case MTLDataTypeInt4: case MTLDataTypeUInt4: case MTLDataTypeFloat4: return 16;
    default: return 0;
    }
}

static NSDictionary *constantRecord(const void *value, MTLDataType type) {
    NSUInteger size=typeSize(type);
    if (!size) return @{ @"type": @(type), @"capture_error": @"unhandled constant type/stride" };
    const unsigned char *bytes=value;
    NSMutableString *hex=[NSMutableString string];
    for (NSUInteger i=0;i<size;i++) [hex appendFormat:@"%02x",bytes[i]];
    return @{ @"type": @(type), @"bytes_hex": hex, @"byte_order": @"little" };
}
static NSMutableDictionary *constantMap(id object) {
    if(!object)return nil; // Unspecialized descriptors legitimately have no values object.
    NSMutableDictionary *map=objc_getAssociatedObject(object,&constantsKey);
    if (!map) {map=[NSMutableDictionary dictionary];objc_setAssociatedObject(object,&constantsKey,map,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
    return map;
}
static void setIndex(id object,SEL cmd,const void *value,MTLDataType type,NSUInteger index) {
    @synchronized(object) {constantMap(object)[[NSString stringWithFormat:@"index:%lu",index]]=constantRecord(value,type);}
    ((void(*)(id,SEL,const void *,MTLDataType,NSUInteger))setIndexOriginal)(object,cmd,value,type,index);
}
static void setName(id object,SEL cmd,const void *value,MTLDataType type,NSString *name) {
    @synchronized(object) {constantMap(object)[[@"name:" stringByAppendingString:name]]=constantRecord(value,type);}
    ((void(*)(id,SEL,const void *,MTLDataType,NSString *))setNameOriginal)(object,cmd,value,type,name);
}
static void setRange(id object,SEL cmd,const void *values,MTLDataType type,NSRange range) {
    NSUInteger stride=typeSize(type);
    @synchronized(object) {
        if (!stride) constantMap(object)[@"range_capture_error"]=@{ @"type": @(type), @"start": @(range.location), @"count": @(range.length) };
        else for(NSUInteger i=0;i<range.length;i++) constantMap(object)[[NSString stringWithFormat:@"index:%lu",range.location+i]]=constantRecord((const char *)values+i*stride,type);
    }
    ((void(*)(id,SEL,const void *,MTLDataType,NSRange))setRangeOriginal)(object,cmd,values,type,range);
}
static void reset(id object,SEL cmd) {
    @synchronized(object) {[constantMap(object) removeAllObjects];}
    ((void(*)(id,SEL))resetOriginal)(object,cmd);
}
static id copyValues(id object,SEL cmd,NSZone *zone) {
    id result=((id(*)(id,SEL,NSZone *))copyOriginal)(object,cmd,zone);
    @synchronized(object) {objc_setAssociatedObject(result,&constantsKey,[[constantMap(object) mutableCopy] autorelease],OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
    return result;
}
static id function(id library,SEL cmd,NSString *name,MTLFunctionConstantValues *values,NSError **error) {
    NSDictionary *snapshot;
    atomic_fetch_add(&creationCalls,1);dispatch_group_enter(pending);
    @synchronized(values) {snapshot=[[constantMap(values) copy] autorelease];}
    id result=((id(*)(id,SEL,NSString *,id,NSError **))functionOriginal)(library,cmd,name,values,error);
    if (result) {
        objc_setAssociatedObject(result,&functionKey,snapshot,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        objc_setAssociatedObject(result,&sourceNameKey,name,OBJC_ASSOCIATION_COPY_NONATOMIC);
    }
    dispatch_group_leave(pending);return result;
}
static id functionDescriptor(id library,SEL cmd,MTLFunctionDescriptor *descriptor,NSError **error) {
    MTLFunctionConstantValues *values=descriptor.constantValues;
    NSDictionary *snapshot;
    atomic_fetch_add(&creationCalls,1);dispatch_group_enter(pending);
    @synchronized(values) {snapshot=[[constantMap(values) copy] autorelease];}
    id result=((id(*)(id,SEL,id,NSError **))functionDescriptorOriginal)(library,cmd,descriptor,error);
    if(result) {
        objc_setAssociatedObject(result,&functionKey,snapshot,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        objc_setAssociatedObject(result,&sourceNameKey,descriptor.name,OBJC_ASSOCIATION_COPY_NONATOMIC);
    }
    dispatch_group_leave(pending);return result;
}
static NSDictionary *functionRecord(id<MTLFunction> function) {
    if (!function) return @{};
    NSMutableArray *declared=[NSMutableArray array];
    for (NSString *name in function.functionConstantsDictionary) {
        MTLFunctionConstant *constant=function.functionConstantsDictionary[name];
        [declared addObject:@{ @"name":name,@"index":@(constant.index),@"type":@(constant.type),@"required":@(constant.required) }];
    }
    NSDictionary *values=objc_getAssociatedObject(function,&functionKey);
    return @{ @"name":function.name,@"source_name":objc_getAssociatedObject(function,&sourceNameKey)?:function.name,
              @"declared_constants":declared,@"captured_constants":values?:@{},
              @"specialization_observed":@(values!=nil) };
}
static NSMutableDictionary *pipelineRecord(MTLRenderPipelineDescriptor *descriptor) {
    NSMutableArray *attachments=[NSMutableArray array],*attributes=[NSMutableArray array],*layouts=[NSMutableArray array];
    for(NSUInteger i=0;i<8;i++) {
        MTLRenderPipelineColorAttachmentDescriptor *a=descriptor.colorAttachments[i];
        if(a.pixelFormat==MTLPixelFormatInvalid)continue;
        [attachments addObject:@{ @"index":@(i),@"format":@(a.pixelFormat),@"blend":@(a.blendingEnabled),
          @"rgb_op":@(a.rgbBlendOperation),@"alpha_op":@(a.alphaBlendOperation),@"src_rgb":@(a.sourceRGBBlendFactor),
          @"dst_rgb":@(a.destinationRGBBlendFactor),@"src_alpha":@(a.sourceAlphaBlendFactor),
          @"dst_alpha":@(a.destinationAlphaBlendFactor),@"write_mask":@(a.writeMask) }];
    }
    if(descriptor.vertexDescriptor) for(NSUInteger i=0;i<31;i++) {
        MTLVertexAttributeDescriptor *a=descriptor.vertexDescriptor.attributes[i];
        if(a.format!=MTLVertexFormatInvalid) [attributes addObject:@{ @"index":@(i),@"format":@(a.format),@"offset":@(a.offset),@"buffer":@(a.bufferIndex) }];
        MTLVertexBufferLayoutDescriptor *l=descriptor.vertexDescriptor.layouts[i];
        if(l.stride) [layouts addObject:@{ @"index":@(i),@"stride":@(l.stride),@"step_function":@(l.stepFunction),@"step_rate":@(l.stepRate) }];
    }
    NSMutableDictionary *record=[@{ @"scene":scene?:@"setup",@"label":descriptor.label?:@"",
        @"vertex":functionRecord(descriptor.vertexFunction),@"fragment":functionRecord(descriptor.fragmentFunction),
        @"attachments":attachments,@"attributes":attributes,@"layouts":layouts,@"samples":@(descriptor.rasterSampleCount),
        @"depth_format":@(descriptor.depthAttachmentPixelFormat),@"stencil_format":@(descriptor.stencilAttachmentPixelFormat),
        @"alpha_to_coverage":@(descriptor.alphaToCoverageEnabled) } mutableCopy];
    @synchronized(pipelines) {record[@"id"]=@(pipelines.count);[pipelines addObject:record];}
    return [record autorelease];
}
static NSArray *bindingRecords(NSArray<id<MTLBinding>> *bindings) {
    NSMutableArray *records=[NSMutableArray array];
    for(id<MTLBinding> binding in bindings) {
        NSMutableDictionary *record=[@{@"name":binding.name,@"index":@(binding.index),@"type":@(binding.type),@"access":@(binding.access),@"used":@(binding.used)} mutableCopy];
        if(binding.type==MTLBindingTypeTexture){id<MTLTextureBinding> texture=(id)binding;record[@"array_length"]=@(texture.arrayLength);record[@"texture_type"]=@(texture.textureType);}
        [records addObject:record];[record release];
    }
    return records;
}
static void captureReflection(NSMutableDictionary *record,MTLRenderPipelineReflection *reflection) {
    record[@"binding_reflection_observed"]=@(reflection!=nil);
    if(reflection)record[@"bindings"]=@[bindingRecords(reflection.vertexBindings),bindingRecords(reflection.fragmentBindings)];
}
static id pipeline(id device,SEL cmd,MTLRenderPipelineDescriptor *descriptor,NSError **error) {
    if(pipelineHookDepth)return ((id(*)(id,SEL,id,NSError **))pipelineOriginal)(device,cmd,descriptor,error);
    atomic_fetch_add(&creationCalls,1);dispatch_group_enter(pending);
    NSMutableDictionary *record=pipelineRecord(descriptor);
    MTLRenderPipelineReflection *reflection=nil;
    pipelineHookDepth++;
    id result=((id(*)(id,SEL,id,MTLPipelineOption,MTLAutoreleasedRenderPipelineReflection *,NSError **))pipelineReflectionOriginal)(device,@selector(newRenderPipelineStateWithDescriptor:options:reflection:error:),descriptor,MTLPipelineOptionBindingInfo,&reflection,error);
    pipelineHookDepth--;
    captureReflection(record,reflection);
    @synchronized(pipelines) {record[@"created"]=@(result!=nil);if(!result)record[@"error"]=(error && *error)?(*error).description:@"pipeline failed";}
    if(result)objc_setAssociatedObject(result,&pipelineRecordKey,record,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    dispatch_group_leave(pending);return result;
}
static id pipelineReflection(id device,SEL cmd,MTLRenderPipelineDescriptor *descriptor,MTLPipelineOption options,MTLAutoreleasedRenderPipelineReflection *reflection,NSError **error) {
    if(pipelineHookDepth)return ((id(*)(id,SEL,id,MTLPipelineOption,MTLAutoreleasedRenderPipelineReflection *,NSError **))pipelineReflectionOriginal)(device,cmd,descriptor,options,reflection,error);
    atomic_fetch_add(&creationCalls,1);dispatch_group_enter(pending);
    NSMutableDictionary *record=pipelineRecord(descriptor);
    MTLRenderPipelineReflection *observed=nil;
    pipelineHookDepth++;
    id result=((id(*)(id,SEL,id,MTLPipelineOption,MTLAutoreleasedRenderPipelineReflection *,NSError **))pipelineReflectionOriginal)(device,cmd,descriptor,options|MTLPipelineOptionBindingInfo,&observed,error);
    pipelineHookDepth--;
    if(reflection)*reflection=observed;captureReflection(record,observed);
    @synchronized(pipelines) {record[@"created"]=@(result!=nil);if(!result)record[@"error"]=(error && *error)?(*error).description:@"pipeline failed";}
    if(result)objc_setAssociatedObject(result,&pipelineRecordKey,record,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    dispatch_group_leave(pending);return result;
}
static IMP hook(Class cls,SEL selector,IMP replacement) {
    Method method=class_getInstanceMethod(cls,selector);
    if(!method) {
        // A device without the entry point (the BigSurf plugin has no tile pipelines) cannot be called through it.
        if(!missingHooks) missingHooks=[NSMutableArray new];
        [missingHooks addObject:[NSString stringWithFormat:@"%@ %@",NSStringFromClass(cls),NSStringFromSelector(selector)]];
        return NULL;
    }
    return method_setImplementation(method,replacement);
}
#include "capture_draws.h"
#include "capture_compute.h"

static void writeJSON(id object,NSString *path) {
    NSError *error=nil;
    NSData *data=[NSJSONSerialization dataWithJSONObject:object options:NSJSONWritingPrettyPrinted|NSJSONWritingSortedKeys error:&error];
    if(!data || ![data writeToFile:path options:NSDataWritingAtomic error:&error]) [NSException raise:@"capture" format:@"JSON: %@",error];
}

int main(int argc,char **argv) {@autoreleasepool {
    @try {
        if(argc==2 && !strcmp(argv[1],"--display-plan")) {
            // What --display-transitions would do, without switching anything.
            CGDirectDisplayID display=CGMainDisplayID();CGDisplayModeRef current=CGDisplayCopyDisplayMode(display);
            if(!current) {fprintf(stderr,"capture: no main display mode (not in the GUI session?)\n");return 4;}
            CGDisplayModeRef alternate=alternateMode(display,current);NSMutableArray *all=[NSMutableArray array];
            for(id m in displayModes(display))[all addObject:modeRecord((CGDisplayModeRef)m)];
            NSData *json=[NSJSONSerialization dataWithJSONObject:@{ @"display":@(display),@"current":modeRecord(current),
                @"alternate":alternate?modeRecord(alternate):[NSNull null],@"modes":all } options:NSJSONWritingSortedKeys error:NULL];
            fwrite(json.bytes,1,json.length,stdout);fputc('\n',stdout);CGDisplayModeRelease(current);return alternate?0:4;
        }
        if(argc<3 || argc>4 || (argc==4 && strcmp(argv[3],"--color-transitions") && strcmp(argv[3],"--blur") && strcmp(argv[3],"--kernel-scenes") && strcmp(argv[3],"--perspective-mixed") && strcmp(argv[3],"--display-transitions"))) {fprintf(stderr,"usage: capture-ca PROBE_METALLIB OUTPUT_DIR [--color-transitions|--blur|--kernel-scenes|--perspective-mixed|--display-transitions]\n       capture-ca --display-plan\n");return 2;}
        BOOL colorTransitions=argc==4 && !strcmp(argv[3],"--color-transitions"),blur=argc==4 && !strcmp(argv[3],"--blur"),kernelScenes=argc==4 && !strcmp(argv[3],"--kernel-scenes"),perspectiveMixed=argc==4 && !strcmp(argv[3],"--perspective-mixed"),displayTransitions=argc==4 && !strcmp(argv[3],"--display-transitions");
        CGDirectDisplayID display=CGMainDisplayID();CGDisplayModeRef originalMode=NULL,switchedMode=NULL;
        if(displayTransitions) {
            originalMode=CGDisplayCopyDisplayMode(display);
            if(!originalMode) [NSException raise:@"capture" format:@"no main display mode (run in the logged-in GUI session)"];
            switchedMode=alternateMode(display,originalMode);
            if(!switchedMode) [NSException raise:@"capture" format:@"no other mode with the same pixel size and refresh rate (see --display-plan)"];
        }
        NSString *out=[NSString stringWithUTF8String:argv[2]];
        if([[NSFileManager defaultManager] fileExistsAtPath:out]) [NSException raise:@"capture" format:@"output already exists"];
        [[NSFileManager defaultManager] createDirectoryAtPath:out withIntermediateDirectories:YES attributes:nil error:nil];
        id<MTLDevice> device=MTLCreateSystemDefaultDevice();NSError *error=nil;
        id<MTLLibrary> library=[device newLibraryWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[1]]] error:&error];
        if(!device || !library) [NSException raise:@"capture" format:@"Metal setup: %@",error];
        pipelines=[NSMutableArray new];pending=dispatch_group_create();
        Class constants=object_getClass([MTLFunctionConstantValues new]);
        setIndexOriginal=hook(constants,@selector(setConstantValue:type:atIndex:),(IMP)setIndex);
        setNameOriginal=hook(constants,@selector(setConstantValue:type:withName:),(IMP)setName);
        setRangeOriginal=hook(constants,@selector(setConstantValues:type:withRange:),(IMP)setRange);
        resetOriginal=hook(constants,@selector(reset),(IMP)reset);
        copyOriginal=hook(constants,@selector(copyWithZone:),(IMP)copyValues);
        functionOriginal=hook(object_getClass(library),@selector(newFunctionWithName:constantValues:error:),(IMP)function);
        functionDescriptorOriginal=hook(object_getClass(library),@selector(newFunctionWithDescriptor:error:),(IMP)functionDescriptor);
        pipelineOriginal=hook(object_getClass(device),@selector(newRenderPipelineStateWithDescriptor:error:),(IMP)pipeline);
        pipelineReflectionOriginal=hook(object_getClass(device),@selector(newRenderPipelineStateWithDescriptor:options:reflection:error:),(IMP)pipelineReflection);
        id<MTLCommandQueue> queue=[device newCommandQueue];
        MTLTextureDescriptor *desc=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:128 mipmapped:NO];
        desc.storageMode=MTLStorageModeShared;desc.usage=MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead;
        id<MTLTexture> target=[device newTextureWithDescriptor:desc];
        installComputeCapture(device,queue,target);
        installDrawCapture(queue,target,out);
        NSDictionary *resourceProbe=probeResourceCapture(queue,target);
        CARenderer *renderer=[CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue:queue}];
        renderer.bounds=CGRectMake(0,0,256,128);
        NSMutableArray *frames=[NSMutableArray array];
        NSArray *scenes=displayTransitions ? @[@"display-start",@"display-switched",@"display-return"] : colorTransitions ? @[@"color-srgb-start",@"color-display-p3",@"color-srgb-return"] : blur ? @[@"solid",@"blur-filter",@"blur-background"] : kernelScenes ? @[@"solid",@"blur-radii",@"backdrop",@"variable-blur"] : perspectiveMixed ? @[@"solid",@"perspective",@"perspective-mixed"] : @[@"solid",@"rounded-shadow",@"gradient-text",@"transformed",@"scroll-start",@"scroll-end",@"animation-start",@"animation-mid",@"animation-end",@"text-scale-1x",@"text-scale-2x",@"perspective"];
        for(NSString *name in scenes) {
            scene=name;
            NSString *outputColorSpace=@"renderer-default";
            NSDictionary *displayRecord=nil;CGColorSpaceRef displaySpace=NULL;CGFloat displayScale=0;
            if(displayTransitions) {
                CGDisplayModeRef want=[name isEqual:@"display-switched"]?switchedMode:originalMode;
                CGDisplayModeRef now=CGDisplayCopyDisplayMode(display);BOOL already=now && sameMode(now,want);CGDisplayModeRelease(now);
                double switchMs=already?0:switchDisplayMode(display,want);
                displaySpace=CGDisplayCopyColorSpace(display);displayScale=(CGFloat)CGDisplayModeGetPixelWidth(want)/CGDisplayModeGetWidth(want);
                CFStringRef spaceName=CGColorSpaceCopyName(displaySpace);CFDataRef icc=CGColorSpaceCopyICCData(displaySpace);
                outputColorSpace=spaceName?[NSString stringWithString:(NSString *)spaceName]:[NSString stringWithFormat:@"display ICC profile, %lu bytes",icc?(unsigned long)CFDataGetLength(icc):0ul];
                if(spaceName)CFRelease(spaceName);if(icc)CFRelease(icc);
                renderer=[CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue:queue,kCARendererColorSpace:(id)displaySpace}];
                renderer.bounds=CGRectMake(0,0,256,128);
                displayRecord=@{ @"display":@(display),@"mode":modeRecord(want),@"backing_scale":@(displayScale),@"switch_ms":@(switchMs) };
            }
            if(colorTransitions) {
                BOOL p3=[name isEqual:@"color-display-p3"];
                CGColorSpaceRef outputSpace=CGColorSpaceCreateWithName(p3?kCGColorSpaceDisplayP3:kCGColorSpaceSRGB);
                renderer=[CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue:queue,kCARendererColorSpace:(id)outputSpace}];
                CGColorSpaceRelease(outputSpace);
                renderer.bounds=CGRectMake(0,0,256,128);
                outputColorSpace=p3?@"Display P3":@"sRGB";
            }
            [CATransaction begin];[CATransaction setDisableActions:YES];
            CALayer *root=[CALayer layer];root.frame=renderer.bounds;root.geometryFlipped=YES;root.backgroundColor=CGColorGetConstantColor(kCGColorBlack);
            CALayer *box=[CALayer layer];box.frame=CGRectMake(24,20,160,80);
            CGColorSpaceRef srgb=CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            const CGFloat redComponents[]={1,0,0,1};
            CGColorRef red=CGColorCreate(srgb,redComponents);CGColorSpaceRelease(srgb);box.backgroundColor=red;CGColorRelease(red);
            if([name isEqual:@"rounded-shadow"] || [name isEqual:@"gradient-text"]) {box.cornerRadius=16;box.opacity=0.7;box.shadowOpacity=0.8;box.shadowRadius=8;box.shadowOffset=CGSizeMake(12,-8);}
            [root addSublayer:box];
            if([name isEqual:@"blur-radii"]) {
                // One Gaussian layer per radius band: Core Animation picks a kernel width per band.
                [box removeFromSuperlayer];NSUInteger i=0;
                for(NSNumber *radius in @[@1,@2,@3,@5,@12,@16,@24,@32,@48,@64,@96]) {
                    CALayer *layer=[CALayer layer];layer.frame=CGRectMake(4+(i%6)*42,4+(i/6)*62,30,50);
                    CGColorRef yellow=CGColorCreateGenericRGB(1,1,0,1);layer.backgroundColor=yellow;CGColorRelease(yellow);
                    id gaussian=[NSClassFromString(@"CAFilter") performSelector:@selector(filterWithType:) withObject:@"gaussianBlur"];
                    [gaussian setValue:radius forKey:@"inputRadius"];layer.filters=@[gaussian];[root addSublayer:layer];i++;
                }
            }
            if([name isEqual:@"backdrop"] || [name isEqual:@"variable-blur"]) {
                id gaussian=[NSClassFromString(@"CAFilter") performSelector:@selector(filterWithType:) withObject:[name isEqual:@"backdrop"]?@"gaussianBlur":@"variableBlur"];
                if(!gaussian) [NSException raise:@"capture" format:@"blur filter unavailable"];
                [gaussian setValue:@8 forKey:@"inputRadius"];
                if([name isEqual:@"backdrop"]) {
                    // A backdrop layer (window vibrancy) blurs what lies behind it.
                    CALayer *backdrop=[NSClassFromString(@"CABackdropLayer") layer];backdrop.frame=CGRectMake(100,30,120,70);
                    [backdrop setValue:@YES forKey:@"enabled"];backdrop.filters=@[gaussian];[root addSublayer:backdrop];
                } else {
                    CGColorSpaceRef gray=CGColorSpaceCreateDeviceGray();CGContextRef mask=CGBitmapContextCreate(NULL,64,64,8,64,gray,kCGImageAlphaNone);
                    CGContextSetGrayFillColor(mask,1,1);CGContextFillRect(mask,CGRectMake(0,0,32,64));CGImageRef image=CGBitmapContextCreateImage(mask);
                    [gaussian setValue:(id)image forKey:@"inputMaskImage"];box.filters=@[gaussian];
                    CGImageRelease(image);CGContextRelease(mask);CGColorSpaceRelease(gray);
                }
            }
            if([name hasPrefix:@"blur-"] && ![name isEqual:@"blur-radii"]) {
                // Core Animation's own Gaussian blur filter, as used by window vibrancy/backdrops.
                id gaussian=[NSClassFromString(@"CAFilter") performSelector:@selector(filterWithType:) withObject:@"gaussianBlur"];
                if(!gaussian) [NSException raise:@"capture" format:@"gaussianBlur filter unavailable"];
                [gaussian setValue:@8 forKey:@"inputRadius"];
                if([name isEqual:@"blur-filter"]) box.filters=@[gaussian];
                else {CALayer *overlay=[CALayer layer];overlay.frame=CGRectMake(100,30,120,70);overlay.backgroundFilters=@[gaussian];[root addSublayer:overlay];}
            }
            if([name isEqual:@"gradient-text"]) {
                CAGradientLayer *gradient=[CAGradientLayer layer];gradient.frame=CGRectMake(90,25,130,75);
                CGColorRef green=CGColorCreateGenericRGB(0,1,0,0.8),blue=CGColorCreateGenericRGB(0,0,1,0.4);
                gradient.colors=@[(id)green,(id)blue];CGColorRelease(green);CGColorRelease(blue);[root addSublayer:gradient];
                CATextLayer *text=[CATextLayer layer];text.frame=CGRectMake(40,45,180,40);text.string=@"BigSurf N3";
                // Make the text-to-offscreen-target orientation explicit.
                text.transform=CATransform3DMakeScale(1,-1,1);
                text.fontSize=22;text.foregroundColor=CGColorGetConstantColor(kCGColorWhite);text.contentsScale=2;[root addSublayer:text];
            }
            if([name isEqual:@"transformed"]) {
                box.transform=CATransform3DConcat(CATransform3DMakeRotation(M_PI/12,0,0,1),CATransform3DMakeScale(0.85,0.75,1));
                box.opacity=0.625;
            }
            if([name isEqual:@"perspective-mixed"]) {
                // The perspective scene plus an unrotated sibling under the same camera.
                CATransform3D camera=CATransform3DIdentity;camera.m34=-1.0/300.0;root.sublayerTransform=camera;
                box.transform=CATransform3DMakeRotation(M_PI/5,0,1,0);box.opacity=0.625;
                CALayer *flat=[CALayer layer];flat.frame=CGRectMake(196,20,48,80);flat.opacity=0.625;
                CGColorRef cyan=CGColorCreateGenericRGB(0,1,1,1);flat.backgroundColor=cyan;CGColorRelease(cyan);[root addSublayer:flat];
            }
            if([name isEqual:@"perspective"]) {
                CATransform3D camera=CATransform3DIdentity;camera.m34=-1.0/300.0;
                root.sublayerTransform=camera;
                box.transform=CATransform3DMakeRotation(M_PI/5,0,1,0);
                box.opacity=0.625;
            }
            if([name hasPrefix:@"scroll-"]) {
                [box removeFromSuperlayer];
                CALayer *viewport=[CALayer layer];viewport.frame=CGRectMake(32,16,160,96);
                viewport.masksToBounds=YES;[root addSublayer:viewport];
                viewport.bounds=CGRectMake(0,[name isEqual:@"scroll-end"]?24:0,160,96);
                CGColorSpaceRef stripeSpace=CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
                for(NSUInteger row=0;row<6;row++) {
                    CALayer *stripe=[CALayer layer];stripe.frame=CGRectMake(0,row*32,160,32);
                    const CGFloat components[]={row%3==0,row%3==1,row%3==2,1};
                    CGColorRef color=CGColorCreate(stripeSpace,components);
                    stripe.backgroundColor=color;CGColorRelease(color);[viewport addSublayer:stripe];
                }
                CGColorSpaceRelease(stripeSpace);
            }
            CFTimeInterval frameTime=0;
            CGFloat textScale=0;
            if([name hasPrefix:@"animation-"]) {
                frameTime=[name isEqual:@"animation-start"]?1:([name isEqual:@"animation-mid"]?2:3);
                box.position=CGPointMake(152,60);
                CABasicAnimation *move=[CABasicAnimation animationWithKeyPath:@"position"];
                move.fromValue=[NSValue valueWithPoint:NSMakePoint(104,60)];
                move.toValue=[NSValue valueWithPoint:NSMakePoint(152,60)];
                move.beginTime=1;move.duration=2;move.fillMode=kCAFillModeBoth;move.removedOnCompletion=NO;
                move.timingFunction=[CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionLinear];
                [box addAnimation:move forKey:@"n3-translation"];
            }
            if(displayTransitions) {
                // A window-like layer: rounded corners and a shadow, plus text rasterised at the display's backing scale.
                box.cornerRadius=16;box.opacity=0.9;box.shadowOpacity=0.8;box.shadowRadius=8;box.shadowOffset=CGSizeMake(8,-6);
                CATextLayer *text=[CATextLayer layer];text.frame=CGRectMake(40,45,180,40);
                text.string=@"BigSurf N3";text.fontSize=22;text.foregroundColor=CGColorGetConstantColor(kCGColorWhite);
                text.transform=CATransform3DMakeScale(1,-1,1);text.contentsScale=displayScale;
                [root addSublayer:text];textScale=displayScale;
            }
            if([name hasPrefix:@"text-scale-"]) {
                [box removeFromSuperlayer];
                textScale=[name isEqual:@"text-scale-2x"]?2:1;frameTime=textScale+3;
                CATextLayer *text=[CATextLayer layer];text.frame=CGRectMake(40,45,180,40);
                text.string=@"BigSurf N3";text.fontSize=22;
                text.foregroundColor=CGColorGetConstantColor(kCGColorWhite);
                text.transform=CATransform3DMakeScale(1,-1,1);text.contentsScale=textScale;
                [root addSublayer:text];
            }
            renderer.layer=root;[CATransaction commit];
            [renderer beginFrameAtTime:frameTime timeStamp:NULL];[renderer addUpdateRect:renderer.bounds];[renderer render];[renderer endFrame];
            id<MTLCommandBuffer> fence=[queue commandBuffer];[fence commit];[fence waitUntilCompleted];
            if(fence.status!=MTLCommandBufferStatusCompleted) [NSException raise:@"capture" format:@"GPU completion: %@",fence.error];
            finishTextureSnapshots();
            NSMutableData *pixels=[NSMutableData dataWithLength:256*128*4];
            [target getBytes:pixels.mutableBytes bytesPerRow:256*4 fromRegion:MTLRegionMake2D(0,0,256,128) mipmapLevel:0];
            NSString *file=[name stringByAppendingString:@".bgra"];
            [pixels writeToFile:[out stringByAppendingPathComponent:file] atomically:YES];
            CGColorSpaceRef colorSpace=displaySpace ? CGColorSpaceRetain(displaySpace) : colorTransitions ? CGColorSpaceCreateWithName([name isEqual:@"color-display-p3"]?kCGColorSpaceDisplayP3:kCGColorSpaceSRGB) : CGColorSpaceCreateDeviceRGB();
            CGContextRef bitmap=CGBitmapContextCreate(pixels.mutableBytes,256,128,8,256*4,colorSpace,kCGImageAlphaPremultipliedFirst|kCGBitmapByteOrder32Little);
            CGImageRef image=CGBitmapContextCreateImage(bitmap);
            NSURL *png=[NSURL fileURLWithPath:[out stringByAppendingPathComponent:[name stringByAppendingString:@".png"]]];
            CGImageDestinationRef destination=CGImageDestinationCreateWithURL((CFURLRef)png,CFSTR("public.png"),1,NULL);
            CGImageDestinationAddImage(destination,image,NULL);
            if(!CGImageDestinationFinalize(destination)) [NSException raise:@"capture" format:@"PNG output failed"];
            CFRelease(destination);CGImageRelease(image);CGContextRelease(bitmap);CGColorSpaceRelease(colorSpace);
            [frames addObject:@{ @"scene":name,@"file":file,@"width":@256,@"height":@128,@"format":@"bgra8unorm",@"frame_time":@(frameTime),@"text_contents_scale":@(textScale),@"output_color_space":outputColorSpace }];
            if(displayRecord) {NSMutableDictionary *last=[[frames.lastObject mutableCopy] autorelease];last[@"display"]=displayRecord;frames[frames.count-1]=last;}
            if(displaySpace)CGColorSpaceRelease(displaySpace);
        }
        uint64_t settleStart=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);unsigned long seen;
        do {
            seen=atomic_load(&creationCalls);
            if(dispatch_group_wait(pending,dispatch_time(DISPATCH_TIME_NOW,30*NSEC_PER_SEC)))
                [NSException raise:@"capture" format:@"pipeline creation callbacks did not finish"];
            usleep(CREATION_QUIET_US);
            if(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-settleStart>CREATION_SETTLE_LIMIT_NS)
                [NSException raise:@"capture" format:@"pipeline creation requests did not stop within 60 s of the last frame"];
        } while(atomic_load(&creationCalls)!=seen || dispatch_group_wait(pending,DISPATCH_TIME_NOW));
        uint64_t settleMs=(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-settleStart)/1000000;
        // The BigSurf plugin's shader route (#105 N6.4): the native reference frames are those of the route in effect.
        const char *(*routeText)(void)=(const char *(*)(void))dlsym(RTLD_DEFAULT,"nvmtl_shader_route_text");
        writeJSON(@{ @"schema":@8,@"creation_settle_ms":@(settleMs),@"shader_route":routeText?@(routeText()):@"none (not the BigSurf plugin)",@"missing_hooks":missingHooks?:@[],@"scope":@"process-local CARenderer pipelines, draw bindings and native reference frames",
                     @"device":device.name,@"registry_id":@(device.registryID),@"capability_profile":@"native Apple device; no capability overrides",
                     @"os":[NSProcessInfo processInfo].operatingSystemVersionString,@"pipelines":pipelines,@"compute_pipelines":computePipelines,@"compute_dispatches":computeDispatches,@"uncaptured_pipeline_calls":uncapturedPipelineCalls,@"frames":frames,@"draws":capturedDraws,@"textures":textureRecords,@"buffers":bufferRecords,@"texture_snapshots":textureSnapshots,@"resource_hook_probe":resourceProbe,
                     @"limitations":@[@"Only synchronous descriptor/function entry points are hooked",@"Compute/tile pipelines and dispatches are recorded without their resource bindings",@"Buffer snapshots are CPU-visible bytes at encoding time; GPU-produced data unresolved",@"Texture snapshots are ordered after render encoders; writable aliases and unsupported formats remain explicit gaps",@"Draw coverage limited to hooked direct entry points; indirect/tile/compute work unresolved",@"No Surface profile equivalence",@"No cross-backend pixel comparison"] },[out stringByAppendingPathComponent:@"capture.json"]);
        printf("captured %lu pipeline calls and %lu frames\n",(unsigned long)pipelines.count,(unsigned long)frames.count);
        return pipelines.count?0:3;
    } @catch(NSException *exception) {fprintf(stderr,"capture: %s\n",exception.description.UTF8String);return 2;}
}}
