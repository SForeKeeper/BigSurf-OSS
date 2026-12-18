// Shared v1 exact Metal descriptor decoder. The caller supplies the registered device and library-origin verifier.
#pragma once
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <CommonCrypto/CommonDigest.h>
#import <objc/runtime.h>
#include "nvmtl_recipe.h"
typedef BOOL (*nvmtl_a32_origin_fn)(id, NSString **, NSData **);
static NSString *nvmtl_a32_hex(NSData *data) {
    if (data.length != CC_SHA256_DIGEST_LENGTH) return nil;
    char text[2 * CC_SHA256_DIGEST_LENGTH + 1];
    nvmtl_recipe_hex(data.bytes, data.length, text);
    return @(text);
}

static NSString *nvmtl_a32_sha(NSData *data) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, digest);
    return nvmtl_a32_hex([NSData dataWithBytes:digest length:sizeof digest]);
}

static BOOL nvmtl_a32_number(id value, NSUInteger max) {
    return [value isKindOfClass:NSNumber.class] && [value unsignedLongLongValue] <= max &&
           [value isEqual:@([value unsignedLongLongValue])];
}

static BOOL nvmtl_a32_rows(NSArray *array, const NSUInteger *limits, NSUInteger columns, NSUInteger count) {
    if (![array isKindOfClass:NSArray.class] || array.count > count) return NO;
    NSMutableIndexSet *seen = [NSMutableIndexSet indexSet];
    for (NSArray *row in array) {
        if (![row isKindOfClass:NSArray.class] || row.count != columns) return NO;
        for (NSUInteger i = 0; i < columns; i++)
            if (!nvmtl_a32_number(row[i], limits[i])) return NO;
        NSUInteger slot = [row[0] unsignedIntegerValue];
        if ([seen containsIndex:slot]) return NO;
        [seen addIndex:slot];
    }
    return YES;
}

static id<MTLFunction> nvmtl_a32_function(id<MTLDevice> device, nvmtl_a32_origin_fn origin, NSMutableDictionary *libraries,
                                NSDictionary *spec, NSString *expected, NSString *shortHash) {
    NSString *path = spec[@"library"], *entry = spec[@"entry"];
    NSArray *constants = spec[@"constants"];
    if (![path isKindOfClass:NSString.class] || !path.isAbsolutePath || ![entry isKindOfClass:NSString.class] ||
        !entry.length || ![constants isKindOfClass:NSArray.class] || constants.count > NVMTL_RECIPE_CONSTANTS_MAX) return nil;
    NSError *error = nil;
    id<MTLLibrary> library = libraries[path];
    if (!library) {
        library = [device newLibraryWithURL:[NSURL fileURLWithPath:path] error:&error];
        if (!library) return nil;
        libraries[path] = library;
    }
    NSData *key = nil;
    NSString *loadedPath = nil;
    if (!origin(library, &loadedPath, &key) || ![nvmtl_a32_hex(key) isEqual:spec[@"library_sha256"]]) return nil;
    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    NSMutableIndexSet *seen = [NSMutableIndexSet indexSet];
    for (NSArray *c in constants) {
        if (![c isKindOfClass:NSArray.class] || c.count != 3 || !nvmtl_a32_number(c[0],UINT32_MAX) ||
            !nvmtl_a32_number(c[1],UINT32_MAX) || ![c[2] isKindOfClass:NSString.class]) return nil;
        NSString *encoded = c[2];
        uint8_t raw[NVMTL_RECIPE_CONSTANT_BYTES] = {0};
        if (!encoded.length || encoded.length % 2 || encoded.length > sizeof raw * 2 ||
            nvmtl_recipe_unhex(encoded.UTF8String, encoded.length / 2, raw)) return nil;
        NSUInteger index = [c[0] unsignedIntegerValue];
        if ([seen containsIndex:index]) return nil;
        [seen addIndex:index];
        [values setConstantValue:raw type:[c[1] unsignedIntegerValue] atIndex:index];
    }
    id<MTLFunction> function = constants.count ? [library newFunctionWithName:entry constantValues:values error:&error]
                                               : [library newFunctionWithName:entry];
    Ivar ivar = function ? class_getInstanceVariable(object_getClass(function), "_spirv") : NULL;
    NSData *blob = ivar ? object_getIvar(function, ivar) : nil;
    if (!blob.length || ![nvmtl_a32_sha(blob) isEqual:expected]) return nil;
    uint32_t hash = 2166136261u;
    const uint8_t *b = blob.bytes;
    for (NSUInteger i = 0; i < blob.length; i++) hash = (hash ^ b[i]) * 16777619u;
    return [[NSString stringWithFormat:@"%08x",hash] isEqual:shortHash] ? function : nil;
}

static MTLRenderPipelineDescriptor *nvmtl_a32_descriptor(NSDictionary *record) {
    NSArray *colors = record[@"colors"], *attrs = record[@"attrs"];
    const NSUInteger colorLimits[] = {7,1024,1,31,31,7,31,31,7,15};
    const NSUInteger attrLimits[] = {30,255,30,UINT32_MAX,NSUIntegerMax,6,UINT32_MAX};
    if (!nvmtl_a32_rows(colors,colorLimits,10,8) || !nvmtl_a32_rows(attrs,attrLimits,7,31) ||
        ![@[@1,@2,@4,@8,@16] containsObject:record[@"samples"]] ||
        !nvmtl_a32_number(record[@"depth"],1024) || !nvmtl_a32_number(record[@"stencil"],1024)) return nil;
    for (NSString *flag in @[@"rasterization",@"a2c",@"a2one"])
        if (!nvmtl_a32_number(record[flag],1)) return nil;
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.rasterSampleCount = [record[@"samples"] unsignedIntegerValue];
    p.rasterizationEnabled = [record[@"rasterization"] boolValue];
    p.alphaToCoverageEnabled = [record[@"a2c"] boolValue];
    p.alphaToOneEnabled = [record[@"a2one"] boolValue];
    p.depthAttachmentPixelFormat = [record[@"depth"] unsignedIntegerValue];
    p.stencilAttachmentPixelFormat = [record[@"stencil"] unsignedIntegerValue];
    for (NSArray *r in colors) {
        MTLRenderPipelineColorAttachmentDescriptor *a = p.colorAttachments[[r[0] unsignedIntegerValue]];
        a.pixelFormat = [r[1] unsignedIntegerValue];
        a.blendingEnabled = [r[2] boolValue];
        a.sourceRGBBlendFactor = [r[3] unsignedIntegerValue];
        a.destinationRGBBlendFactor = [r[4] unsignedIntegerValue];
        a.rgbBlendOperation = [r[5] unsignedIntegerValue];
        a.sourceAlphaBlendFactor = [r[6] unsignedIntegerValue];
        a.destinationAlphaBlendFactor = [r[7] unsignedIntegerValue];
        a.alphaBlendOperation = [r[8] unsignedIntegerValue];
        a.writeMask = [r[9] unsignedIntegerValue];
    }
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    for (NSArray *r in attrs) {
        MTLVertexAttributeDescriptor *a = vd.attributes[[r[0] unsignedIntegerValue]];
        a.format = [r[1] unsignedIntegerValue];
        a.bufferIndex = [r[2] unsignedIntegerValue];
        a.offset = [r[3] unsignedIntegerValue];
        MTLVertexBufferLayoutDescriptor *layout = vd.layouts[a.bufferIndex];
        layout.stride = [r[4] unsignedIntegerValue];
        layout.stepFunction = [r[5] unsignedIntegerValue];
        layout.stepRate = [r[6] unsignedIntegerValue];
    }
    if (attrs.count) p.vertexDescriptor = vd;
    return p;
}
