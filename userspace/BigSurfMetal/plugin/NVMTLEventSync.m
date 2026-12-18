/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#include "nvmtl_submit_order.h"
#include "nvmtl_recover.h"
@interface BigSurfMTLQueueReservation : NSObject { @public __weak BigSurfMTLCommandBuffer *buffer; } @end
@implementation BigSurfMTLQueueReservation @end
@interface BigSurfMTLSubmissionPart : NSObject {
@public
    nvk_cmdbuf commands;
    NSSet *resources, *surfaces;
    nvmtl_rect_tab rects;   // surface -> what its commands write; the keys are in surfaces
    NSArray *scratch;
    id waitEvent, signalEvent;
    uint64_t value;
    unsigned encoders;
    NSArray *signals;
    nvmtl_inflight *inflight;
    unsigned *own;       // #921: the owning buffer's _gsubOwn while inflight is set
    int aheadFailed;
    int loss;            // #624: NVMTL_LOSS_* of its failed submit or finish (nvmtl_vk_inflight_loss)
    BOOL holdsSchedule;
    BOOL waitFolded;
    BOOL aheadEmpty;
}
@end
static _Atomic unsigned gsub_inflight;
static _Atomic unsigned long long gsub_ahead, gsub_peak;
static NSMutableArray *nvmtl_quarantined_parts;
static _Atomic unsigned nvmtl_quarantined_n;   // #624: read by the backend's recovery line without the class lock
unsigned nvmtl_quarantined_count(void) { return atomic_load(&nvmtl_quarantined_n); }
// #624 (nvmtl_recover.h): a part lost with the exec queue. The buffer that saw the loss gets Metal's
// MTLCommandBufferErrorTimeout, "Caused GPU Timeout Error"; the others on the replaced queue
// MTLCommandBufferErrorInternal, "Discarded (victim of GPU error/recovery)", as Metal maps IOAccel's errors. nil when
// the backend is off or the failure is not a loss.
static NSError *nvmtl_loss_error(int loss) {
    const char *text = nvmtl_loss_mtl_text(loss);
    if (!text) return nil;
    return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:nvmtl_loss_mtl_code(loss)
                           userInfo:@{NSLocalizedDescriptionKey:@(text)}];
}
static BOOL nvmtl_is_loss_error(NSError *e) {
    if (![e.domain isEqualToString:MTLCommandBufferErrorDomain]) return NO;
    for (int loss = NVMTL_LOSS_VICTIM; loss <= NVMTL_LOSS_GUILTY; loss++)
        if (e.code == nvmtl_loss_mtl_code(loss) && [e.localizedDescription isEqualToString:@(nvmtl_loss_mtl_text(loss))]) return YES;
    return NO;
}
// WindowServer, or NVMTL_SCHEDULE_AFTER_SURFACE_WRITES=1 (0 turns it off there).
static bool nvmtl_schedule_after_surface_writes(void) {
    static int after = -1;
    if (after < 0) { const char *e = getenv("NVMTL_SCHEDULE_AFTER_SURFACE_WRITES"); after = e ? e[0] == '1' : bs_trial_process(); }
    return after;
}
static int nvmtl_gsub_finish(BigSurfMTLSubmissionPart *part) {
    nvmtl_inflight *const f = part->inflight;
    part->inflight = NULL;
    const int r = nvmtl_vk_submit_finish(f);
    part->loss = nvmtl_vk_inflight_loss(f);
    if (part->own) { __atomic_fetch_sub(part->own, 1, __ATOMIC_RELAXED); part->own = NULL; }
    atomic_fetch_sub(&gsub_inflight, 1);
    if (r == 0) nvmtl_vk_inflight_free(f);
    return r;
}
@interface BigSurfMTLPendingSurfaceWrite : NSObject {
@public __weak BigSurfMTLCommandBuffer *buffer; __weak BigSurfMTLTexture *texture; __weak id queue; uint32_t seed;
}
@end
@implementation BigSurfMTLPendingSurfaceWrite @end
// The last committed write of each surface plane per queue, under the class lock. #421: keyed by the surface first
// (surface key -> one entry per queue that wrote it), so the check a surface input makes at bind time is one lookup
// instead of an enumeration of every queue (which allocated an enumerator per bind); entries are reused when the same
// queue writes the surface again. Buffer, texture and queue references are weak. An abandoned recording is never
// registered; completion clears committed entries without retaining VRAM.
static NSMutableDictionary<NSNumber *, NSMutableArray<BigSurfMTLPendingSurfaceWrite *> *> *nvmtl_surface_writers;
static NSNumber *nvmtl_surface_writer_key(BigSurfMTLTexture *t) {
    return @(nvmtl_surface_writer_key_of((uint32_t)IOSurfaceGetID(t->_surf), (uint64_t)t->_plane));
}
static BOOL nvmtl_surface_pending_write(BigSurfMTLCommandBuffer *cb, BigSurfMTLTexture *t) {
    if (!cb || !t || !t->_surf) return NO;
    @synchronized ([BigSurfMTLCommandBuffer class]) {
        for (BigSurfMTLPendingSurfaceWrite *write in nvmtl_surface_writers[nvmtl_surface_writer_key(t)]) {
            BigSurfMTLCommandBuffer *writer = write->buffer;
            BigSurfMTLTexture *backing = write->texture;
            const BOOL sameBacking = backing && (backing == t || (backing->_vramOn && t->_vramOn));
            if (writer && writer != cb && sameBacking && write->seed == IOSurfaceGetSeed(t->_surf)) return YES;
        }
        return NO;
    }
}
static void nvmtl_surface_register_writes(BigSurfMTLCommandBuffer *cb) {
    // The same lock as pending_write and finish_writes, taken here too: the map is shared with the completion thread, and
    // its one caller holding this (recursive) lock today must not be what keeps WindowServer's heap intact.
    @synchronized ([BigSurfMTLCommandBuffer class]) {
        if (!nvmtl_surface_writers) nvmtl_surface_writers = [NSMutableDictionary new];
        for (BigSurfMTLSubmissionPart *part in cb->_parts) for (BigSurfMTLTexture *t in part->surfaces) {
            if (!t->_surf) continue;
            bs_trace_surface(t->_surf, (unsigned)t->_plane, 6, 0, cb->_bsTraceID);
            NSNumber *key = nvmtl_surface_writer_key(t);
            NSMutableArray<BigSurfMTLPendingSurfaceWrite *> *writes = nvmtl_surface_writers[key];
            if (!writes) { writes = [NSMutableArray new]; nvmtl_surface_writers[key] = writes; }
            BigSurfMTLPendingSurfaceWrite *write = nil;
            for (NSUInteger i = writes.count; i-- > 0;) {   // this queue's entry is reused; entries whose writer is gone go
                BigSurfMTLPendingSurfaceWrite *w = writes[i];
                id q = w->queue; BigSurfMTLCommandBuffer *writer = w->buffer;
                if (q == cb->_queue && !write) write = w;
                else if (!q || !writer) [writes removeObjectAtIndex:i];
            }
            if (!write) { write = [BigSurfMTLPendingSurfaceWrite new]; [writes addObject:write]; }
            write->queue = cb->_queue; write->buffer = cb; write->texture = t; write->seed = IOSurfaceGetSeed(t->_surf);
        }
    }
}
static void nvmtl_surface_finish_writes(BigSurfMTLCommandBuffer *cb) {
    @synchronized ([BigSurfMTLCommandBuffer class]) {
        // completed parts are NSNull in cb->_parts by now: every entry is checked, as the queue's map was before. Emptied
        // keys are removed after the walk, up to 32 per walk (the map is small: completion clears it)
        enum { BATCH = 32 };
        __unsafe_unretained NSNumber *empty[BATCH]; NSUInteger ne;
        do {
            ne = 0;
            for (NSNumber *key in nvmtl_surface_writers) {
                NSMutableArray<BigSurfMTLPendingSurfaceWrite *> *writes = nvmtl_surface_writers[key];
                for (NSUInteger i = writes.count; i-- > 0;) {
                    BigSurfMTLPendingSurfaceWrite *w = writes[i];
                    BigSurfMTLCommandBuffer *writer = w->buffer;
                    id q = w->queue;
                    if (!q || (q == cb->_queue && (!writer || writer == cb))) [writes removeObjectAtIndex:i];
                }
                if (!writes.count && ne < BATCH) empty[ne++] = key;
            }
            for (NSUInteger k = 0; k < ne; k++) [nvmtl_surface_writers removeObjectForKey:empty[k]];
        } while (ne == BATCH);
    }
}

@implementation BigSurfMTLSubmissionPart
- (void)dealloc {
    nvmtl_rect_tab_free(&rects);
    if (inflight) {
        nvlog("commit: G-SUB BUG - a part submitted ahead reached dealloc unfinished; finishing it now");
        if (nvmtl_gsub_finish(self) != 0) {
            (void)CFBridgingRetain(resources); (void)CFBridgingRetain(surfaces); (void)CFBridgingRetain(scratch);
            memset(&commands, 0, sizeof commands);
            return;
        }
    }
    if (commands.cb) nvmtl_vk_cmd_abandon(&commands);
}
@end

static NSMutableArray<BigSurfMTLCommandBuffer *> *nvmtl_pending_buffers;
static BOOL nvmtl_pumping;
// Two locks order submission (#1045).
// The class lock, @synchronized([BigSurfMTLCommandBuffer class]), guards the tables every thread reads: each queue's
// _reservations, nvmtl_pending_buffers, the pump's flags, nvmtl_advancing, nvmtl_surface_writers, and a buffer's
// commit (_committed is set and its last part sealed in one section). An IOSurface bind takes it for the
// pending-write lookup, so with asynchronous commit it is not held across the exec or write-fence ioctl.
// nvmtl_submit_gate serializes the threads that submit parts without waiting (submit at commit, the worker's ahead
// pass, an early point) and guards what only they touch: a committed buffer's _nextSubmit and _aheadComplete, its
// unsubmitted parts, and nvmtl_evfold_submitted. A submitter holds the gate across the ioctls and takes the class lock
// inside it only to copy a queue's order. The worker takes a buffer out of the submitters' hands by setting
// nvmtl_advancing under both locks, and then runs nvmtlAdvancePart for it under neither.
// Order: gate, then class lock. Nothing that holds the class lock takes the gate.
// Recursive, as the class lock is: a release inside a submit can run a command buffer's dealloc on this thread.
static pthread_mutex_t nvmtl_submit_gate = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
static void nvmtl_pump_buffers(void);
static BOOL nvmtl_async_commit_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_ASYNC_COMMIT"); on = !(e && e[0] == '0');
        nvlog("commit: %s (NVMTL_ASYNC_COMMIT=%s)", on ? "ASYNC (default) - execution worker, submit ahead, queue capacity enforced" : "synchronous (NVMTL_ASYNC_COMMIT=0)", e ? e : "unset"); }
    return on;
}
static _Atomic unsigned long long gSkipEmpty;
static int nvmtl_skip_empty_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_SKIP_EMPTY"); on = !(e && e[0] == '0');
        nvlog("commit: empty submission parts %s (NVMTL_SKIP_EMPTY=%s)", on ? "are NOT submitted" : "are submitted as before b78", e ? e : "unset"); }
    return on;
}

@implementation BigSurfMTLCommandBuffer (EventSubmission)
- (void)nvmtlReserveQueue {
    if (_reservation) return;
    BigSurfMTLQueueReservation *r = [BigSurfMTLQueueReservation new]; r->buffer = self;
    _reservation = r;
    if (!_queue->_reservations) _queue->_reservations = [NSMutableArray new];
    [_queue->_reservations addObject:r];
}
- (void)nvmtlReleaseReservation {
    if (_reservation) [_queue->_reservations removeObjectIdenticalTo:_reservation];
    _reservation = nil;
}
- (void)nvmtlSealPartWithSignal:(id)event value:(uint64_t)value restart:(BOOL)restart {
    if (!_parts) _parts = [NSMutableArray new];
    nvmtl_g79_flush(self);
    BigSurfMTLSubmissionPart *part = [BigSurfMTLSubmissionPart new];
    _parkClearFolded += _c.park_clear_folded;
    part->commands = _c;
    memset(&_c, 0, sizeof(_c));
    part->resources = [(BigSurfMTLResSet *)_resources nvmtlTakeAll]; part->surfaces = [_surfDirty copy]; part->rects = nvmtl_rect_tab_take(&_surfRects);
    if (!_bsTraceID && (bs_trace_active() || part->commands.pt_req)) _bsTraceID = bs_trace_command_id();
    if (part->commands.pt_req) part->commands.pt_command = _bsTraceID;
    if (bs_trace_active()) for (BigSurfMTLTexture *t in part->surfaces) { BigSurfMTLTexture *r = t->_parent ?: t; if (r->_surf) bs_trace_surface(r->_surf, (unsigned)r->_plane, 1, 0, _bsTraceID); }
    // Another process may read an IOSurface once its writer is scheduled, and nothing orders its queue after ours.
    // WindowServer's scheduled handler issues the display transaction, and BigSurfAccel waits on the surface's write
    // fence: a part that writes a surface holds the scheduled state until it is submitted with that fence recorded.
    BigSurfMTLTexture *drawable = _present ? (_present->_parent ?: _present) : nil;
    if (nvmtl_schedule_after_surface_writes())
        for (BigSurfMTLTexture *s in part->surfaces) if (s != drawable) part->holdsSchedule = YES;
    if (part->holdsSchedule) { [_completionCondition lock]; _surfaceHolds++; [_completionCondition unlock]; }
    part->scratch = [_scratch copy]; part->signalEvent = event; part->value = value;
    part->encoders = _nEnc - _nEncSealed; _nEncSealed = _nEnc;
    if (_g79Sig.count) { part->signals = [_g79Sig copy]; [_g79Sig removeAllObjects]; }
    [_parts addObject:part];
    [_surfDirty removeAllObjects]; [_scratch removeAllObjects];
    // The repeated-setBytes cache points at ring chunks without owning them; the part now owns those chunks and frees
    // them when it completes, which can happen while this command buffer is still being encoded. A cache entry that
    // outlived its chunk was bound and retained again by the next identical setBytes, and the compute encoder's binding
    // table later released a freed object (mediaanalysisd under MPS convolution, endEncoding / .cxx_destruct).
    memset(_g79BRing, 0, sizeof _g79BRing); memset(_g79BLen, 0, sizeof _g79BLen);
    // Recording goes on after this seal, and the encoders' binding tables still name these resources by raw Vulkan
    // handle: a later dispatch snapshots them again without rebinding. The command buffer keeps holding them until it
    // completes, as Metal's do. WAS: only the part held them, so a texture the app had released died when that part
    // completed and the next dispatch wrote its destroyed image view (NVK abort in get_sampled_image_view_desc under
    // nvk_UpdateDescriptorSets: mediaanalysisd, Safari, wallpapers).
    if (restart) for (id o in (BigSurfMTLResSet *)part->resources) [(BigSurfMTLResSet *)_resources addObject:o];
    const unsigned ptSample = _c.pt_sample;   // #920: the buffer stays sampled across its parts
    if (restart && nvmtl_vk_cmd_begin(&_queue->_q, &_c)) {
        _cbError = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorOutOfMemory
            userInfo:@{NSLocalizedDescriptionKey:@"Could not allocate recording after event boundary"}];
    }
    if (restart) _c.pt_sample = ptSample;
}
- (void)nvmtlRecordWait:(id)event value:(uint64_t)value {
    if (!event || _committed) return;
    _earlyPerm |= NVMTL_EARLY_E5_EVENT;   // #123 E5: an early part never promises or waits on an event
    if (nvmtl_g79_on(NVMTL_G79_EV)) {
        BOOL self_ = NO;
        for (NSArray *p in _g79Promised) if (p[0] == event && [p[1] unsignedLongLongValue] >= value) { self_ = YES; break; }
        BOOL held = !self_ && [event respondsToSelector:@selector(signaledValue)]
            && ((uint64_t(*)(id,SEL))objc_msgSend)(event, @selector(signaledValue)) >= value;
        if (self_ || held) {
            if (_g79C2C && nvmtl_g79_on(NVMTL_G79_WFOLD)) { _g79Owed = YES; nvmtl_g79_count(G79C_WAITFOLD); }
            else if (_c.cb) { nvmtl_vk_cmd_barrier(&_c); _g79Owed = NO; _g79C2C = NO; }
            nvmtl_g79_count(self_ ? G79C_WAITSELF : G79C_WAITHELD);
            return;
        }
        nvmtl_g79_count(G79C_WAITSPLIT);
    }
    [self nvmtlSealPartWithSignal:nil value:0 restart:YES];
    BigSurfMTLSubmissionPart *part = [BigSurfMTLSubmissionPart new];
    part->waitEvent = event; part->value = value; [_parts addObject:part];
}
- (void)nvmtlRecordSignal:(id)event value:(uint64_t)value {
    if (!event || _committed) return;
    _earlyPerm |= NVMTL_EARLY_E5_EVENT;
    if (nvmtl_g79_on(NVMTL_G79_EV)) {
        if (!_g79Sig) _g79Sig = [NSMutableArray new];
        if (!_g79Promised) _g79Promised = [NSMutableArray new];
        [_g79Sig addObject:@[event, @(value)]]; [_g79Promised addObject:@[event, @(value)]];
        nvmtl_g79_count(G79C_SIGRIDE);
        return;
    }
    [self nvmtlSealPartWithSignal:event value:value restart:YES];
}
- (void)nvmtlDispatchHandlers:(NSArray *)handlers scheduled:(BOOL)scheduled {
    if (!handlers.count) return;
    dispatch_queue_t order;
    dispatch_queue_t target;
    // the class, not the queue: apps may hold @synchronized(queue) while they wait for this command buffer
    @synchronized ([BigSurfMTLCommandQueue class]) {
        if (!_queue->_callbackOrderQueue)
            _queue->_callbackOrderQueue = dispatch_queue_create("com.nvmtl.command-callbacks", DISPATCH_QUEUE_SERIAL);
        order = _queue->_callbackOrderQueue;
        target = _queue->_completionQueue ?: dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    }
    for (NSUInteger i = 0; i < handlers.count; ++i) {
        dispatch_group_enter(_callbackGroup);
        if (scheduled) dispatch_group_enter(_scheduledGroup);
    }
    dispatch_block_t run = ^{
        dispatch_sync(target, ^{
            for (MTLCommandBufferHandler handler in handlers) {
                handler(self);
                if (scheduled) dispatch_group_leave(self->_scheduledGroup);
                dispatch_group_leave(self->_callbackGroup);
            }
        });
    };
    // #416: the committing thread of commitAndWaitUntilSubmitted would block in waitUntilScheduled until another thread
    // ran these; dispatch_sync keeps the order queue's order and the completion queue's exclusion and runs the block on
    // this thread. A caller already on either queue deadlocked the same way before (it waited for a block that queue
    // had to run).
    if (scheduled && _schedSyncing) dispatch_sync(order, run);
    else dispatch_async(order, run);
}
- (void)nvmtlMarkScheduled {
    // #123 early submit: never scheduled before commit, whatever submitted a part. Only the early path may get here.
    if (!_committed) { if (!_earlyInPoint) atomic_fetch_add_explicit(&g_early_sched_pre, 1, memory_order_relaxed); return; }
    [_completionCondition lock];
    if (!_surfaceHolds && !_wasScheduled) {
        _wasScheduled = YES; _cbstatus = MTLCommandBufferStatusScheduled;
        // Apple's Metal HUD: the submit (kernel start) to now (scheduled). Under the lock, so it is sent before the
        // completion (nvmtlFinishExecution comes here first); FramePacing queues the event and calls nothing back.
        if (_fp.on) {
            const uint64_t now = mach_absolute_time(), ks = _legacyKernelStart ? nvmtl_fp_mat_now(_legacyKernelStart) : _fsCommit;
            nvmtl_fp_scheduled(&_fp, &g_nvmtl_fp, (__bridge void *)self, ks && ks <= now ? ks : now, now);
        }
        [_completionCondition broadcast];
        NSArray *handlers = [_scheduledHandlers copy]; [_scheduledHandlers removeAllObjects];
        // #416: run them on this thread when it is the one commitAndWaitUntilSubmitted will block, but only once its
        // commit has returned (nvmtlRunDeferredScheduled): a caller here can hold @synchronized([BigSurfMTLCommandBuffer
        // class]) (the synchronous pump, an early point), and the order queue's previous block can end in an earlier
        // command buffer's dealloc, which takes that lock, so dispatch_sync on the order queue from here can deadlock.
        // Completed handlers wait behind them.
        if (handlers.count && _schedWaiter && pthread_equal(_schedWaiter, pthread_self())) {
            _schedSyncing = YES; _schedDeferred = handlers;
        } else [self nvmtlDispatchHandlers:handlers scheduled:YES];
    }
    [_completionCondition unlock];
}
- (void)nvmtlRunDeferredScheduled {
    [_completionCondition lock];
    NSArray *handlers = _schedDeferred; _schedDeferred = nil;
    [_completionCondition unlock];
    if (!handlers) return;
    [self nvmtlDispatchHandlers:handlers scheduled:YES];   // dispatch_sync: _schedSyncing is still set
    [_completionCondition lock];
    _schedSyncing = NO;
    NSArray *done = _schedLateDone; _schedLateDone = nil;
    [_completionCondition broadcast]; [_completionCondition unlock];
    if (done) { [self nvmtlDispatchHandlers:done scheduled:NO]; dispatch_group_leave(_callbackGroup); }
}
// YES when every surface the part writes is the surface's own pages and has the submit's fence recorded in
// BigSurfXe. A copy-out surface or a refused registration is ordered by publication instead.
- (BOOL)nvmtlRegisterWrites:(BigSurfMTLSubmissionPart *)part inflight:(nvmtl_inflight *)f index:(unsigned long)index {
    BOOL all = YES;
    for (BigSurfMTLTexture *t in part->surfaces) {
        BigSurfMTLTexture *r = t->_parent ?: t;
        if (!r->_surf) continue;
        const int rc = r->_hostOn ? nvmtl_vk_surface_write_fence(f, IOSurfaceGetID(r->_surf)) : -1;
        bs_trace_part(r->_surf, (unsigned)r->_plane, 10, rc, _bsTraceID, index);
        if (rc) all = NO;
    }
    return all;
}
- (void)nvmtlReleaseHold:(BigSurfMTLSubmissionPart *)part {
    [_completionCondition lock];
    const BOOL held = part->holdsSchedule;
    if (held) { part->holdsSchedule = NO; if (_surfaceHolds) _surfaceHolds--; }
    [_completionCondition unlock];
    if (held) [self nvmtlMarkScheduled];
}
- (void)nvmtlCollectDeviceTiming:(nvk_cmdbuf *)commands {
    if (!commands->timing.valid) { _gpuTimingInvalid = YES; return; }
    if (!_gpuTimingSeen) { _gpuTiming = commands->timing; _gpuTimingSeen = YES; }
    else {
        _gpuTiming.end_tick = commands->timing.end_tick;
        _gpuTiming.host_after_ns = commands->timing.host_after_ns;
    }
}
- (void)nvmtlFinishExecution:(NSError *)error {
    [_completionCondition lock]; _surfaceHolds = 0; [_completionCondition unlock];
    [self nvmtlMarkScheduled];
    for (NSUInteger i = _nextPart; i < _parts.count; i++) {
        BigSurfMTLSubmissionPart *p = _parts[i];
        if (![p isKindOfClass:[BigSurfMTLSubmissionPart class]] || !p->inflight) continue;
        int result = nvmtl_gsub_finish(p);
        bs_trace_part(NULL, 0, 9, result, _bsTraceID, i);
        if (!result) bs_trace_gpu(_bsTraceID, i, &p->commands.timing);
        if (!result) [self nvmtlCollectDeviceTiming:&p->commands];
        else _gpuTimingInvalid = YES;
        if (result == -2) {
            if (!nvmtl_quarantined_parts) nvmtl_quarantined_parts = [NSMutableArray new];
            atomic_fetch_add(&nvmtl_quarantined_n, 1);
            [nvmtl_quarantined_parts addObject:p];
        }
    }
    // #624: a buffer lost with the exec queue still presents its drawables once, as Metal's presentDrawable (a
    // scheduled handler) does; the frame shows what the surface holds and the client redraws.
    if (!error || nvmtl_is_loss_error(error)) {
        for (dispatch_block_t action in _presentations) action();   // the frame meter counts them at the drawable
    }
    [_presentations removeAllObjects]; _present = nil;
    double deviceStart = 0, deviceEnd = 0;
    if (!error && _gpuTimingSeen && !_gpuTimingInvalid)
        (void)nvmtl_vk_interval_seconds(&_gpuTiming, &deviceStart, &deviceEnd);
    if (!error) nvmtl_video_reads_completed(self);
    else _videoReads = nil;
    nvmtl_surface_finish_writes(self);
    if (_earlySubmitted && deviceStart) deviceStart = nvmtl_early_clamp_start(deviceStart, deviceEnd, _earlyCommitSec);
    if (!error) nvmtl_fstat_done(_bsCreated, _fsCommit, deviceStart, deviceEnd, _fsW, _fsH, _fsFmt, _fsPasses, _fsDraws, _fsClears, _fsKind,
                                 _fsPx, _fsClearPx, _fsHostPx);   // #428
    [_completionCondition lock];
    _gpuStart = deviceStart; _gpuEnd = deviceEnd;
    _legacyKernelEnd = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
    _cbError = error; _cbstatus = error ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
    _executionDone = YES;
    [_completionCondition unlock];
    if (_fp.on)   // Apple's Metal HUD: the GPU interval, 0 without one (FramePacing still retires the buffer)
        nvmtl_fp_completed(&_fp, &g_nvmtl_fp, (__bridge void *)self, mach_absolute_time(), nvmtl_fp_mat_now(deviceStart),
                           nvmtl_fp_mat_now(deviceEnd));
    [_parts removeAllObjects];
    // A finished command buffer lets go of everything only its GPU work needed: the setBytes ring and the scratch
    // buffers it filled, and any resources still listed on it. Apple's command buffers do the same. An app's
    // autorelease pool can keep thousands of finished command buffers alive during a long loop (Geekbench 7 does),
    // and holding these until the command buffer itself died filled VRAM until allocations were refused.
    [_scratch removeAllObjects]; _e78Ring = nil; _e78RingOff = 0; memset(_g79BRing, 0, sizeof _g79BRing);
    [(BigSurfMTLResSet *)_resources removeAllObjects]; [_stTwins removeAllObjects];
    // Applications may retain completed command buffers. Pending overwrite
    // bookkeeping must not keep their IOSurfaces and VRAM alive indefinitely.
    [_surfOverwrites removeAllObjects]; _surfOverwrites = nil;
    if (!error) nvmtl_res2_cb_done(self);
    [self nvmtlReleaseCapacity];
}
- (void)nvmtlFinishCallbacks {
    [_completionCondition lock];
    NSArray *handlers = [_handlers copy]; [_handlers removeAllObjects];
    // #416: the scheduled handlers are queued first. The execution thread gets here holding the class lock, so it
    // does not wait for them: the committing thread queues these after its own (one group entry stands for them)
    if (_schedSyncing && handlers.count) { _schedLateDone = handlers; dispatch_group_enter(_callbackGroup); }
    else [self nvmtlDispatchHandlers:handlers scheduled:NO];
    _completionReady = YES;
    [_completionCondition broadcast]; [_completionCondition unlock];
}
static unsigned nvmtl_gsub_cap(void) {
    static int cap = -1;
    if (cap < 0) { const char *e = getenv("NVMTL_GSUB_INFLIGHT"); int v = e ? atoi(e) : 16;
        cap = v < 1 ? 1 : v > 32 ? 32 : v;
        nvlog("commit: G-SUB submit-ahead %s, at most %d parts in flight (NVMTL_GSUB_INFLIGHT=%s)",
              nvmtl_async_commit_on() && nvmtl_g79_on(NVMTL_G79_SUB) ? "ON" : "off", cap, e ? e : "unset"); }
    return (unsigned)cap;
}
static BOOL nvmtl_gsub_ahead_on(void) { return nvmtl_async_commit_on() && nvmtl_g79_on(NVMTL_G79_SUB) && nvmtl_gsub_cap(); }
static NSMapTable *nvmtl_evfold_submitted;
static _Atomic unsigned long long gEvFold, gEvFoldEmpty;
static BOOL nvmtl_evfold_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_EVFOLD"); on = !(e && e[0] == '0');
        nvlog("commit: sub1 EVFOLD %s - an event wait whose signal is already in the channel %s (NVMTL_EVFOLD=%s)",
              on ? "ON" : "off", on ? "is ordered by the channel, no CPU hold" : "is held until the CPU reads the signal", e ? e : "unset"); }
    return on;
}
static uint64_t nvmtl_evfold_promised(id event) {
    return event ? [[nvmtl_evfold_submitted objectForKey:event] unsignedLongLongValue] : 0;
}
static void nvmtl_evfold_promise(id event, uint64_t value) {
    if (!event || !nvmtl_evfold_on()) return;
    if (!nvmtl_evfold_submitted) nvmtl_evfold_submitted = [NSMapTable weakToStrongObjectsMapTable];
    if (value > nvmtl_evfold_promised(event)) [nvmtl_evfold_submitted setObject:@(value) forKey:event];
}
static void nvmtl_evfold_promise_part(BigSurfMTLSubmissionPart *part) {
    if (part->signalEvent) nvmtl_evfold_promise(part->signalEvent, part->value);
    for (NSArray *s in part->signals) nvmtl_evfold_promise(s[0], [s[1] unsignedLongLongValue]);
}
static void nvmtl_evfold_census(_Atomic unsigned long long *c, const char *what) {
    const unsigned long long k = atomic_fetch_add(c, 1) + 1;
    if (!(k & (k - 1))) nvlog("commit: sub1 EVFOLD %llu %s", k, what);
}
static void nvmtl_gsub_census(void) {
    const unsigned long long k = atomic_load(&gsub_ahead);
    if (k & (k - 1)) return;
    uint64_t s[9]; nvmtl_vk_gsub_nvk_stats(s, 9);
    nvlog("commit: G-SUB %llu parts submitted ahead, peak %llu in flight | NVK %s submits %llu acquires %llu cpuwaits %llu slotwaits %llu fifowaits %llu deferred %llu reaped %llu waits %llu",
          k, (unsigned long long)atomic_load(&gsub_peak), s[0] == ~0ull ? "G-SUB ABSENT" : s[0] ? "async" : "SYNC (NVRM_ASYNC=0)",
          (unsigned long long)s[1], (unsigned long long)s[2], (unsigned long long)s[3], (unsigned long long)s[4],
          (unsigned long long)s[5], (unsigned long long)s[6], (unsigned long long)s[7], (unsigned long long)s[8]);
}
// A texture over a copy-backed buffer must refresh the same bytes as a direct
// buffer binding. Keep direct managed-buffer writeback and copy each backing once.
static NSArray<BigSurfMTLBuffer *> *nvmtl_submission_copies(NSSet *resources, BOOL writtenOnly) {
    NSMutableArray<BigSurfMTLBuffer *> *copies = nil;
    for (id resource in resources) {
        BigSurfMTLBuffer *buffer = nil;
        if ([resource isKindOfClass:[BigSurfMTLBuffer class]]) buffer = resource;
        else if ([resource isKindOfClass:[BigSurfMTLTexture class]]) {
            BigSurfMTLTexture *texture = resource;
            if (writtenOnly && texture->_usage != MTLTextureUsageUnknown &&
                !(texture->_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget))) continue;
            buffer = texture->_backBuf ?: (texture->_parent ? texture->_parent->_backBuf : nil);
        }
        if (!buffer || (!buffer->_hostPtr && !buffer->_shadow.map)) continue;
        if (!copies) copies = [NSMutableArray new];
        if (![copies containsObject:buffer]) [copies addObject:buffer];
    }
    return copies;
}
// #123 early submit (PLAN-early-submit section 3). E9: memory that is copied at submit (a _hostPtr or shadow buffer,
// also behind a buffer texture) or ordered by publication (a surface that is not its own pages, a VRAM-backed one).
// Every later part lists the resource too, so each would copy or publish it again.
static BOOL nvmtl_early_copied(NSSet *resources) {
    for (id o in resources) {
        BigSurfMTLBuffer *b = nil;
        if ([o isKindOfClass:[BigSurfMTLBuffer class]]) b = o;
        else if ([o isKindOfClass:[BigSurfMTLTexture class]]) {
            BigSurfMTLTexture *t = o, *r = t->_parent ?: t;
            if ((r->_surf && !r->_hostOn) || r->_vramOn) return YES;
            b = t->_backBuf ?: (t->_parent ? t->_parent->_backBuf : nil);
        }
        if (b && (b->_hostPtr || b->_shadow.map)) return YES;
    }
    return NO;
}
// The resources of a part going early carry the window's generation; a buffer texture's backing adds three probes of
// its range to the recording (taken now: no encoder is open).
static void nvmtl_early_mark(BigSurfMTLCommandBuffer *cb, NSSet *resources, uint64_t gen) {
    for (id o in resources) {
        if ([o isKindOfClass:[BigSurfMTLBuffer class]]) { ((BigSurfMTLBuffer *)o)->_earlyGen = gen; continue; }
        if (![o isKindOfClass:[BigSurfMTLTexture class]]) continue;
        BigSurfMTLTexture *t = o, *r = t->_parent ?: t, *bt = t->_backBuf ? t : t->_parent && t->_parent->_backBuf ? t->_parent : nil;
        r->_earlyGen = gen;
        BigSurfMTLBuffer *b = bt ? bt->_backBuf : nil;
        if (!b || !b->_b.map || bt->_backOff >= b->_b.size) continue;
        b->_earlyGen = gen;
        size_t len = (size_t)bt->_backBPR * [bt nvi]->h; const size_t room = b->_b.size - bt->_backOff;
        if (!len || len > room) len = room;
        const uint8_t *at = (const uint8_t *)b->_b.map + bt->_backOff;
        const size_t mid = (len / 2) & ~(size_t)15, last = len > NVMTL_EARLY_PROBE_BYTES ? len - NVMTL_EARLY_PROBE_BYTES : 0;
        nvmtl_vk_probe_note(&cb->_c, at, len);
        nvmtl_vk_probe_note(&cb->_c, at + mid, len - mid);
        nvmtl_vk_probe_note(&cb->_c, at + last, len - last);
    }
    nvmtl_vk_probe_take(&cb->_c);
}
static void nvmtl_early_release(BigSurfMTLCommandBuffer *cb) {
    if (atomic_load(&g_early_owner) != (uintptr_t)(__bridge void *)cb) return;
    atomic_fetch_add(&g_early_gen, 1);
    atomic_store(&g_early_owner, 0);
}
// Another buffer's part is submitted while a window is open: each of its resources an early part holds.
static void nvmtl_early_note_submit(BigSurfMTLCommandBuffer *cb, BigSurfMTLSubmissionPart *part) {
    const uintptr_t owner = atomic_load_explicit(&g_early_owner, memory_order_relaxed);
    if (!owner || owner == (uintptr_t)(__bridge void *)cb) return;
    const uint64_t gen = atomic_load(&g_early_gen);
    uint32_t n = 0;
    for (id o in part->resources) {
        if ([o isKindOfClass:[BigSurfMTLBuffer class]]) n += ((BigSurfMTLBuffer *)o)->_earlyGen == gen;
        else if ([o isKindOfClass:[BigSurfMTLTexture class]]) n += (((BigSurfMTLTexture *)o)->_parent ?: (BigSurfMTLTexture *)o)->_earlyGen == gen;
    }
    if (n) atomic_fetch_add_explicit(&g_early_conflicts, n, memory_order_relaxed);
}
static unsigned nvmtl_early_queues;
// nvmtl_early_publishes over a buffer's parts; ctx is @[parts, root texture].
static int nvmtl_early_part_writes(void *ctx, unsigned j) {
    NSArray *a = (__bridge NSArray *)ctx; NSArray *parts = a[0]; BigSurfMTLTexture *root = a[1];
    BigSurfMTLSubmissionPart *p = parts[j];
    if (![p isKindOfClass:[BigSurfMTLSubmissionPart class]]) return 0;
    for (BigSurfMTLTexture *t in p->surfaces) if ((t->_parent ?: t) == root) return 1;
    return 0;
}
// At the creation of an encoder (section 3.2): count it, and when the rule is due evaluate E5-E10 and take the point.
- (void)nvmtlEarlyPoint:(unsigned)kind {
    if (kind == NVMTL_EARLY_ENC_BLIT) _early.blits++;
    else if (kind == NVMTL_EARLY_ENC_COMPUTE) _early.computes++;
    if (kind >= NVMTL_EARLY_ENC_COMPUTE) _earlyPerm |= NVMTL_EARLY_E8_ENCODER;
    const nvmtl_early_cfg *cfg = nvmtl_vk_early();
    // E1-E4: submit ahead on; not committed, no error; no encoder open; the rule due
    if (_committed || _cbError || _nEnd != _nEnc || !nvmtl_gsub_ahead_on() || !nvmtl_early_due(cfg, _earlySince, _earlySeals)) return;
    const uint64_t cpu0 = NVMTL_CPU_NS();
    // The gate first: mode 3 submits this buffer's parts below, and the rules read other buffers' _aheadComplete.
    pthread_mutex_lock(&nvmtl_submit_gate);
    @synchronized ([BigSurfMTLCommandBuffer class]) {
        nvmtl_early_facts f = { 0 };
        f.event = !!(_earlyPerm & NVMTL_EARLY_E5_EVENT);
        f.other_encoder = !!(_earlyPerm & NVMTL_EARLY_E8_ENCODER);
        f.copied_resource = !!(_earlyPerm & NVMTL_EARLY_E9_RESOURCE);
        const unsigned failed = _earlyPerm & NVMTL_EARLY_FAILED;
        if (!(_earlyPerm & NVMTL_EARLY_PERMANENT)) {
            for (BigSurfMTLQueueReservation *r in _queue->_reservations) {
                BigSurfMTLCommandBuffer *b = r->buffer;
                if (b && b != self && !b->_aheadComplete && !b->_executionDone) { f.queue_pending = 1; break; }
            }
            const uintptr_t owner = atomic_load(&g_early_owner);
            f.window_other = owner && owner != (uintptr_t)(__bridge void *)self;
            f.copied_resource = nvmtl_early_copied(_resources);
        }
        f.inflight = atomic_load(&gsub_inflight); f.cap = nvmtl_gsub_cap();
        const unsigned why = nvmtl_early_why(&f) | failed;
        if (why) { _early.refused++; _early.why |= (uint16_t)why; _earlyPerm |= why & NVMTL_EARLY_PERMANENT; }
        else {
            if (!atomic_load(&g_early_owner)) atomic_store(&g_early_owner, (uintptr_t)(__bridge void *)self);
            nvmtl_early_mark(self, _resources, atomic_load(&g_early_gen));
            nvmtl_vk_probe_mark(&_c);
            const uint64_t now = mach_absolute_time();
            if (!_earlyFirst) _earlyFirst = now;
            _earlyLast = now;
            _early.points++; _early.passes += (uint16_t)_earlySince;
            if (cfg->mode < NVMTL_EARLY_SUBMIT) _early.parts++;
            _earlySince = 0; _earlySeals++;
            // Mode 2 and 3: the recording so far becomes a part; the new encoder records into a new one.
            if (cfg->mode >= NVMTL_EARLY_SPLIT) [self nvmtlSealPartWithSignal:nil value:0 restart:YES];
            if (cfg->mode == NVMTL_EARLY_SUBMIT && !_cbError) [self nvmtlEarlySubmit];
        }
    }
    pthread_mutex_unlock(&nvmtl_submit_gate);
    _early.cpu_ns = nvmtl_early_sat32((uint64_t)_early.cpu_ns + (NVMTL_CPU_NS() - cpu0));
}
// Mode 3 (section 3.5, under the submit gate and the class lock): the sealed parts not yet submitted go now, in
// order, behind everything the process has submitted. The buffer enters the graveyard epoch first. A part that cannot
// be had (no in-flight record) waits for the next point or the commit; a failed submit ends early submission for the
// buffer and is reported at completion (part->aheadFailed).
- (void)nvmtlEarlySubmit {
    nvmtl_cb_enter_epoch(self);
    if (_nextSubmit < _nextPart) _nextSubmit = _nextPart;
    _earlyInPoint = YES;
    while (_nextSubmit < _parts.count) {
        BigSurfMTLSubmissionPart *part = _parts[_nextSubmit];
        if (![part isKindOfClass:[BigSurfMTLSubmissionPart class]] || part->waitEvent || !part->commands.cb) break;
        const int r = [self nvmtlSubmitPart:part index:_nextSubmit];
        if (r == 1) break;
        _nextSubmit++;
        if (r) { _earlyPerm |= NVMTL_EARLY_FAILED; _early.why |= NVMTL_EARLY_FAILED; break; }
        _earlySubmitted++; _early.parts++;
    }
    _earlyInPoint = NO;
}
// Commit (under the class lock): compare the probes, release the window, finish this buffer's record fields.
- (void)nvmtlEarlyCommit {
    const uintptr_t owner = atomic_load(&g_early_owner);
    if (owner && owner != (uintptr_t)(__bridge void *)self) atomic_fetch_add_explicit(&g_early_overlap, 1, memory_order_relaxed);
    unsigned stale = 0;
    for (BigSurfMTLSubmissionPart *p in _parts) if ([p isKindOfClass:[BigSurfMTLSubmissionPart class]]) stale += nvmtl_vk_probe_check(&p->commands);
    _early.stale = (uint16_t)(stale > UINT16_MAX ? UINT16_MAX : stale);
    nvmtl_early_release(self);
    if (!_queue->_earlyIndex) _queue->_earlyIndex = ++nvmtl_early_queues;
    _early.queue = (uint8_t)(_queue->_earlyIndex > UINT8_MAX ? UINT8_MAX : _queue->_earlyIndex);
    if (_earlyFirst) {
        _early.first_ticks = nvmtl_early_sat32(_earlyFirst - _bsCreated);
        _early.tail_ticks = nvmtl_early_sat32(mach_absolute_time() - _earlyLast);
    }
}
// Released without commit after an early point (section 3.6): work already submitted cannot be recalled. It is
// finished, and its surfaces' next publication reads everything, as after a failed submission. No handler runs.
- (void)nvmtlEarlyAbandon {
    for (BigSurfMTLSubmissionPart *p in _parts) {
        if (![p isKindOfClass:[BigSurfMTLSubmissionPart class]] || !p->inflight) continue;
        if (nvmtl_gsub_finish(p) == -2) @synchronized ([BigSurfMTLCommandBuffer class]) {
            if (!nvmtl_quarantined_parts) nvmtl_quarantined_parts = [NSMutableArray new];
            atomic_fetch_add(&nvmtl_quarantined_n, 1);
            [nvmtl_quarantined_parts addObject:p];
        }
        for (BigSurfMTLTexture *t in p->surfaces) (t->_parent ?: t)->_pubOnce = NO;
    }
    @synchronized ([BigSurfMTLCommandBuffer class]) { nvmtl_early_release(self); }
    atomic_fetch_add_explicit(&g_early_abandoned, 1, memory_order_relaxed);
}
- (BOOL)nvmtlSubmitAhead {
    if (_executionDone || _cbError || !_committed) return NO;
    if (_nextSubmit < _nextPart) _nextSubmit = _nextPart;
    while (_nextSubmit < _parts.count) {
        if (atomic_load(&gsub_inflight) >= nvmtl_gsub_cap()) return NO;
        BigSurfMTLSubmissionPart *part = _parts[_nextSubmit];
        if (![part isKindOfClass:[BigSurfMTLSubmissionPart class]]) return NO;
        if (part->waitEvent) {
            if (!nvmtl_evfold_on() || nvmtl_evfold_promised(part->waitEvent) < part->value) return NO;
            part->waitFolded = YES; _nextSubmit++; nvmtl_evfold_census(&gEvFold, "event waits ordered by the channel (no CPU hold)");
            continue;
        }
        if (!part->commands.cb) return NO;
        if (!part->encoders && !part->resources.count && !part->surfaces.count && !part->scratch.count && nvmtl_skip_empty_on()) {
            if (!nvmtl_evfold_on() || _nextSubmit + 1 >= _parts.count) return NO;
            [self nvmtlMarkScheduled];
        if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
            nvmtl_vk_cmd_abandon(&part->commands);
            part->aheadEmpty = YES; _nextSubmit++;
            nvmtl_evfold_promise_part(part);
            nvmtl_evfold_census(&gEvFoldEmpty, "empty split parts retired by the ahead pass");
            continue;
        }
        {
            static int hold = -1;
            if (hold < 0) { const char *e = getenv("NVMTL_GSUB_HOSTPTR_LIFT"); hold = (e && *e && *e != '0') ? 0 : 1; }
            if (hold) {
                for (BigSurfMTLBuffer *buffer in nvmtl_submission_copies(part->resources, NO))
                    if (buffer->_hostPtr) return NO;
            }
        }
        const int r = [self nvmtlSubmitPart:part index:_nextSubmit];
        if (r == 1) return NO;
        _nextSubmit++;
        if (r) return NO;
    }
    _aheadComplete = YES;
    return YES;
}
// One part submitted without waiting (the body of nvmtlSubmitAhead's loop, also the early submit's). 0 submitted;
// 1 no in-flight record, nothing done; else the submit's error, in part->aheadFailed. Before commit (#123 early
// submit) it neither sets kernelStartTime nor promises the part's events (an early buffer has none, E5).
- (int)nvmtlSubmitPart:(BigSurfMTLSubmissionPart *)part index:(NSUInteger)index {
    nvmtl_inflight *f = nvmtl_vk_inflight_new();
    if (!f) return 1;
    for (BigSurfMTLBuffer *buffer in nvmtl_submission_copies(part->resources, NO)) nvmtl_buffer_sync_in(buffer);
    nvmtl_early_note_submit(self, part);
    [self nvmtlMarkScheduled];
    if (_committed && !_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
    bs_trace_part(NULL, 0, 8, 0, _bsTraceID, index);
    const int r = nvmtl_vk_submit_begin(&part->commands, f);
    if (r) {
        bs_trace_part(NULL, 0, 9, r, _bsTraceID, index);
        part->loss = nvmtl_vk_inflight_loss(f);
        nvmtl_vk_inflight_free(f);
        part->aheadFailed = r;
        return r;
    }
    bs_trace_exec(f, _bsTraceID, index);   // #416 / #118 row 5a: the exec returned (P8 -> P11; P12 the queue submit), before the write fences (P11 -> P10)
    part->inflight = f;
    if (part->holdsSchedule && [self nvmtlRegisterWrites:part inflight:f index:index]) [self nvmtlReleaseHold:part];
    if (_committed) nvmtl_evfold_promise_part(part);
    part->own = &_gsubOwn; __atomic_fetch_add(&_gsubOwn, 1, __ATOMIC_RELAXED);   // #921, before the process count
    const unsigned long long n = atomic_fetch_add(&gsub_inflight, 1) + 1;
    if (n > atomic_load(&gsub_peak)) atomic_store(&gsub_peak, n);
    atomic_fetch_add(&gsub_ahead, 1);
    nvmtl_gsub_census();
    return 0;
}
// The command buffer the execution worker is inside nvmtlAdvancePart for, outside both locks. Set under the submit gate
// and the class lock, so no submitter is inside that buffer when the worker takes it; cleared under the class lock.
static __unsafe_unretained BigSurfMTLCommandBuffer *nvmtl_advancing;
static int nvmtl_submit_order_ahead(void *ctx, unsigned index) {
    return [((__bridge NSArray<BigSurfMTLCommandBuffer *> *)ctx)[index] nvmtlSubmitAhead];
}
// Submit at commit (PLAN-drag 1d): submit the buffers ahead of `cb` on its queue and then `cb` itself on the
// committing thread, as far as every earlier one is already submitted. The rest stays with the worker.
// Called after `cb`'s commit section, without the class lock. The queue's order is copied under the class lock and
// the submits run under the submit gate alone. The copy ends at the first buffer that is enqueued but not committed:
// its commit section may be running on another thread, and nothing behind it may be submitted before it.
static void nvmtl_submit_at_commit(BigSurfMTLCommandBuffer *cb) {
    enum { MAX_AHEAD = 32 };
    nvmtl_submit_order_entry entries[MAX_AHEAD];
    NSMutableArray<BigSurfMTLCommandBuffer *> *buffers = [NSMutableArray new];
    BOOL walk = NO;
    pthread_mutex_lock(&nvmtl_submit_gate);
    @synchronized ([BigSurfMTLCommandBuffer class]) {
        for (BigSurfMTLQueueReservation *r in cb->_queue->_reservations) {
            BigSurfMTLCommandBuffer *b = r->buffer;
            if (!b) continue;
            if (!b->_committed) { walk = YES; break; }
            if (buffers.count == MAX_AHEAD) break;
            entries[buffers.count] = (nvmtl_submit_order_entry){ b == nvmtl_advancing, b->_aheadComplete };
            [buffers addObject:b];
            if (b == cb) { walk = YES; break; }
        }
    }
    if (walk) nvmtl_submit_order_walk(entries, (unsigned)buffers.count, nvmtl_submit_order_ahead, (__bridge void *)buffers);
    pthread_mutex_unlock(&nvmtl_submit_gate);
}
static void nvmtl_gsub_ahead_pass1(void);
// The execution worker's submit-ahead pass over every queue with a pending buffer, between two nvmtlAdvancePart calls
// (nvmtl_advancing is nil). Takes the submit gate for the whole pass; the class lock only inside pass1's copy.
static void nvmtl_gsub_ahead_pass(void) {
    pthread_mutex_lock(&nvmtl_submit_gate);
    for (int round = 0; round < 64; round++) {
        const unsigned long long before = atomic_load(&gEvFold);
        nvmtl_gsub_ahead_pass1();
        if (atomic_load(&gEvFold) == before) break;
    }
    pthread_mutex_unlock(&nvmtl_submit_gate);
}
// One round, under the submit gate: each queue's committed buffers in reservation order, copied under the class lock
// up to the first buffer that is not committed (see nvmtl_submit_at_commit), then submitted without it.
static void nvmtl_gsub_ahead_pass1(void) {
    NSMutableArray<NSArray<BigSurfMTLCommandBuffer *> *> *orders = [NSMutableArray new];
    @synchronized ([BigSurfMTLCommandBuffer class]) {
        NSMutableSet *queues = [NSMutableSet new];
        for (BigSurfMTLCommandBuffer *cb in nvmtl_pending_buffers) {
            id q = cb->_queue;
            if (!q || [queues containsObject:q]) continue;
            [queues addObject:q];
            NSMutableArray<BigSurfMTLCommandBuffer *> *order = [NSMutableArray new];
            for (BigSurfMTLQueueReservation *r in cb->_queue->_reservations) {
                BigSurfMTLCommandBuffer *b = r->buffer;
                if (!b) continue;
                if (!b->_committed) break;
                [order addObject:b];
            }
            [orders addObject:order];
        }
    }
    for (NSArray<BigSurfMTLCommandBuffer *> *order in orders)
        for (BigSurfMTLCommandBuffer *b in order) if (![b nvmtlSubmitAhead]) break;
}
- (BOOL)nvmtlAdvancePart {
    if (_executionDone) return NO;
    if (_cbError) { [self nvmtlFinishExecution:_cbError]; return YES; }
    if (_nextPart >= _parts.count) { [self nvmtlFinishExecution:nil]; return YES; }
    BigSurfMTLSubmissionPart *part = _parts[_nextPart];
    const BOOL ahead = part->inflight || part->aheadFailed;
    if (part->waitEvent && !ahead && !part->waitFolded) {
        if (![part->waitEvent respondsToSelector:@selector(signaledValue)]) {
            [self nvmtlFinishExecution:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                userInfo:@{NSLocalizedDescriptionKey:@"Cannot wait on an event from another backend"}]];
            return YES;
        }
        uint64_t have = ((uint64_t(*)(id,SEL))objc_msgSend)(part->waitEvent,@selector(signaledValue));
        if (have < part->value) return NO;
    }
    if (!ahead && part->commands.cb && !part->encoders && !part->resources.count && !part->surfaces.count && !part->scratch.count && nvmtl_skip_empty_on()) {
        [self nvmtlMarkScheduled];
        if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
        nvmtl_vk_cmd_abandon(&part->commands);
        const unsigned long long k = atomic_fetch_add(&gSkipEmpty, 1);
        if (!k || ((k + 1) & 0xFFF) == 0) nvlog("commit: %llu empty submission parts NOT submitted (no encoder, no resources) - each WAS a full submit + wait", k + 1);
    }
    if (part->commands.cb || ahead) {
        [self nvmtlMarkScheduled];
        if (!_legacyKernelStart) _legacyKernelStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
        int result;
        if (part->inflight) result = nvmtl_gsub_finish(part);
        else if (part->aheadFailed) result = part->aheadFailed;
        else {
            for (BigSurfMTLBuffer *buffer in nvmtl_submission_copies(part->resources, NO)) nvmtl_buffer_sync_in(buffer);
            nvmtl_early_note_submit(self, part);
            bs_trace_part(NULL, 0, 8, 0, _bsTraceID, _nextPart);
            nvmtl_inflight *f = nvmtl_vk_inflight_new();
            result = f ? nvmtl_vk_submit_begin(&part->commands, f) : -1;
            if (!result) {
                bs_trace_exec(f, _bsTraceID, _nextPart);   // #416: the exec returned (P12 the queue submit)
                if (part->holdsSchedule && [self nvmtlRegisterWrites:part inflight:f index:_nextPart]) [self nvmtlReleaseHold:part];
                result = nvmtl_vk_submit_finish(f);
                part->loss = nvmtl_vk_inflight_loss(f);
                if (result == 0) nvmtl_vk_inflight_free(f);
            } else { part->loss = nvmtl_vk_inflight_loss(f); nvmtl_vk_inflight_free(f); }
        }
        if (!part->aheadFailed) bs_trace_part(NULL, 0, 9, result, _bsTraceID, _nextPart);
        if (!result) bs_trace_gpu(_bsTraceID, _nextPart, &part->commands.timing);
        if (result == -2) {
            if (!nvmtl_quarantined_parts) nvmtl_quarantined_parts = [NSMutableArray new];
            atomic_fetch_add(&nvmtl_quarantined_n, 1);
            [nvmtl_quarantined_parts addObject:part];
        }
        if (result == 0) [self nvmtlCollectDeviceTiming:&part->commands];
        BOOL published = result == 0;
        // A failed submission may have written any part of its surfaces: their next publication reads everything.
        if (!published) for (BigSurfMTLTexture *texture in part->surfaces) (texture->_parent ?: texture)->_pubOnce = NO;
        if (published) {
            for (BigSurfMTLTexture *texture in part->surfaces) {
                BigSurfMTLTexture *r = texture->_parent ?: texture;
                // #123 early submit: a buffer split at early points publishes a surface from its last writer only
                if (_earlySeals && r->_hostOn && !nvmtl_early_publishes((unsigned)_nextPart, (unsigned)_parts.count, nvmtl_early_part_writes,
                                                                     (__bridge void *)@[ _parts, r ])) continue;
                const nvmtl_rect dirty = nvmtl_rect_tab_get(&part->rects, (__bridge const void *)r);
                BOOL ok = [texture nvmtlSurfaceOut:dirty];
                if (r->_surf) bs_trace_part(r->_surf, (unsigned)r->_plane, 3, ok ? 0 : -1, _bsTraceID, _nextPart);
                if (!ok) published = NO;
            }
            for (BigSurfMTLBuffer *buffer in nvmtl_submission_copies(part->resources, YES)) nvmtl_buffer_sync_out(buffer);
        }
        [self nvmtlReleaseHold:part];
        if (!published) {
            if (result == NVMTL_SUBMIT_OUT_OF_MEMORY) {
                [self nvmtlFinishExecution:[NSError errorWithDomain:MTLCommandBufferErrorDomain
                    code:MTLCommandBufferErrorOutOfMemory
                    userInfo:@{NSLocalizedDescriptionKey:@"Insufficient GPU memory to submit command buffer"}]];
                return YES;
            }
            NSError *lost = result == -2 ? nvmtl_loss_error(part->loss) : nil;
            [self nvmtlFinishExecution:lost ?: [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                userInfo:@{NSLocalizedDescriptionKey:result ? @"GPU event segment submission failed" : @"Could not publish event segment writes"}]];
            return YES;
        }
    }
    [self nvmtlReleaseHold:part];
    if (part->signalEvent) {
        if (![part->signalEvent respondsToSelector:@selector(setSignaledValue:)]) {
            [self nvmtlFinishExecution:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                userInfo:@{NSLocalizedDescriptionKey:@"Cannot signal an event from another backend"}]];
            return YES;
        }
        ((void(*)(id,SEL,uint64_t))objc_msgSend)(part->signalEvent,@selector(setSignaledValue:),part->value);
    }
    for (NSArray *s in part->signals) {
        id event = s[0];
        if (![event respondsToSelector:@selector(setSignaledValue:)]) {
            [self nvmtlFinishExecution:[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                userInfo:@{NSLocalizedDescriptionKey:@"Cannot signal an event from another backend"}]];
            return YES;
        }
        ((void(*)(id,SEL,uint64_t))objc_msgSend)(event, @selector(setSignaledValue:), [s[1] unsignedLongLongValue]);
    }
    _parts[_nextPart++] = [NSNull null];
    if (_nextPart == _parts.count) [self nvmtlFinishExecution:nil];
    return YES;
}
- (void)nvmtlSubmitWithEvents {
    const uint64_t commitStart = mach_absolute_time();   // #334 commit_ns
    BOOL frame = NO;   // #920: this call committed the buffer
    nvmtl_main_close(self);
    @synchronized ([BigSurfMTLCommandBuffer class]) {
        if (_committed) return;
        frame = YES; _fsCommit = commitStart;
        [self nvmtlReserveQueue];
        _committed = YES;
        nvmtl_fp_commit(&_fp, &g_nvmtl_fp, __atomic_load_n(&g_nvmtl_fp_on, __ATOMIC_RELAXED), (__bridge void *)self, _bsCreated);
        if (!_bsTraceID && bs_trace_active()) _bsTraceID = bs_trace_command_id();
        bs_trace_surface(NULL, 0, 7, 0, _bsTraceID);
        nvmtl_cb_enter_epoch(self);
        [_completionCondition lock]; _cbstatus = MTLCommandBufferStatusCommitted; [_completionCondition unlock];
        [self nvmtlSealPartWithSignal:nil value:0 restart:NO];
        if (_early.mode) { _earlyCommitSec = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; [self nvmtlEarlyCommit]; }
        if (bs_gpu_stats) {
            _fsDraws = bs_encode.draws;
            nvmtl_fenc_commit(_bsCreated, commitStart, _bsCreatedCpu, _bsCreatedThread, _fsEntry, _fsDraw, _fsPasses, _fsW, _fsH, &_fsFence);   // #880
        }
        if (bs_trace_active()) {
            unsigned sets = 0, set_fail = 0, recycled = 0, writes = 0, reuse = 0, dup = 0;
            for (BigSurfMTLSubmissionPart *p in _parts)
                if ([p isKindOfClass:[BigSurfMTLSubmissionPart class]]) { sets += p->commands.set_taken; set_fail += p->commands.set_fail;
                    recycled += p->commands.set_recycled; writes += p->commands.set_writes; reuse += p->commands.set_reuse; dup += p->commands.set_dup; }
            // with the process counters since the previous record
            _early.late = atomic_exchange(&g_early_late, 0); _early.conflicts = atomic_exchange(&g_early_conflicts, 0);
            _early.overlap = atomic_exchange(&g_early_overlap, 0); _early.abandoned = atomic_exchange(&g_early_abandoned, 0);
            _early.sched_pre = atomic_exchange(&g_early_sched_pre, 0);
            bs_trace_encode(_bsTraceID, _bsCreated, _bsCreatedCpu, _bsCreatedThread, commitStart, sets, set_fail, recycled, writes, reuse, dup, _parkClearFolded, &_early, &_samples);
        } else if (bs_gpu_stats) {
            memset(&bs_encode, 0, sizeof bs_encode);
        }
        nvmtl_fstat_commit(_bsCreated, commitStart);   // #428
        nvmtl_surface_register_writes(self);
        if (!nvmtl_pending_buffers) nvmtl_pending_buffers = [NSMutableArray new];
        [nvmtl_pending_buffers addObject:self];
    }
    // The commit section above published this buffer in one piece: its reservation, _committed, its sealed parts and
    // its surface writes in nvmtl_surface_writers. Any thread that submits it reads _committed under the class lock
    // first, so the writes are registered before the GPU can run them, as when the submit ran inside that section.
    // The submit itself (the exec and write-fence ioctls) runs without the class lock, so another thread's IOSurface
    // bind or commit section does not wait for it (#1045). The pump comes after the submit: the worker reads the
    // pump generation before its ahead pass, so a buffer committed during that pass gets another one.
    if (nvmtl_gsub_ahead_on()) nvmtl_submit_at_commit(self);
    nvmtl_pump_buffers();
    if (frame) nvmtl_frame_commit(_bsCreated, commitStart, _fsPasses, _fsDraws);   // #920, outside the class lock
    nvmtl_surface_keep_age();
}
@end

static void nvmtl_pump_buffers_sync(void) {
    @synchronized ([BigSurfMTLCommandBuffer class]) {
        if (nvmtl_pumping) return;
        nvmtl_pumping = YES;
        BOOL progress;
        do {
            progress = NO;
            for (BigSurfMTLCommandBuffer *cb in [nvmtl_pending_buffers copy]) {
                NSMutableArray *reservations = cb->_queue->_reservations;
                while (reservations.count && !((BigSurfMTLQueueReservation *)reservations.firstObject)->buffer)
                    [reservations removeObjectAtIndex:0];
                if (reservations.firstObject != cb->_reservation) continue;
                if ([cb nvmtlAdvancePart]) progress = YES;
                if (cb->_executionDone) {
                    [cb nvmtlReleaseReservation];
                    [nvmtl_pending_buffers removeObjectIdenticalTo:cb];
                    [cb nvmtlFinishCallbacks];
                }
            }
        } while (progress);
        nvmtl_pumping = NO;
    }
}

// The GPU clock calibration (nvmtl_vk_clock_refresh: up to six timestamp ioctls once the last one is a second old)
// runs on its own serial queue, so the execution worker does not hold completed handlers behind it (#1045). Called
// once per worker iteration: at most one refresh is queued, and it is offered at most every 250 ms of the commpage
// clock. A submit before the first refresh lands takes an invalid clock and its buffer reports no GPU interval, as a
// submit at commit ahead of the worker's first iteration always could.
static void nvmtl_clock_refresh_off_worker(void) {
    static dispatch_once_t once; static dispatch_queue_t clock;
    static _Atomic uint64_t next; static _Atomic int queued;
    const uint64_t now = nvmtl_recheck_ns();
    if (now < atomic_load_explicit(&next, memory_order_relaxed)) return;
    atomic_store_explicit(&next, now + 250000000ull, memory_order_relaxed);
    if (atomic_exchange(&queued, 1)) return;
    dispatch_once(&once, ^{ clock = dispatch_queue_create("nvmtl.gpu-clock", DISPATCH_QUEUE_SERIAL); });
    dispatch_async(clock, ^{ nvmtl_vk_clock_refresh(); atomic_store(&queued, 0); });
}
static uint64_t nvmtl_pump_generation;
static void nvmtl_pump_buffers(void) {
    static dispatch_once_t once; static dispatch_queue_t worker;
    const BOOL async = nvmtl_async_commit_on();
    if (async) dispatch_once(&once, ^{ worker = dispatch_queue_create("nvmtl.execution", DISPATCH_QUEUE_SERIAL); });
    if (!async) { nvmtl_vk_clock_refresh(); nvmtl_pump_buffers_sync(); return; }
    @synchronized ([BigSurfMTLCommandBuffer class]) {
        if (!nvmtl_pending_buffers.count) return;
        ++nvmtl_pump_generation;
        if (nvmtl_pumping) return;
        nvmtl_pumping = YES;
        dispatch_async(worker, ^{
            for (;;) { @autoreleasepool {
                nvmtl_clock_refresh_off_worker();
                NSArray *batch; uint64_t generation;
                // The generation is read before the ahead pass: a commit that lands during the pass (its buffer may
                // have missed the pass's copy) changes it, and the loop runs again.
                @synchronized ([BigSurfMTLCommandBuffer class]) { generation = nvmtl_pump_generation; }
                if (nvmtl_gsub_ahead_on()) nvmtl_gsub_ahead_pass();
                @synchronized ([BigSurfMTLCommandBuffer class]) { batch = [nvmtl_pending_buffers copy]; }
                BOOL progress = NO;
                for (BigSurfMTLCommandBuffer *cb in batch) {
                    BOOL eligible;
                    // Under the gate too: a committing thread that is submitting this buffer's parts finishes first.
                    pthread_mutex_lock(&nvmtl_submit_gate);
                    @synchronized ([BigSurfMTLCommandBuffer class]) {
                        NSMutableArray *reservations = cb->_queue->_reservations;
                        while (reservations.count && !((BigSurfMTLQueueReservation *)reservations.firstObject)->buffer)
                            [reservations removeObjectAtIndex:0];
                        eligible = reservations.firstObject == cb->_reservation;
                        if (eligible) nvmtl_advancing = cb;
                    }
                    pthread_mutex_unlock(&nvmtl_submit_gate);
                    if (!eligible) continue;
                    if ([cb nvmtlAdvancePart]) progress = YES;
                    @synchronized ([BigSurfMTLCommandBuffer class]) {
                        nvmtl_advancing = nil;
                        if (cb->_executionDone) {
                            [cb nvmtlReleaseReservation];
                            [nvmtl_pending_buffers removeObjectIdenticalTo:cb];
                            [cb nvmtlFinishCallbacks];
                        }
                    }
                }
                @synchronized ([BigSurfMTLCommandBuffer class]) {
                    if (!progress && generation == nvmtl_pump_generation) {
                        nvmtl_pumping = NO; return;
                    }
                }
            } }
        });
    }
}

static uint64_t nvmtl_event_read(NSCondition *condition, uint64_t *storage) {
    [condition lock]; uint64_t value = *storage; [condition unlock]; return value;
}
static void nvmtl_event_signal(id event, NSCondition *condition, uint64_t *storage,
                              NSMutableArray *notifications, uint64_t value) {
    NSMutableArray *ready = [NSMutableArray new];
    [condition lock];
    if (value > *storage) *storage = value;
    value = *storage;
    for (NSArray *notification in notifications)
        if ([notification[1] unsignedLongLongValue] <= value) [ready addObject:notification];
    [notifications removeObjectsInArray:ready];
    [condition broadcast]; [condition unlock];
    for (NSArray *notification in ready) {
        MTLSharedEventListener *listener = notification[0];
        MTLSharedEventNotificationBlock block = notification[2];
        dispatch_async(listener.dispatchQueue, ^{ block(event, value); });
    }
    nvmtl_pump_buffers();
}
static void nvmtl_event_notify(id event, NSCondition *condition, uint64_t *storage,
                              NSMutableArray *notifications, MTLSharedEventListener *listener,
                              uint64_t wanted, MTLSharedEventNotificationBlock block) {
    if (!listener || !block) return;
    [condition lock]; uint64_t value = *storage;
    if (value < wanted) [notifications addObject:@[listener, @(wanted), [block copy]]];
    [condition unlock];
    if (value >= wanted) dispatch_async(listener.dispatchQueue, ^{ block(event, value); });
}
static BOOL nvmtl_event_wait(NSCondition *condition, uint64_t *storage, uint64_t wanted, uint64_t milliseconds) {
    NSDate *deadline = milliseconds == UINT64_MAX ? nil : [NSDate dateWithTimeIntervalSinceNow:(double)milliseconds / 1000.0];
    [condition lock];
    while (*storage < wanted) {
        if (!milliseconds) break;
        if (deadline) { if (![condition waitUntilDate:deadline]) break; }
        else [condition wait];
    }
    BOOL done = *storage >= wanted; [condition unlock]; return done;
}
