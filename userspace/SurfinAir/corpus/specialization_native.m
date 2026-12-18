// Native admission; optional compute/tile pipelines, no command queues or GPU submissions.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static NSString *assignConstants(id<MTLFunction> definition, NSDictionary *requested,
                                 MTLFunctionConstantValues *values) {
    NSDictionary *declared=definition.functionConstantsDictionary;
    for (NSString *index in requested) {
        MTLFunctionConstant *constant=nil;
        for (MTLFunctionConstant *candidate in declared.allValues)
            if ([index isEqualToString:[@(candidate.index) stringValue]]) { constant=candidate; break; }
        if (!constant) return [@"unknown constant index " stringByAppendingString:index];
        NSNumber *input=requested[index];
        if (![input isKindOfClass:NSNumber.class]) return @"constant must be numeric";
        double number=input.doubleValue;
        switch (constant.type) {
        case MTLDataTypeBool: {
            if (number!=0 && number!=1) return @"bool constant outside 0/1";
            bool value=input.boolValue;
            [values setConstantValue:&value type:constant.type atIndex:constant.index]; break;
        }
        case MTLDataTypeUChar: {
            if (number<0 || number>UINT8_MAX || number!=input.unsignedCharValue)
                return @"uchar constant outside integer range";
            uint8_t value=input.unsignedCharValue;
            [values setConstantValue:&value type:constant.type atIndex:constant.index]; break;
        }
        case MTLDataTypeUInt: {
            if (number<0 || number>UINT32_MAX || number!=input.unsignedIntValue)
                return @"uint constant outside integer range";
            uint32_t value=input.unsignedIntValue;
            [values setConstantValue:&value type:constant.type atIndex:constant.index]; break;
        }
        default: return [NSString stringWithFormat:@"unhandled harness constant type %lu",(unsigned long)constant.type];
        }
    }
    return nil;
}

int main(int argc,const char **argv) { @autoreleasepool {
    if (argc<3 || argc>4 || (argc==4 && strcmp(argv[3],"--compute-pipelines") && strcmp(argv[3],"--tile-rgba16float"))) { fprintf(stderr,"usage: specialization-native REQUEST.json OUTPUT.jsonl [--compute-pipelines|--tile-rgba16float]\n"); return 2; }
    BOOL computePipelines=argc==4 && !strcmp(argv[3],"--compute-pipelines");
    BOOL tilePipelines=argc==4 && !strcmp(argv[3],"--tile-rgba16float");
    NSError *error=nil;
    NSData *bytes=[NSData dataWithContentsOfFile:@(argv[1])];
    NSDictionary *request=bytes ? [NSJSONSerialization JSONObjectWithData:bytes options:0 error:&error] : nil;
    if (![request isKindOfClass:NSDictionary.class] || ![request[@"targets"] isKindOfClass:NSArray.class]) return 2;
    id<MTLDevice> device=MTLCreateSystemDefaultDevice();
    if (!device) { fprintf(stderr,"no Metal device\n"); return 2; }
    FILE *stream=fopen(argv[2],"wx");
    if (!stream) { perror("output"); return 2; }
    NSMutableDictionary *libraries=[NSMutableDictionary dictionary],*definitions=[NSMutableDictionary dictionary];
    for (NSDictionary *target in request[@"targets"]) { @autoreleasepool {
        if (![target[@"key"] isKindOfClass:NSString.class] || ![target[@"library_path"] isKindOfClass:NSString.class] ||
            ![target[@"entry"] isKindOfClass:NSString.class] || ![target[@"constants"] isKindOfClass:NSDictionary.class]) {
            fclose(stream); return 2;
        }
        NSTimeInterval start=NSDate.timeIntervalSinceReferenceDate;
        NSString *path=target[@"library_path"],*entry=target[@"entry"],*classification=nil,*diagnostic=@"";
        NSError *failure=nil;
        id<MTLLibrary> library=libraries[path];
        if (!library) {
            library=[device newLibraryWithURL:[NSURL fileURLWithPath:path] error:&failure];
            if (library) libraries[path]=library;
        }
        id<MTLFunction> admitted=nil;
        if (!library) { classification=@"library-rejected"; diagnostic=failure.localizedDescription ?: @"library load failed"; }
        else {
            NSString *definitionKey=[path stringByAppendingFormat:@"\n%@",entry];
            id<MTLFunction> definition=definitions[definitionKey];
            if (!definition) { definition=[library newFunctionWithName:entry]; if (definition) definitions[definitionKey]=definition; }
            if (!definition) { classification=@"entry-unavailable"; diagnostic=@"native library has no matching function definition"; }
            else {
                MTLFunctionConstantValues *values=[MTLFunctionConstantValues new];
                NSString *invalid=assignConstants(definition,target[@"constants"],values);
                if (invalid) { classification=@"invalid-request"; diagnostic=invalid; }
                else {
                    admitted=[library newFunctionWithName:entry constantValues:values error:&failure];
                    classification=admitted ? @"admitted" : @"native-function-rejected";
                    diagnostic=failure.localizedDescription ?: @"";
                }
            }
        }
        NSMutableDictionary *metadata=[NSMutableDictionary dictionary];
        if((computePipelines || tilePipelines) && admitted) {
            metadata[@"function_admitted"]=@YES;
            if(admitted.functionType!=MTLFunctionTypeKernel) {
                classification=@"invalid-request";diagnostic=@"pipeline probe requires kernel functions";
            } else if(tilePipelines) {
                MTLTileRenderPipelineDescriptor *descriptor=[MTLTileRenderPipelineDescriptor new];
                descriptor.tileFunction=admitted;descriptor.rasterSampleCount=1;
                descriptor.colorAttachments[0].pixelFormat=MTLPixelFormatRGBA16Float;
                descriptor.threadgroupSizeMatchesTileSize=NO;
                NSError *pipelineError=nil;
                id<MTLRenderPipelineState> pipeline=[device newRenderPipelineStateWithTileDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil error:&pipelineError];
                metadata[@"pipeline_created"]=@(pipeline!=nil);
                metadata[@"tile_probe_contract"]=@{@"attachment0_format":@"rgba16float",@"samples":@1,@"threadgroup_matches_tile":@NO};
                if(!pipeline) {
                    classification=@"native-pipeline-rejected";diagnostic=pipelineError.localizedDescription ?: @"tile pipeline creation failed";
                } else {
                    classification=@"pipeline-admitted";
                    metadata[@"max_total_threads_per_threadgroup"]=@(pipeline.maxTotalThreadsPerThreadgroup);
                    metadata[@"imageblock_sample_bytes"]=@(pipeline.imageblockSampleLength);
                }
            } else {
                NSError *pipelineError=nil;
                id<MTLComputePipelineState> pipeline=[device newComputePipelineStateWithFunction:admitted error:&pipelineError];
                metadata[@"pipeline_created"]=@(pipeline!=nil);
                if(!pipeline) {
                    classification=@"native-pipeline-rejected";diagnostic=pipelineError.localizedDescription ?: @"compute pipeline creation failed";
                } else {
                    classification=@"pipeline-admitted";
                    metadata[@"thread_execution_width"]=@(pipeline.threadExecutionWidth);
                    metadata[@"max_total_threads_per_threadgroup"]=@(pipeline.maxTotalThreadsPerThreadgroup);
                    metadata[@"static_threadgroup_memory_bytes"]=@(pipeline.staticThreadgroupMemoryLength);
                }
            }
        }
        NSMutableDictionary *row=[@{@"key":target[@"key"],@"classification":classification,@"diagnostic":diagnostic,
            @"function_type":admitted ? @(admitted.functionType) : NSNull.null,@"device":device.name,
            @"elapsed_seconds":@(NSDate.timeIntervalSinceReferenceDate-start)} mutableCopy];
        [row addEntriesFromDictionary:metadata];
        NSData *json=[NSJSONSerialization dataWithJSONObject:row options:NSJSONWritingSortedKeys error:&error];
        if (!json || fwrite(json.bytes,1,json.length,stream)!=json.length || fputc('\n',stream)==EOF || fflush(stream)) {
            fclose(stream); return 2;
        }
    }}
    return fclose(stream)==0 ? 0 : 2;
}}
