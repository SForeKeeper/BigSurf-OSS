// Offline check of the exact metallib using the shipped plugin and translator.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdint.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include "cache_env.h"
int main(int argc, const char **argv) { @autoreleasepool {
    if(argc != 5) { fprintf(stderr,"usage: translate PLUGIN TRANSLATOR METALLIB OUTPUT\n"); return 2; }
    NSString *cache=bsmtl_prepare_cache(); if(!cache) { fprintf(stderr,"cache setup failed\n"); return 8; }
    bsmtl_cache_record(cache,"initial");
    const char *reader="/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib";
    void *llvm=dlopen(reader,RTLD_NOW|RTLD_LOCAL);
    if(!llvm) { fprintf(stderr,"AIR reader: %s\n",dlerror()); return 7; }
    const char *symbols[]={"LLVMContextCreate","LLVMContextDispose","LLVMContextSetDiagnosticHandler",
        "LLVMCreateMemoryBufferWithMemoryRangeCopy","LLVMDisposeMemoryBuffer","LLVMParseBitcodeInContext2",
        "LLVMPrintModuleToString","LLVMDisposeModule","LLVMDisposeMessage","LLVMGetDiagInfoDescription"};
    for(size_t i=0;i<sizeof symbols/sizeof symbols[0];i++) if(!dlsym(llvm,symbols[i])) { fprintf(stderr,"AIR reader missing %s\n",symbols[i]); return 7; }
    Dl_info info; if(!dladdr(dlsym(llvm,symbols[0]),&info) || !info.dli_fname) return 7;
    NSMutableString *uuid=[NSMutableString string];
     for(uint32_t i=0;i<_dyld_image_count();i++) if(_dyld_get_image_header(i)==info.dli_fbase) {
        const struct mach_header_64 *m=(const void *)info.dli_fbase; const uint8_t *p=(const void *)(m+1);
        for(uint32_t j=0;j<m->ncmds;j++) { const struct load_command *c=(const void *)p;
            if(c->cmd==LC_UUID) { const struct uuid_command *u=(const void *)p; for(unsigned k=0;k<16;k++) [uuid appendFormat:@"%02x",u->uuid[k]]; } p+=c->cmdsize; }
    }
    NSString *image=[NSString stringWithUTF8String:info.dli_fname];
    if(!image || uuid.length != 32 || !bsmtl_emit_json(stdout,@{ @"reader":image, @"uuid":uuid, @"symbols":@10 })) return 7;
    void *plugin=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL), *translator=dlopen(argv[2],RTLD_NOW|RTLD_LOCAL);
    if(!plugin || !translator) { fprintf(stderr,"dlopen: %s\n",dlerror()); return 3; }
    NSDictionary *(*indexer)(NSData *, NSDictionary **, NSDictionary **) = dlsym(plugin,"nvmtl_translate_metallib");
    int (*translate)(const char *,const char *,uint8_t **,size_t *,char *,size_t)=dlsym(translator,"nvmtl_translate");
    void (*release_bytes)(uint8_t *,size_t)=dlsym(translator,"nvmtl_translate_free");
    void (*caps)(uint32_t)=dlsym(translator,"nvmtl_translate_set_caps");
    if(!indexer || !translate || !release_bytes || !caps) return 3;
    caps(3); NSData *metal=[NSData dataWithContentsOfFile:@(argv[3])]; NSDictionary *stages=nil,*airs=nil;
    NSDictionary *functions=indexer(metal,&stages,&airs); if(!functions || !stages || !airs) return 4;
    NSDictionary *expected=@{@"bs_fill":@"kernel", @"bs_vertex":@"vertex", @"bs_fragment":@"fragment"};
    for(NSString *key in expected) {
        NSString *stage=stages[key], *air=airs[key];
        if(![stage isEqualToString:expected[key]] || !air.length) { fprintf(stderr,"function %s missing stage/AIR\n",key.UTF8String); return 4; }
        uint8_t *out=NULL; size_t len=0; char err[1024]={0};
        int rc=translate(air.UTF8String,stage.UTF8String,&out,&len,err,sizeof err);
        if(rc || !out || !len) { fprintf(stderr,"%s: translate %d %s\n",key.UTF8String,rc,err); if(out) release_bytes(out,len); return 5; }
        NSString *path=[@(argv[4]) stringByAppendingPathComponent:[key stringByAppendingPathExtension:@"spv"]];
        BOOL ok=[[NSData dataWithBytes:out length:len] writeToFile:path atomically:YES]; release_bytes(out,len);
        if(!ok) return 6;
        printf("{\"function\":\"%s\",\"stage\":\"%s\",\"bytes\":%zu}\n",key.UTF8String,stage.UTF8String,len);
    }
    bsmtl_cache_record(cache,"translated");
    NSArray *files=[[NSFileManager defaultManager] contentsOfDirectoryAtPath:cache error:NULL];
    BOOL decoded=NO; for(NSString *f in files) if([f hasSuffix:@".ll"]) { decoded=YES; break; }
    if(!decoded) { fprintf(stderr,"AIR reader did not populate fresh cache\n"); return 9; }
    return 0;
} }
