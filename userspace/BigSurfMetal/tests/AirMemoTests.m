// #110: which AIR strings keep what the plugin works out from them (plugin/nvmtl_air_memo.h).
#import <Foundation/Foundation.h>
#include <assert.h>
#include <stdio.h>
#include "../plugin/nvmtl_air_memo.h"

static NSString *air(char c, NSUInteger n) {
    NSMutableData *d = [NSMutableData dataWithLength:n]; memset(d.mutableBytes, c, n);
    return [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
}
int main(void) {
    @autoreleasepool {
        // The library index makes its strings with initWithData/initWithBytes: heap __NSCFString, immutable.
        NSString *a = air('a', 8192);
        assert([a isKindOfClass:[NSMutableString class]]);   // the old test refused exactly these
        assert(nvmtl_air_keepable(a));
        NSString *b = [[NSString alloc] initWithBytes:a.UTF8String length:a.length encoding:NSUTF8StringEncoding];
        assert(nvmtl_air_keepable(b) && b != a);              // equal text, its own object (and its own memo)
        // A mutable string, even a long one, is not kept: what is worked out from it would go stale.
        NSMutableString *m = [a mutableCopy];
        assert(!nvmtl_air_keepable(m));
        // Short strings are not kept.
        assert(!nvmtl_air_keepable(air('s', 4095)));
        assert(nvmtl_air_keepable(air('s', 4096)));
        assert(!nvmtl_air_keepable(@"short"));
        assert(!nvmtl_air_keepable(nil));
        // Markers: each one answered for its own string and its own marker, never another's.
        NSString *dyld = [air('x', 8192) stringByAppendingString:@" @air.dyld_lib_table "];
        NSString *vis = [air('y', 8192) stringByAppendingString:@" !\"air.visible_function_table\" "];
        dyld = [[NSString alloc] initWithString:dyld]; vis = [[NSString alloc] initWithString:vis];
        assert(nvmtl_air_keepable(dyld) && nvmtl_air_keepable(vis));
        for (int pass = 0; pass < 2; pass++) {   // the second pass answers from what the first kept
            assert(nvmtl_air_has(dyld, NVMTL_AIR_DYLD_TABLE));
            assert(!nvmtl_air_has(dyld, NVMTL_AIR_VISIBLE_TABLE));
            assert(!nvmtl_air_has(dyld, NVMTL_AIR_INTERSECTION_TABLE));
            assert(!nvmtl_air_has(vis, NVMTL_AIR_DYLD_TABLE));
            assert(nvmtl_air_has(vis, NVMTL_AIR_VISIBLE_TABLE));
            assert(!nvmtl_air_has(a, NVMTL_AIR_DYLD_TABLE));
        }
        // A short or mutable string is searched every time: a mutable one that gains the marker reports it.
        assert(nvmtl_air_has(@"@air.dyld_lib_table", NVMTL_AIR_DYLD_TABLE));
        NSMutableString *grow = [air('z', 8192) mutableCopy];
        assert(!nvmtl_air_has(grow, NVMTL_AIR_INTERSECTION_TABLE));
        [grow appendString:@"!\"air.intersection_function_table\""];
        assert(nvmtl_air_has(grow, NVMTL_AIR_INTERSECTION_TABLE));
        assert(!nvmtl_air_has(nil, NVMTL_AIR_DYLD_TABLE) && !nvmtl_air_has(dyld, NVMTL_AIR_MARKERS));
    }
    printf("PASS AirMemoTests\n");
    return 0;
}
