/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#import <objc/runtime.h>

#import <os/lock.h>

#define NVMTL_RESID_SAMPLER (1ull << 63)
#define NVMTL_RESID_HEAP    (1ull << 62)

_Static_assert(sizeof(uintptr_t) == sizeof(uint64_t), "resource ID keys require 64-bit pointers");
static NSMapTable *nvmtl_resid_map;
static os_unfair_lock nvmtl_resid_lock = OS_UNFAIR_LOCK_INIT;
static uint64_t nvmtl_resid_seq;

static uint64_t nvmtl_resid_assign(id resource, uint64_t tag, uint32_t heapSlot)
{
    if (!resource) return 0;
    os_unfair_lock_lock(&nvmtl_resid_lock);
    if (!nvmtl_resid_map) nvmtl_resid_map = [[NSMapTable alloc]
        initWithKeyOptions:NSPointerFunctionsOpaqueMemory | NSPointerFunctionsIntegerPersonality
        valueOptions:NSPointerFunctionsWeakMemory capacity:0];
    uint64_t token = heapSlot ? (NVMTL_RESID_HEAP | heapSlot) : ((++nvmtl_resid_seq) | tag);
    [nvmtl_resid_map setObject:resource forKey:(__bridge id)(void *)(uintptr_t)token];
    uint64_t censusIssued = 0; NSUInteger censusLive = 0; BOOL doCensus = ((nvmtl_resid_seq & 0xFFF) == 0);
    if (doCensus) { censusIssued = nvmtl_resid_seq & ~NVMTL_RESID_SAMPLER; censusLive = nvmtl_resid_map.count; }
    os_unfair_lock_unlock(&nvmtl_resid_lock);
    if (doCensus)
        nvlog("resid census: %llu handles issued, %lu still live in the table",
              (unsigned long long)censusIssued, (unsigned long)censusLive);
    return token;
}

static id nvmtl_resid_lookup(uint64_t token)
{
    if (!token) return nil;
    os_unfair_lock_lock(&nvmtl_resid_lock);
    id resource = [nvmtl_resid_map objectForKey:(__bridge id)(void *)(uintptr_t)token];
    os_unfair_lock_unlock(&nvmtl_resid_lock);
    return resource;
}

uint64_t nvmtl_resid_for_texture(id t) { return nvmtl_resid_assign(t, 0, nvmtl_vk_bindless_put([(BigSurfMTLTexture *)t nvsampleview])); }
uint64_t nvmtl_resid_for_sampler(id s) { return nvmtl_resid_assign(s, NVMTL_RESID_SAMPLER, 0); }
void nvmtl_resid_texture_gone(uint64_t token) { if (token & NVMTL_RESID_HEAP) nvmtl_vk_bindless_drop((uint32_t)(token & 0xffffffffu)); }

static NSUInteger nvmtl_ss_enum(NSDictionary *st, NSString *key, NSDictionary<NSString *, NSNumber *> *map, NSUInteger fallback, BOOL *bad)
{
    id v = st[key];
    if (![v isKindOfClass:[NSString class]]) return fallback;
    NSNumber *n = map[v];
    if (!n) { *bad = YES; nvlog("static sampler: %s = %s has no Metal equivalent here", key.UTF8String, [v UTF8String]); return fallback; }
    return n.unsignedIntegerValue;
}
static id<MTLSamplerState> nvmtl_static_sampler_from(NSDictionary *st)
{
    NSDictionary *filt = @{ @"Nearest": @(MTLSamplerMinMagFilterNearest), @"Linear": @(MTLSamplerMinMagFilterLinear) };
    NSDictionary *mip = @{ @"None": @(MTLSamplerMipFilterNotMipmapped), @"Nearest": @(MTLSamplerMipFilterNearest),
                           @"Linear": @(MTLSamplerMipFilterLinear) };
    NSDictionary *addr = @{ @"ClampToEdge": @(MTLSamplerAddressModeClampToEdge), @"Repeat": @(MTLSamplerAddressModeRepeat),
                            @"MirroredRepeat": @(MTLSamplerAddressModeMirrorRepeat), @"MirrorRepeat": @(MTLSamplerAddressModeMirrorRepeat), @"ClampToZero": @(MTLSamplerAddressModeClampToZero),
                            @"ClampToBorder": @(MTLSamplerAddressModeClampToBorderColor),
                            @"MirrorClampToEdge": @(MTLSamplerAddressModeMirrorClampToEdge) };
    NSDictionary *cmp = @{ @"Never": @(MTLCompareFunctionNever), @"Less": @(MTLCompareFunctionLess), @"Equal": @(MTLCompareFunctionEqual),
                           @"LessEqual": @(MTLCompareFunctionLessEqual), @"Greater": @(MTLCompareFunctionGreater),
                           @"NotEqual": @(MTLCompareFunctionNotEqual), @"GreaterEqual": @(MTLCompareFunctionGreaterEqual),
                           @"Always": @(MTLCompareFunctionAlways), @"None": @(MTLCompareFunctionNever) };
    NSDictionary *border = @{ @"TransparentBlack": @(MTLSamplerBorderColorTransparentBlack), @"OpaqueBlack": @(MTLSamplerBorderColorOpaqueBlack),
                              @"OpaqueWhite": @(MTLSamplerBorderColorOpaqueWhite) };
    BOOL bad = NO;
    MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
    d.minFilter = (MTLSamplerMinMagFilter)nvmtl_ss_enum(st, @"min_filter", filt, MTLSamplerMinMagFilterNearest, &bad);
    d.magFilter = (MTLSamplerMinMagFilter)nvmtl_ss_enum(st, @"mag_filter", filt, MTLSamplerMinMagFilterNearest, &bad);
    d.mipFilter = (MTLSamplerMipFilter)nvmtl_ss_enum(st, @"mip_filter", mip, MTLSamplerMipFilterNotMipmapped, &bad);
    d.sAddressMode = (MTLSamplerAddressMode)nvmtl_ss_enum(st, @"address_mode_s", addr, MTLSamplerAddressModeClampToEdge, &bad);
    d.tAddressMode = (MTLSamplerAddressMode)nvmtl_ss_enum(st, @"address_mode_t", addr, MTLSamplerAddressModeClampToEdge, &bad);
    d.rAddressMode = (MTLSamplerAddressMode)nvmtl_ss_enum(st, @"address_mode_r", addr, MTLSamplerAddressModeClampToEdge, &bad);
    d.compareFunction = (MTLCompareFunction)nvmtl_ss_enum(st, @"compare_function", cmp, MTLCompareFunctionNever, &bad);
    d.borderColor = (MTLSamplerBorderColor)nvmtl_ss_enum(st, @"border_color", border, MTLSamplerBorderColorTransparentBlack, &bad);
    d.normalizedCoordinates = ![st[@"coordinates"] isEqual:@"Pixel"];
    NSNumber *an = st[@"max_anisotropy"], *lo = st[@"lod_min_clamp"], *hi = st[@"lod_max_clamp"];
    if ([an isKindOfClass:[NSNumber class]]) d.maxAnisotropy = MAX(1u, an.unsignedIntegerValue);
    if ([lo isKindOfClass:[NSNumber class]]) d.lodMinClamp = lo.floatValue;
    if ([hi isKindOfClass:[NSNumber class]]) d.lodMaxClamp = hi.floatValue;
    if (bad) return nil;
    // #460: the plugin's own device; the system default can be another GPU, whose sampler is no BigSurfMTLSamplerState
    return [(id<MTLDevice>)(gNVMTLMainDevice ?: MTLCreateSystemDefaultDevice()) newSamplerStateWithDescriptor:d];
}
static const void *NVMTL_SSAMP_KEY = &NVMTL_SSAMP_KEY;
static NSArray<NSArray *> *nvmtl_static_samplers(BigSurfMTLFunction *fn)
{
    NSArray *cached = objc_getAssociatedObject(fn, NVMTL_SSAMP_KEY);
    if (cached) return cached;
    NSMutableArray *out = [NSMutableArray new];
    @synchronized (fn) {
        cached = objc_getAssociatedObject(fn, NVMTL_SSAMP_KEY);
        if (cached) return cached;
        // #105 N6.3 rule R6: a container's constexpr samplers come from its sidecar, never from translator reflection.
        const BOOL container = nvmtl_blob_kind(fn->_spirv.bytes, fn->_spirv.length) == NVMTL_BLOB_CONTAINER;
        if (container) [out addObjectsFromArray:nvmtl_route_static_samplers(fn)];
        // #110: the function's parsed reflection, shared with nvmtl_embedded_bindings and pipeline creation.
        NSDictionary *refl = (!container && fn->_air && fn->_stage.length) ? nvmtl_function_reflection(fn) : nil;
        NSArray *all = [refl isKindOfClass:[NSDictionary class]] ? refl[@"bindings"] : nil;
        for (NSDictionary *b in [all isKindOfClass:[NSArray class]] ? all : @[]) {
            if (![b isKindOfClass:[NSDictionary class]] || ![b[@"kind"] isEqual:@"StaticSampler"]) continue;
            NSNumber *slot = b[@"metal_index"]; NSDictionary *st = b[@"static_sampler"];
            if (![slot isKindOfClass:[NSNumber class]] || ![st isKindOfClass:[NSDictionary class]]) continue;
            id<MTLSamplerState> s = nvmtl_static_sampler_from(st);
            if (s) [out addObject:@[slot, s]];
            else nvlog("static sampler: %s slot %@ NOT created - it keeps the dummy sampler", fn->_fname.UTF8String, slot);
        }
        if (out.count) nvlog("static sampler: %s binds %lu constexpr sampler(s) with their own state", fn->_fname.UTF8String, (unsigned long)out.count);
        objc_setAssociatedObject(fn, NVMTL_SSAMP_KEY, out, OBJC_ASSOCIATION_RETAIN);
    }
    return out;
}
static int nvmtl_static_samplers_on(void)
{
    static int on = -1;
    if (on < 0) { on = !getenv("NVMTL_NO_STATIC_SAMPLERS");
        nvlog("static sampler: constexpr samplers %s (NVMTL_NO_STATIC_SAMPLERS=%s)", on ? "bind their own state" : "keep the dummy sampler (OLD)",
              getenv("NVMTL_NO_STATIC_SAMPLERS") ?: "unset"); }
    return on;
}

@interface BigSurfMTLEmbeddedPlan : NSObject {
@public
    BOOL wantSampler, storage;
    uint32_t slot;
    NSUInteger ownerIndex, fieldOffset;
    uint32_t dset, dbinding;
    NSNumber *ownerKey;
    NSString *bindingText;
}
@end
@implementation BigSurfMTLEmbeddedPlan
@end
static char nvmtl_embedded_plan_key;
static BOOL nvmtl_spirv_declared(NSData *spv, uint64_t decl[2][8])
{
    memset(decl, 0, 2 * 8 * sizeof(uint64_t));
    const uint32_t *w = (const uint32_t *)spv.bytes; size_t n = spv.length / 4;
    if (!w || n < 5 || w[0] != 0x07230203u) return NO;
    uint32_t bound = w[3]; if (!bound || bound > (1u << 22)) return NO;
    int32_t *set = (int32_t *)malloc(bound * sizeof *set), *bind = (int32_t *)malloc(bound * sizeof *bind);
    if (!set || !bind) { free(set); free(bind); return NO; }
    for (uint32_t k = 0; k < bound; k++) { set[k] = -1; bind[k] = -1; }
    for (size_t i = 5; i < n; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > n) { free(set); free(bind); return NO; }
        if (op == 71 && wc >= 4 && w[i + 1] < bound) {
            if (w[i + 2] == 34) set[w[i + 1]] = (int32_t)w[i + 3]; else if (w[i + 2] == 33) bind[w[i + 1]] = (int32_t)w[i + 3];
        }
        i += wc;
    }
    for (uint32_t k = 0; k < bound; k++)
        if ((set[k] == 0 || set[k] == 1) && bind[k] >= 0 && bind[k] < 512) decl[set[k]][bind[k] >> 6] |= 1ull << (bind[k] & 63);
    free(set); free(bind); return YES;
}
static NSArray<BigSurfMTLEmbeddedPlan *> *nvmtl_embedded_plan(BigSurfMTLFunction *fn) {
    NSArray *cached = objc_getAssociatedObject(fn, &nvmtl_embedded_plan_key);
    if (cached) return cached;
    @synchronized(fn) {
        cached = objc_getAssociatedObject(fn, &nvmtl_embedded_plan_key);
        if (cached) return cached;
        NSMutableArray *plans = [NSMutableArray new];
        uint64_t decl[2][8]; unsigned heapRouted = 0;   // #105 N6.3 rule R8: a container's from its sidecar
        const BOOL haveDecl = nvmtl_blob_kind(fn->_spirv.bytes, fn->_spirv.length) == NVMTL_BLOB_CONTAINER ? nvmtl_route_declared(fn->_spirv, decl)
                                                                                                         : nvmtl_spirv_declared(fn->_spirv, decl);
        for (NSDictionary *entry in nvmtl_embedded_bindings(fn)) {
            NSDictionary *src = entry[@"embedded_source"];
            NSNumber *slotNum = entry[@"metal_index"];
            if (![src isKindOfClass:[NSDictionary class]] || !slotNum) continue;
            BigSurfMTLEmbeddedPlan *plan = [BigSurfMTLEmbeddedPlan new];
            plan->wantSampler = [entry[@"kind"] isEqualToString:@"EmbeddedArgBufferSampler"];
            plan->storage = [entry[@"access"] isKindOfClass:[NSString class]] && [entry[@"access"] isEqualToString:@"Storage"];
            plan->slot = (uint32_t)slotNum.unsignedLongValue;
            plan->ownerIndex = [src[@"buffer_index"] unsignedLongValue];
            plan->fieldOffset = [src[@"field_offset"] unsignedLongValue];
            plan->ownerKey = @(plan->ownerIndex);
            id binding = entry[@"descriptor"][@"binding"];
            plan->bindingText = binding ? [[binding description] copy] : @"(absent)";
            { id ds = entry[@"descriptor"][@"set"];
              plan->dset = [ds respondsToSelector:@selector(unsignedIntValue)] ? [ds unsignedIntValue] : 0;
              plan->dbinding = [binding respondsToSelector:@selector(unsignedIntValue)] ? [binding unsignedIntValue] : UINT32_MAX; }
            if (haveDecl && !plan->wantSampler && plan->dset < 2 && plan->dbinding < 512 &&
                !((decl[plan->dset][plan->dbinding >> 6] >> (plan->dbinding & 63)) & 1)) { heapRouted++; continue; }
            [plans addObject:plan];
        }
        { static _Atomic unsigned said; if (heapRouted && atomic_fetch_add(&said, 1) < 8)
            nvlog("tier2: %s reads %u argument-buffer texture(s) through the bindless heap; %lu field(s) still bound per draw",
                  fn->_fname.UTF8String, heapRouted, (unsigned long)plans.count); }
        cached = [plans copy];
        objc_setAssociatedObject(fn, &nvmtl_embedded_plan_key, cached, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return cached;
    }
}

static BOOL nvmtl_embedded_info_due(_Atomic uint64_t *counter) {
    uint64_t n = atomic_fetch_add_explicit(counter, 1, memory_order_relaxed) + 1;
    return n <= 8 || (n && !(n & (n - 1)));
}
static _Atomic uint64_t nvmtl_embedded_empty_count, nvmtl_embedded_bound_count;
static void nvmtl_clear_embedded_slot(BigSurfMTLCommandBuffer *cb, uint32_t set, uint32_t slot, BOOL sampler) {
    if (sampler) nvmtl_vk_bind_sampler(&cb->_c, set, slot, NULL);
    else {
        nvmtl_vk_bind_texture_view(&cb->_c, set, slot, NULL);
        nvmtl_vk_bind_storage_view(&cb->_c, set, slot, NULL);
    }
}
// The buffer and offset bound at a plan's owner index, from the render encoder's arrays or the compute encoder's map.
static BOOL nvmtl_embedded_owner(nvmtl_bufview bv, BigSurfMTLEmbeddedPlan *plan, BigSurfMTLBuffer *__unsafe_unretained *owner,
                                 NSUInteger *base) {
    if (bv.bufs) {
        if (plan->ownerIndex >= NVMTL_BUFSLOTS || !bv.bufs[plan->ownerIndex]) return NO;
        *owner = bv.bufs[plan->ownerIndex]; *base = bv.offs[plan->ownerIndex]; return YES;
    }
    NSArray *bound = bv.map[plan->ownerKey];
    if (!bound) return NO;
    *owner = bound[0]; *base = [bound[1] unsignedLongValue]; return YES;
}
static void nvmtl_bind_embedded_with(BigSurfMTLCommandBuffer *cb, uint32_t set, BigSurfMTLFunction *fn, nvmtl_bufview bv,
                                     NSArray *statics, NSArray<BigSurfMTLEmbeddedPlan *> *embedded, BOOL retained);
void nvmtl_bind_embedded(BigSurfMTLCommandBuffer *cb, uint32_t set, BigSurfMTLFunction *fn, nvmtl_bufview bv)
{
    if (!cb || !fn) return;
    nvmtl_vk_op_note(NVMTL_OC_EMB_LOOKUP);
    nvmtl_bind_embedded_with(cb, set, fn, bv, nvmtl_static_samplers_on() ? nvmtl_static_samplers(fn) : nil, nvmtl_embedded_plan(fn), NO);
}
// #971: Apple's GL renderer dispatches a compute kernel before each of its draws (fixIndexBuffer); each dispatch looked
// both lists up by association on the function, under the runtime's association lock. The lists are computed once per
// function and never change, and a compute pipeline's function is fixed at its creation, so the pipeline keeps them
// at its first dispatch. A pipeline whose function has neither list touches nothing more per dispatch.
void nvmtl_bind_embedded_cps(BigSurfMTLCommandBuffer *cb, uint32_t set, BigSurfMTLComputePipelineState *ps, nvmtl_bufview bv)
{
    BigSurfMTLFunction *__unsafe_unretained fn = ps ? ps->_function : nil;
    if (!cb || !fn) return;
    if (!__atomic_load_n(&ps->_cembReady, __ATOMIC_ACQUIRE)) {
        @synchronized (ps) {
            if (!ps->_cembReady) {
                ps->_cembFn = fn;
                ps->_cembSamp = nvmtl_static_samplers_on() ? nvmtl_static_samplers(fn) : nil;
                ps->_cembPlan = nvmtl_embedded_plan(fn);
                ps->_cembNone = !ps->_cembSamp.count && !ps->_cembPlan.count;
                __atomic_store_n(&ps->_cembReady, 1, __ATOMIC_RELEASE);
            }
        }
    }
    if (ps->_cembFn != fn) { nvmtl_bind_embedded(cb, set, fn, bv); return; }   // not this pipeline's first function
    if (ps->_cembNone) return;
    nvmtl_bind_embedded_with(cb, set, fn, bv, ps->_cembSamp, ps->_cembPlan, NO);
}
// #405 E: a render pipeline keeps, per stage, its function and that function's two lists, so a draw makes no
// associated-object lookup and no descriptor property call. Both lists are computed once per function and never change
// (nvmtl_static_samplers, nvmtl_embedded_plan), and a pipeline's functions are fixed at its creation.
static void nvmtl_ps_embedded(BigSurfMTLRenderPipelineState *ps)
{
    if (__atomic_load_n(&ps->_embReady, __ATOMIC_ACQUIRE)) return;
    @synchronized (ps) {
        if (ps->_embReady) return;
        BigSurfMTLFunction *fn[2] = { ps->_linkedVert ?: (BigSurfMTLFunction *)ps->_descriptor.vertexFunction,
                                      ps->_linkedFrag ?: (BigSurfMTLFunction *)ps->_descriptor.fragmentFunction };
        for (int k = 0; k < 2; k++) {
            ps->_embFn[k] = fn[k];
            ps->_embSamp[k] = fn[k] && nvmtl_static_samplers_on() ? nvmtl_static_samplers(fn[k]) : nil;
            ps->_embPlan[k] = fn[k] ? nvmtl_embedded_plan(fn[k]) : nil;
            // #460: the per-draw fast forms of the two lists (NVMTLObjects.h)
            const NSUInteger ns = ps->_embSamp[k].count;
            ps->_embNone[k] = !fn[k] || (!ns && !ps->_embPlan[k].count);
            ps->_embNS[k] = 0;
            if (ns && ns <= NVMTL_EMB_FAST && !ps->_embPlan[k].count) {
                for (NSUInteger i = 0; i < ns; i++) {
                    NSArray *pair = ps->_embSamp[k][i];
                    ps->_embSI[k][i] = [pair[0] unsignedIntValue];
                    ps->_embSP[k][i] = &((BigSurfMTLSamplerState *)pair[1])->_s;
                }
                ps->_embNS[k] = (uint8_t)ns;
            }
        }
        __atomic_store_n(&ps->_embReady, 1, __ATOMIC_RELEASE);
    }
}
void nvmtl_bind_embedded_ps(BigSurfMTLCommandBuffer *cb, uint32_t set, BigSurfMTLRenderPipelineState *ps, int stage, nvmtl_bufview bv,
                            NSArray *__strong *kept)
{
    if (!cb || !ps) return;
    nvmtl_ps_embedded(ps);
    const int k = stage & 1;
    if (ps->_embNone[k]) return;   // #460: nothing to bind, and no Objective-C object touched per draw
    // #460: the pipeline holds both lists for its lifetime, so the draw reads them unretained
    NSArray *__unsafe_unretained statics = ps->_embSamp[k];
    // the list's samplers are in the resource set already when this encoder put this list there under the same _gen
    const BOOL retained = statics.count && kept && *kept == statics;
    if (retained && ps->_embNS[k]) {   // #460: static samplers only, from the C arrays
        for (unsigned i = 0; i < ps->_embNS[k]; i++)
            if (nvmtl_vk_bind_sampler(&cb->_c, set, ps->_embSI[k][i], ps->_embSP[k][i]))
                nvlog("static sampler slot %u: bind FAILED", ps->_embSI[k][i]);
        return;
    }
    nvmtl_bind_embedded_with(cb, set, ps->_embFn[k], bv, statics, ps->_embPlan[k], retained);
    if (kept && statics.count && *kept != statics) *kept = statics;
}
static void nvmtl_bind_embedded_with(BigSurfMTLCommandBuffer *cb, uint32_t set, BigSurfMTLFunction *fn, nvmtl_bufview bv,
                                     NSArray *statics, NSArray<BigSurfMTLEmbeddedPlan *> *embedded, BOOL retained)
{
    for (NSArray *pair in statics) {
        BigSurfMTLSamplerState *s = pair[1];
        if (!retained) nvmtl_retain_resource(cb, s);
        if (nvmtl_vk_bind_sampler(&cb->_c, set, [pair[0] unsignedIntValue], &s->_s))
            nvlog("static sampler slot %@: bind FAILED", pair[0]);
    }
    if (!embedded.count) return;
    extern int nvmtl_vk_emb_same(nvk_cmdbuf *, uint32_t, const void *, const uint64_t *, uint32_t);
    extern void nvmtl_vk_emb_note(nvk_cmdbuf *, uint32_t, const void *, const uint64_t *, uint32_t);
    uint64_t embKey[480]; uint32_t embN = 0; BOOL embKeyed = embedded.count * 3 <= 480, embSurf = NO;
    if (embKeyed) {
        for (BigSurfMTLEmbeddedPlan *plan in embedded) {
            BigSurfMTLBuffer *__unsafe_unretained owner = nil; NSUInteger base = 0;
            if (!nvmtl_embedded_owner(bv, plan, &owner, &base)) { embKeyed = NO; break; }
            size_t msize = owner->_b.size;
            if (!owner->_b.map || base > msize || plan->fieldOffset > msize - base || sizeof(uint64_t) > msize - base - plan->fieldOffset) { embKeyed = NO; break; }
            uint64_t h = 0; memcpy(&h, (const uint8_t *)owner->_b.map + base + plan->fieldOffset, sizeof h);
            embKey[embN++] = (uint64_t)(uintptr_t)(__bridge void *)owner; embKey[embN++] = base; embKey[embN++] = h;
        }
        if (embKeyed && nvmtl_vk_emb_same(&cb->_c, set, (__bridge void *)fn, embKey, embN)) return;
    }

    for (BigSurfMTLEmbeddedPlan *plan in embedded) {
        BOOL wantSampler = plan->wantSampler;
        const char *what = wantSampler ? "sampler" : "texture";
        uint32_t slot = plan->slot;
        NSUInteger ownerIndex = plan->ownerIndex;
        NSUInteger fieldOffset = plan->fieldOffset;

        BigSurfMTLBuffer *__unsafe_unretained owner = nil; NSUInteger base = 0;
        if (!nvmtl_embedded_owner(bv, plan, &owner, &base)) {
            nvlog("embedded %s slot %u: buffer(%lu) is not bound on this encoder — NOT BOUND",
                  what, slot, (unsigned long)ownerIndex);
            nvmtl_clear_embedded_slot(cb, set, slot, wantSampler); continue;
        }
        size_t msize = owner->_b.size;
        if (!owner->_b.map || base > msize || fieldOffset > msize - base ||
            sizeof(uint64_t) > msize - base - fieldOffset) {
            nvlog("embedded %s slot %u: buffer(%lu) offset %lu+%lu does not fit its %zu-byte mapping — REFUSED",
                  what, slot, (unsigned long)ownerIndex, (unsigned long)base,
                  (unsigned long)fieldOffset, owner->_b.size);
            nvmtl_clear_embedded_slot(cb, set, slot, wantSampler); continue;
        }
        uint64_t handle = 0;
        memcpy(&handle, (const uint8_t *)owner->_b.map + base + fieldOffset, sizeof handle);
        if (!handle) {
            if (nvmtl_embedded_info_due(&nvmtl_embedded_empty_count))
                nvlog("embedded %s slot %u: buffer(%lu)+%lu holds a zero handle — binding cleared",
                      what, slot, (unsigned long)ownerIndex, (unsigned long)fieldOffset);
            nvmtl_clear_embedded_slot(cb, set, slot, wantSampler); continue;
        }
        id resource = nvmtl_resid_lookup(handle);
        if (!resource) {
            nvlog("embedded %s slot %u: handle 0x%llx resolves to nothing — released, or never ours; REFUSED",
                  what, slot, (unsigned long long)handle);
            nvmtl_clear_embedded_slot(cb, set, slot, wantSampler); continue;
        }
        if (wantSampler != ((handle & NVMTL_RESID_SAMPLER) != 0)) {
            nvlog("embedded slot %u: the field wants a %s but handle 0x%llx is the other kind — REFUSED",
                  slot, what, (unsigned long long)handle);
            nvmtl_clear_embedded_slot(cb, set, slot, wantSampler); continue;
        }
        if (nvmtl_embedded_info_due(&nvmtl_embedded_bound_count)) {
            const char *bindStr = plan->bindingText.UTF8String;
            nvlog("embedded %s slot %u -> module binding %s (buffer(%lu)+%lu, handle 0x%llx) BOUND",
                  what, slot, bindStr,
                  (unsigned long)ownerIndex, (unsigned long)fieldOffset, (unsigned long long)handle);
        }
        if (wantSampler) {
            BigSurfMTLSamplerState *s = resource;
            nvmtl_retain_resource(cb, s);
            if (nvmtl_vk_bind_sampler(&cb->_c, set, slot, &s->_s))
                nvlog("embedded sampler slot %u: bind FAILED", slot);
        } else {
            BigSurfMTLTexture *t = resource;
            nvmtl_retain_resource(cb, t);
            nvmtl_surface_in_for_cb(cb, t);
            { BigSurfMTLTexture *sr = t->_parent ? t->_parent : t; if (sr->_surf) embSurf = YES; }
            void *view = [t nvsampleview];
            if (nvmtl_vk_bind_texture_view(&cb->_c, set, slot, view))
                nvlog("embedded texture slot %u: bind FAILED", slot);
            else if (cb->_c.pt_use)
                nvmtl_pt_note_texture(&cb->_c, set, slot, t, view,
                                      NVMTL_PT_ARGUMENT | (set == NVMTL_SET_VERTEX ? NVMTL_PT_VERTEX : NVMTL_PT_FRAGMENT));
            void *sv = nvmtl_storage_view_for(cb, t, plan->storage);
            if (sv && !t->_stex) embSurf = YES;   // a twin is copied in and out per encoder: never skip this binding
            nvmtl_vk_bind_storage_view(&cb->_c, set, slot, sv);
        }
    }
    nvmtl_vk_emb_note(&cb->_c, set, (embKeyed && !embSurf) ? (__bridge void *)fn : NULL, embKey, embN);
}
