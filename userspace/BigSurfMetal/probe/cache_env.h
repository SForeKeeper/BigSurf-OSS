// Private, initially empty per-process caches; call before dlopen of the plugin.
#pragma once
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>

static NSString *bsmtl_prepare_cache(void) {
    NSDictionary<NSString *, NSString *> *inherited = NSProcessInfo.processInfo.environment;
    for (NSString *key in inherited) {
        if ([key hasPrefix:@"NVMTL_"] || [key hasPrefix:@"NVK_"] || [key hasPrefix:@"NAK_"] ||
            [key hasPrefix:@"NVRM_"] || [key hasPrefix:@"MESA_"] || [key hasPrefix:@"INTEL_"] ||
            [key hasPrefix:@"VK_"]) unsetenv(key.UTF8String);
    }
    NSString *pattern = [NSTemporaryDirectory() stringByAppendingPathComponent:@"bsmtl-probe-XXXXXX"];
    char path[PATH_MAX]; if (![pattern getFileSystemRepresentation:path maxLength:sizeof path] || !mkdtemp(path)) return nil;
    NSString *air = [@(path) stringByAppendingPathComponent:@"aircache"];
    NSString *spv = [@(path) stringByAppendingPathComponent:@"spvcache"];
    if (mkdir(air.fileSystemRepresentation,0700) || mkdir(spv.fileSystemRepresentation,0700) || setenv("NVMTL_AIRCACHE",air.fileSystemRepresentation,1) ||
        setenv("NVMTL_SPVCACHE_OFF","1",1) || setenv("NVMTL_ENABLE","1",1) ||
        setenv("MESA_SHADER_CACHE_DISABLE","true",1)) return nil;
    return air;
}

static BOOL bsmtl_emit_json(FILE *stream, NSDictionary *value) {
    NSData *json=[NSJSONSerialization dataWithJSONObject:value options:0 error:NULL];
    if (!json) return NO;
    NSString *text=[[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding];
    if (!text) return NO;
    return fprintf(stream,"%s\n",text.UTF8String) >= 0;
}

static void bsmtl_cache_record(NSString *air, const char *stage) {
    NSArray *files = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:air error:NULL];
    NSUInteger texts = 0; for (NSString *f in files) if ([f hasSuffix:@".ll"]) texts++;
    NSString *spv=[[air stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"spvcache"];
    NSArray *spvFiles=[[NSFileManager defaultManager] contentsOfDirectoryAtPath:spv error:NULL];
    NSDictionary *e=@{ @"stage":@(stage), @"air_cache":air, @"air_text_files":@(texts), @"entries":@(files.count), @"spv_cache":spv, @"spv_entries":@(spvFiles.count),
                       @"mesa_shader_cache_disable":@(getenv("MESA_SHADER_CACHE_DISABLE") ?: "") };
    NSData *json=[NSJSONSerialization dataWithJSONObject:e options:0 error:NULL];
    if(json) fprintf(stderr,"bsmtl-cache: %s\n",[[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding].UTF8String);
}
