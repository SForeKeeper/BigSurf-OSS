#ifndef NVMTL_AIR_MEMO_H
#define NVMTL_AIR_MEMO_H
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

// What the plugin works out from an AIR module's text (its hash state) is kept on the NSString that holds it, as an
// associated object. The library index serves the same strings for the same library content, so the answers are
// worked out once per library and function. Only long strings that cannot change are kept: a short string costs less
// than the lookup (and a tagged-pointer string cannot hold an associated object). #110: the test was
// isKindOfClass:NSMutableString, which every heap __NSCFString passes, immutable or not, so nothing was ever kept.
// -copy of an immutable string returns the same object; of a mutable one, a new string.
static inline BOOL nvmtl_air_keepable(NSString *ll) {
    if (ll.length < 4096) return NO;
    NSString *copy = [ll copy];
    return copy == ll;
}

// #110: whether an AIR module contains one of a few fixed markers, searched once per module (newFunctionWithName and
// nvmtl_link_stage searched the whole text again for every function and pipeline). One key per marker.
enum { NVMTL_AIR_DYLD_TABLE, NVMTL_AIR_VISIBLE_TABLE, NVMTL_AIR_INTERSECTION_TABLE, NVMTL_AIR_MARKERS };
static NSString *const nvmtl_air_markers[NVMTL_AIR_MARKERS] = {
    @"@air.dyld_lib_table", @"!\"air.visible_function_table\"", @"!\"air.intersection_function_table\"" };
static const char nvmtl_air_marker_keys[NVMTL_AIR_MARKERS];
static inline BOOL nvmtl_air_has(NSString *ll, unsigned marker) {
    if (!ll.length || marker >= NVMTL_AIR_MARKERS) return NO;
    const void *key = &nvmtl_air_marker_keys[marker];
    const BOOL keep = nvmtl_air_keepable(ll);
    NSNumber *known = keep ? objc_getAssociatedObject(ll, key) : nil;
    if (known) return known.boolValue;
    const BOOL has = [ll rangeOfString:nvmtl_air_markers[marker]].location != NSNotFound;
    if (keep) objc_setAssociatedObject(ll, key, @(has), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return has;
}
// #218 / #362: whether library entry `name` is a post-tessellation vertex function: its !air.vertex node lists an
// operand node that starts !"air.patch", !"triangle"|"quad" (the frontend's BSN_E_TESSELLATION test, frontend/bsn.cpp).
// Returns MTLPatchType's value (1 triangle, 2 quad) or 0, and the node's air.patch_control_point count (-1 if none).
// #362: GPUCompiler's reader (the plugin's libLLVM) prints AIR with typed pointers, so the entry node reads
// `!15 = !{<{ <4 x float> }> (...)* @name, !16, !19, !39}`, not `!{ptr @name, ...}`: the entry is found by its name
// in a node the !air.vertex list names, whatever pointer type precedes it.
static inline NSString *nvmtl_air_line_at(NSString *ll, NSUInteger at) {
    const NSRange lend = [ll rangeOfString:@"\n" options:0 range:NSMakeRange(at, ll.length - at)];
    return [ll substringWithRange:NSMakeRange(at, (lend.location == NSNotFound ? ll.length : lend.location) - at)];
}
static inline NSString *nvmtl_air_entry_operands(NSString *ll, NSString *name) {
    const NSRange list = [ll rangeOfString:@"\n!air.vertex = !{"];
    if (list.location == NSNotFound) return nil;
    NSScanner *ids = [NSScanner scannerWithString:nvmtl_air_line_at(ll, NSMaxRange(list))];
    ids.charactersToBeSkipped = [NSCharacterSet characterSetWithCharactersInString:@" ,"];
    NSArray *refs = @[ [NSString stringWithFormat:@"@%@", name], [NSString stringWithFormat:@"@\"%@\"", name] ];
    NSCharacterSet *after = [NSCharacterSet characterSetWithCharactersInString:@", )}"];
    unsigned long long id = 0;
    while ([ids scanString:@"!" intoString:NULL] && [ids scanUnsignedLongLong:&id]) {
        const NSRange d = [ll rangeOfString:[NSString stringWithFormat:@"\n!%llu = !{", id]];
        if (d.location == NSNotFound) continue;
        NSString *node = nvmtl_air_line_at(ll, NSMaxRange(d));
        for (NSString *ref in refs) {
            const NSRange r = [node rangeOfString:ref];
            if (r.location == NSNotFound || NSMaxRange(r) >= node.length || ![after characterIsMember:[node characterAtIndex:NSMaxRange(r)]]) continue;
            return [node substringFromIndex:NSMaxRange(r)];
        }
    }
    return nil;
}
static inline int nvmtl_air_post_tess(NSString *ll, NSString *name, long *cps) {
    if (cps) *cps = -1;
    if (ll.length < 32 || !name.length || [ll rangeOfString:@"!\"air.patch\", !\""].location == NSNotFound) return 0;
    NSString *node = nvmtl_air_entry_operands(ll, name);
    if (!node) return 0;
    NSScanner *sc = [NSScanner scannerWithString:node];
    sc.charactersToBeSkipped = nil;
    while (!sc.atEnd) {
        unsigned long long k = 0;
        [sc scanUpToString:@"!" intoString:NULL];
        if (![sc scanString:@"!" intoString:NULL]) break;
        if (![sc scanUnsignedLongLong:&k]) continue;   // !"string" operand
        NSString *head = [NSString stringWithFormat:@"\n!%llu = !{!\"air.patch\", !\"", k];
        const NSRange h = [ll rangeOfString:head];
        if (h.location == NSNotFound) continue;
        const NSUInteger at = NSMaxRange(h);
        const int type = [ll compare:@"triangle\"" options:0 range:NSMakeRange(at, MIN((NSUInteger)9, ll.length - at))] == NSOrderedSame ? 1
                       : [ll compare:@"quad\"" options:0 range:NSMakeRange(at, MIN((NSUInteger)5, ll.length - at))] == NSOrderedSame ? 2 : 0;
        if (!type) return 0;
        NSString *line = nvmtl_air_line_at(ll, at);
        const NSRange cp = [line rangeOfString:@"!\"air.patch_control_point\", i32 "];
        if (cps && cp.location != NSNotFound) *cps = [[line substringFromIndex:NSMaxRange(cp)] integerValue];
        return type;
    }
    return 0;
}
#endif
