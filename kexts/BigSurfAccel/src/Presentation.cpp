// Inactive until a framebuffer is bound and producer publication ordering is established.
#include "Accel.hpp"
#include <IOKit/IOMemoryDescriptor.h>
#include "PostGamma.hpp"
#include "ScanoutCopy.hpp"
#include "ScanoutFlip.hpp"
#include "SurfaceWait.hpp"
#include "MarkReadout.hpp"
#include "VrrPresent.hpp"
#include <mach/mach_time.h>
#include <libkern/version.h>

class IOSurface : public OSObject {
public:
    IOMemoryDescriptor *getMemoryDescriptor() const;
    unsigned long long getWidth() const;
    unsigned long long getHeight() const;
    unsigned long long getBytesPerRow() const;
    unsigned int getPixelFormat() const;
    unsigned int getSurfaceID() const;
};
// #604: the transaction's post-gamma table (25G241 IOAcceleratorFamily2 exports, contract-25G241.json):
// getTableCount reads the count at +0 of the table's data (at most 0x20000, IOAccelDisplayPipeGammaTable2::init),
// getTableEntry copies the three floats of entry i (16 bytes from +0x10) without a range check.
class IOAccelDisplayPipeGammaTable2 {
public:
    unsigned int getTableCount() const;
    void getTableEntry(unsigned int, float *, float *, float *) const;
};
class IOAccelDisplayPipeTransaction2 {
public:
    IOAccelDisplayPipeGammaTable2 *getPipePostGammaTable() const;   // #604: state +0x8; null when none was made
    IOSurface *getPlaneIOSurface(unsigned int, unsigned int) const;
    OSObject *getPlaneResource(unsigned int, unsigned int) const;
    // #128: fields of the transaction (25G241 IOAcceleratorFamily2 0x4d574, 0x4d57e, 0x4f1aa, 0x4f1bc).
    uint64_t getTransactionDirtyBits() const;
    unsigned int getTransactionOptions() const;
    uint64_t getTimeStamp() const;   // #841: tx+0x40, set under dirty bit 8 (25G241 IOAcceleratorFamily2 0x4f0b0)
    const void *getPipePreCSCLinearizationVID() const;
    const void *getPipePostCSCGammaVID() const;
    // #128 X6b: the pipe colour matrix (sret, 48 bytes; 25G241 IOAcceleratorFamily2 0x4f112 copies +0x108..+0x137 of
    // the transaction's state). Its element encoding is not read yet: recorded as raw bytes.
    struct ColorMatrix { uint8_t bytes[48]; };
    ColorMatrix getPipeColorMatrix() const;
};

// #128 X5a/X6 (bigsurf-depth10-test=1, bigsurf-depth10=<mask>, bigsurf-edr-l10r=<mask>, bigsurf-hdr-test=1..3, or bigsurf-accel-probe=1 on every head): the pixel format of every flip, copy, pin and
// legacy swap request the pipe makes for its head, accepted and refused, and what its transactions carry besides
// the plane. Published on the head's framebuffer as "BigSurfAccelRequests" when a row first appears, when a count
// reaches 1, 2, 4, ... 64 and every 64th after, and when the transaction fields gain a bit.
struct FormatProbe {
    enum Kind : uint32_t { Flip, RamFlip, Copy, Pin, Swap };
    struct Row { uint32_t kind, format, ok, refused; };
    static constexpr unsigned maxRows = 16;
    Row rows[maxRows];
    unsigned count;
    uint32_t dropped, transactions, preCsc, postCsc, options;
    uint64_t dirty;
    uint8_t matrix[48];      // #128 X6b: the last transaction's pipe colour matrix and how often it changed
    uint32_t matrixChanges;
    bool gamma;              // #604: bigsurf-gamma=1; only then the post-gamma counts below are printed
    uint32_t postGamma, postSame, postRefused, postMissing;   // #604 (postGamma, below)
    char text[1400];
};
static bool formatProbeEnabled()
{
    unsigned on = 0;
    if (PE_parse_boot_argn("bigsurf-depth10-test", &on, sizeof(on)) && on == 1) return true;
    on = 0;
    // #128 X5b-2: bigsurf-depth10=<slot mask>, the 30-bit depth on real heads.
    if (PE_parse_boot_argn("bigsurf-depth10", &on, sizeof(on)) && on) return true;
    on = 0;
    // #128 X5b/X6b: bigsurf-edr-l10r=<slot mask>, 'l10r' flips and copies at any depth.
    if (PE_parse_boot_argn("bigsurf-edr-l10r", &on, sizeof(on)) && on) return true;
    on = 0;
    if (PE_parse_boot_argn("bigsurf-hdr-test", &on, sizeof(on)) && on >= 1 && on <= 3) return true;
    on = 0;
    if (PE_parse_boot_argn(bsaccel::kGammaBootArg, &on, sizeof(on)) && on == 1) return true;   // #604: postgamma=N
    on = 0;
    return PE_parse_boot_argn("bigsurf-accel-probe", &on, sizeof(on)) && on == 1;
}
static bool probeMilestone(uint32_t n) { return n <= 64 ? (n & (n - 1)) == 0 : n % 64 == 0; }
static void probePublish(FormatProbe *probe, IOService *framebuffer)
{
    static const char *const names[] = {"flip", "ram-flip", "copy", "pin", "swap"};
    size_t at = 0;
    probe->text[0] = 0;
    for (unsigned i = 0; i < probe->count && at < sizeof(probe->text); ++i) {
        const FormatProbe::Row &r = probe->rows[i];
        const char c[4] = {char(r.format >> 24), char(r.format >> 16), char(r.format >> 8), char(r.format)};
        bool printable = r.kind != FormatProbe::Swap;
        for (char ch : c) printable = printable && ch >= 0x20 && ch < 0x7f;
        int n = printable ? snprintf(probe->text + at, sizeof(probe->text) - at, "%s '%c%c%c%c' ok=%u refused=%u; ",
                                     names[r.kind], c[0], c[1], c[2], c[3], r.ok, r.refused)
                          : snprintf(probe->text + at, sizeof(probe->text) - at, "%s %s0x%x ok=%u refused=%u; ",
                                     names[r.kind], r.kind == FormatProbe::Swap ? "bpp=" : "", r.format, r.ok, r.refused);
        if (n < 0) return;
        at += size_t(n);
    }
    if (at < sizeof(probe->text))
        snprintf(probe->text + at, sizeof(probe->text) - at, "tx=%u dirty=0x%llx options=0x%x precsc=%u postcsc=%u dropped=%u",
                 probe->transactions, (unsigned long long)probe->dirty, probe->options, probe->preCsc, probe->postCsc,
                 probe->dropped);
    at = strlen(probe->text);
    if (at + 120 < sizeof(probe->text)) {
        at += size_t(snprintf(probe->text + at, sizeof(probe->text) - at, " matrix-changes=%u matrix=", probe->matrixChanges));
        for (unsigned i = 0; i < sizeof(probe->matrix); ++i)
            at += size_t(snprintf(probe->text + at, sizeof(probe->text) - at, "%02x", probe->matrix[i]));
    }
    at = strlen(probe->text);
    if (probe->gamma && at + 80 < sizeof(probe->text))
        snprintf(probe->text + at, sizeof(probe->text) - at, " postgamma=%u same=%u refused=%u missing=%u", probe->postGamma,
                 probe->postSame, probe->postRefused, probe->postMissing);
    framebuffer->setProperty("BigSurfAccelRequests", probe->text);
}
static void probeRequest(FormatProbe *probe, IOService *framebuffer, uint32_t kind, uint32_t format, IOReturn result)
{
    if (!probe) return;
    FormatProbe::Row *row = nullptr;
    for (unsigned i = 0; i < probe->count && !row; ++i)
        if (probe->rows[i].kind == kind && probe->rows[i].format == format) row = &probe->rows[i];
    bool added = false;
    if (!row && probe->count < FormatProbe::maxRows) {
        row = &probe->rows[probe->count++]; row->kind = kind; row->format = format; added = true;
    }
    if (!row) { ++probe->dropped; return; }
    const uint32_t n = result == kIOReturnSuccess ? ++row->ok : ++row->refused;
    if (added || probeMilestone(n)) probePublish(probe, framebuffer);
}
static void probeTransaction(FormatProbe *probe, IOService *framebuffer, const IOAccelDisplayPipeTransaction2 *transaction,
                             uint64_t transactionDirty)
{
    if (!probe) return;
    const uint64_t dirty = probe->dirty | transactionDirty;
    const uint32_t options = probe->options | transaction->getTransactionOptions();
    const bool pre = transaction->getPipePreCSCLinearizationVID() != nullptr;
    const bool post = transaction->getPipePostCSCGammaVID() != nullptr;
    const IOAccelDisplayPipeTransaction2::ColorMatrix matrix = transaction->getPipeColorMatrix();
    const bool newMatrix = memcmp(matrix.bytes, probe->matrix, sizeof(probe->matrix)) != 0;
    if (newMatrix) { memcpy(probe->matrix, matrix.bytes, sizeof(probe->matrix)); ++probe->matrixChanges; }
    const bool changed = newMatrix || dirty != probe->dirty || options != probe->options || (pre && !probe->preCsc) ||
                         (post && !probe->postCsc);
    probe->dirty = dirty; probe->options = options;
    probe->preCsc += pre; probe->postCsc += post;
    const uint32_t n = ++probe->transactions;
    if (changed || probeMilestone(n)) probePublish(probe, framebuffer);
}

// All entries are used under the family pipe gate; only pending.signaled is written by the fence callback
// and a Flip record's latched/tick by that flip's done.
// #973/#974: fields in IOAcceleratorFamily2 25G241. sendNotification (0x4d478) reads
// the ID and ref and writes the history pair. completeTransaction (0x4d326) preserves
// a nonzero completion tick, as Apple's Intel driver supplies for a flipped transaction.
namespace {
constexpr size_t kTxId = 0x54, kTxRef = 0x158, kTxCompletionTick = 0x170;
constexpr size_t kPipeNotificationId = 0x2e8, kPipeNotificationResult = 0x2ec;

template <typename T>
T &familyField(void *object, size_t offset)
{
    return *reinterpret_cast<T *>(static_cast<uint8_t *>(object) + offset);
}

struct FeedbackSample {
    bool valid, hasRef, repeatSurface;
    uint32_t id;
    uint64_t latchTick;
};
}

class BigSurfFeedbackReadout : public OSObject {
    OSDeclareDefaultStructors(BigSurfFeedbackReadout)
public:
    struct Totals {
        unsigned long long delivered, sendFailed, unsent, noRef, repeatSurface, flipped, lastLatchTick;
        int32_t lastSendError;
    };
private:
    Totals totals_{};
    IOSimpleLock *lock_ = nullptr;
public:
    static constexpr const char *key = "BigSurfAccelFeedback";
    static BigSurfFeedbackReadout *create()
    {
        auto *readout = new BigSurfFeedbackReadout;
        if (!readout) return nullptr;
        if (!readout->init() || !(readout->lock_ = IOSimpleLockAlloc())) {
            readout->release();
            return nullptr;
        }
        return readout;
    }

    void record(const FeedbackSample &sample, uint32_t notificationId, int32_t result)
    {
        IOSimpleLockLock(lock_);
        // noRef is a subset of unsent. A stale ID in the family history cannot
        // make a transaction without a reference look delivered.
        if (!sample.hasRef || notificationId != sample.id) {
            ++totals_.unsent;
        } else if (result) {
            ++totals_.sendFailed;
            totals_.lastSendError = result;
        } else {
            ++totals_.delivered;
        }
        totals_.noRef += !sample.hasRef;
        totals_.repeatSurface += sample.repeatSurface;
        if (sample.latchTick) {
            ++totals_.flipped;
            totals_.lastLatchTick = sample.latchTick;
        }
        IOSimpleLockUnlock(lock_);
    }

    Totals snapshot() const
    {
        IOSimpleLockLock(lock_);
        const Totals totals = totals_;
        IOSimpleLockUnlock(lock_);
        return totals;
    }

    bool serialize(OSSerialize *serializer) const override
    {
        // As with the frame marks, a registry reader gets one snapshot from an
        // independently retained property, without entering the family pipe gate.
        const Totals t = snapshot();
        char value[320];
        snprintf(value, sizeof(value), "delivered %llu sendFailed %llu unsent %llu noRef %llu repeatSurface %llu "
                 "flipped %llu lastLatchTick %llu lastSendError 0x%x", t.delivered, t.sendFailed, t.unsent, t.noRef,
                 t.repeatSurface, t.flipped, t.lastLatchTick, static_cast<unsigned>(t.lastSendError));
        OSString *text = OSString::withCString(value);
        if (!text) return false;
        const bool ok = text->serialize(serializer);
        text->release();
        return ok;
    }

    void free() override
    {
        if (lock_) IOSimpleLockFree(lock_);
        OSObject::free();
    }
};
OSDefineMetaClassAndStructors(BigSurfFeedbackReadout, OSObject)

struct BigSurfDisplayPipe::State {
    struct HeldPin { void *pin; uint64_t gpuAddress; uint32_t bytes; HeldPin *next; };   // #676 R19: address and
                            // size travel with the node so a pin left unconfirmed can name itself
    // #676 readouts. The counters live in a block the framebuffer owns, because a lease may be released after this
    // pipe is freed: PresentPinsHeld is a gauge (a pin handed over, then released by a latch), the other two are
    // cumulative totals that only grow.
    struct PinCounts { IOService *framebuffer; unsigned held, released, leaked, refs; bool leakedFirst; };
    // pin/gpuAddress: the surface's GGTT mapping (bsxeScanoutPin), null when refused or flips are off.
    // map: created when the entry is first copied.
    struct Entry { IOSurface *surface; IOMemoryDescriptor *descriptor; IOMemoryMap *map; void *pin; uint64_t gpuAddress; uint64_t age;
                   HeldPin *held; };   // #676: allocated with the pin, so handing it off never allocates
    IOService *framebuffer;
    IOService *nub;
    // The transaction performTransaction left live on an armed write-fence wait
    // or on an armed flip; next is the entry that flip shows, null for the RAM block.
    // One accepted flip request, the ctx of its done, which completes this record only. Two alternate: the
    // framebuffer calls a request's done exactly once, at the latest inside the next accepted request
    // (ScanoutFlip.hpp), so a record's done has run before the record is used again.
    // #841: vrr and the rest are the head's answer to the request's present (ScanoutFlip.hpp FlipPresent), set when
    // it is accepted, before its latch.
    struct Flip { BigSurfDisplayPipe *pipe; volatile UInt32 latched; volatile uint64_t tick;
                  uint32_t vrr, outcome; uint64_t requested, target, minFrame, maxFrame; };
    struct { IOAccelDisplayPipeTransaction2 *transaction; Entry *slot, *next; unsigned sequence; void *wait; bool flipping;
             Flip *flip; volatile UInt32 signaled; } pending;   // flip: the armed request's record
    Flip flips[2];
    unsigned flipNext;  // the record the next request uses
    Entry *shown;   // the entry the plane shows; null: the RAM block
    uint64_t clock;
    Entry entries[4];
    // #676: pins whose surface may still be on the plane. They are not unpinned by the entry that owns them but
    // handed to a flip request, which releases them once its target is live (ScanoutFlip.hpp pins/pinsCtx). A
    // request that is never confirmed leaves them wired and is counted.
    HeldPin *holding;
    PinCounts *counts;
    unsigned traceCount, traceLimit, sequence;
    uint64_t traceStartNs, traceEndNs;
    bool traceWindow, traceStarted, traceEnded;
    bool trace, flip;
    // #989: the head's slot in BigSurfXe's bridge, and whether its transactions are announced there (until the nub
    // refuses the call)
    unsigned slot; bool announce;
    BigSurfMarkReadout *marks; // #754 R19: owned independently by the pipe and its registry property
    FormatProbe *probe;   // #128, null unless an experiment switch is on
    // #604, bigsurf-gamma=1: the request for the framebuffer and the last table it took (have: one was taken)
    bsaccel::GammaRequest *gamma;
    uint32_t gammaEntries; bool gammaHave;
    uint16_t gammaLast[3 * bsaccel::kGammaEntries];
    // #841 VRR9, bigsurf-vrr=1: the readout (null otherwise), the request of the live transaction and the flip
    // contract version (3 while the readout is on; 2 after a framebuffer refused 3, and without bigsurf-vrr)
    bsaccel::VrrReadout *vrr;
    bsaccel::FlipPresent request;
    uint32_t flipVersion;
    bool familyAbi, repeatSurface;
    BigSurfFeedbackReadout *feedback;
    FeedbackSample completedFeedback;
};

static bool completeWithFeedback(BigSurfDisplayPipe::State *state, IOAccelDisplayPipeTransaction2 *transaction,
                                 uint64_t latchTick = 0)
{
    if (state->familyAbi && latchTick)
        familyField<uint64_t>(transaction, kTxCompletionTick) = latchTick;
    if (state->feedback)
        state->completedFeedback = {true, familyField<uint64_t>(transaction, kTxRef) != 0, state->repeatSurface,
                                    familyField<uint32_t>(transaction, kTxId), latchTick};
    return true;
}

// #841: "BigSurfAccelVRR" on the head's framebuffer, when an event count reaches 1, 2, 4, ... 64 and every 64th after.
static void vrrPublish(BigSurfDisplayPipe::State *state, bool force = false)
{
    bsaccel::VrrReadout *v = state->vrr;
    if (!v) return;
    ++v->events;
    if (!force && !(v->events <= 64 ? (v->events & (v->events - 1)) == 0 : v->events % 64 == 0)) return;
    char text[448];
    uint64_t earlyNs = 0, lateNs = 0;
    absolutetime_to_nanoseconds(v->earlyMax, &earlyNs); absolutetime_to_nanoseconds(v->lateMax, &lateNs);
    snprintf(text, sizeof(text), "abi %u on %u version %u refused-v3 %u requests %u limits %u vrr-flips %u none %u free %u "
             "honoured %u past %u clamp-max %u clamp-min %u no-frame %u lost %u stamps %u on-time %u early %u late %u "
             "early-max-us %llu late-max-us %llu missing-fence %u", v->abi, v->on, state->flipVersion, v->refusedV3, v->requests, v->limits,
             v->flips, v->outcome[0], v->outcome[1], v->outcome[2], v->outcome[3], v->outcome[4], v->outcome[5],
             v->outcome[6], v->outcome[7], v->stamps, v->onTime, v->early, v->late, earlyNs / 1000, lateNs / 1000,
             v->missingFence);
    state->framebuffer->setProperty("BigSurfAccelVRR", text);
}

// #604: a transaction with dirty bit 0x80 carries a post-gamma table (IOPresentmentSetPipeGammaTable; CoreDisplay's
// Display::SetEOTF and DisplayPipe::AddEOTF fill it: Night Shift, the display's calibration and the EOTF curves
// folded together). Its entries go to the framebuffer as 3 x 1024 16-bit values (bsaccel::convertPostGamma: values
// clamped to [0, 1], another count resampled linearly), only when they differ from the last table it took; count 0
// is gamma off. No table (the family could not make one: more than 0x20000 entries, or no memory) keeps the last.
static void postGamma(BigSurfDisplayPipe::State *state, const IOAccelDisplayPipeTransaction2 *transaction)
{
    bsaccel::GammaRequest &request = *state->gamma;
    FormatProbe *probe = state->probe;
    const IOAccelDisplayPipeGammaTable2 *table = transaction->getPipePostGammaTable();
    if (!table) {
        if (probe && probeMilestone(++probe->postMissing)) probePublish(probe, state->framebuffer);
        return;
    }
    const uint32_t count = table->getTableCount();
    request.version = bsaccel::kGammaRequestVersion;
    request.entries = bsaccel::convertPostGamma(count, [table, count](uint32_t i, uint32_t (&rgb)[3]) {
        if (i >= count) i = count - 1;
        table->getTableEntry(i, reinterpret_cast<float *>(&rgb[0]), reinterpret_cast<float *>(&rgb[1]),
                             reinterpret_cast<float *>(&rgb[2]));
    }, request.lut) ? bsaccel::kGammaEntries : 0;
    if (state->gammaHave && request.entries == state->gammaEntries &&
        (!request.entries || !memcmp(request.lut, state->gammaLast, sizeof(state->gammaLast)))) {
        if (probe) { ++probe->postSame; if (probeMilestone(probe->postSame)) probePublish(probe, state->framebuffer); }
        return;
    }
    const IOReturn result = state->framebuffer->callPlatformFunction(bsaccel::kGammaSelector, false, &request, nullptr,
                                                                     nullptr, nullptr);
    if (result == kIOReturnSuccess) {
        state->gammaHave = true; state->gammaEntries = request.entries;
        if (request.entries) memcpy(state->gammaLast, request.lut, sizeof(state->gammaLast));
    }
    if (!probe) return;
    const uint32_t n = result == kIOReturnSuccess ? ++probe->postGamma : ++probe->postRefused;
    if (probeMilestone(n)) probePublish(probe, state->framebuffer);
}

// #343: bigsurf-present-trace-for=<seconds>, 1..kTraceMaxSeconds, sets the length of the window
// bigsurf-present-trace-after opens; absent or out of range it stays 90 s with 32768 events. Given, the event limit
// covers 120 Hz for the whole window: a transaction traces at most 9 events (1, 5, 6, a refused flip 8, 7, 2, the RAM
// flip 8, 9, 3) and copySwap adds 4, so 10 per frame. Each pipe (head) has its own count, so two heads need no more.
struct TraceWindow { uint64_t lengthNs; unsigned limit; };
static constexpr unsigned kTraceDefaultSeconds = 90, kTraceDefaultLimit = 32768, kTraceMaxSeconds = 900,
                          kTraceEventsPerSecond = 120 * 10;
static TraceWindow traceWindowFor(bool given, unsigned seconds)
{
    if (!given || !seconds || seconds > kTraceMaxSeconds) return {kTraceDefaultSeconds * 1000000000ULL, kTraceDefaultLimit};
    const unsigned limit = seconds * kTraceEventsPerSecond;
    return {seconds * 1000000000ULL, limit > kTraceDefaultLimit ? limit : kTraceDefaultLimit};
}

struct FlipArmTicks { uint64_t endWaitStart, endWaitEnd; bsaccel::FlipGateTicks gate; };

// tick 0: now; event 9 passes the vblank tick of the latch. Report whether this event was recorded.
static bool tracePipe(BigSurfDisplayPipe::State *state, unsigned surface, unsigned sequence, unsigned event, int result,
                      uint64_t tick = 0, const FlipArmTicks *arm = nullptr)
{
    if (!state->trace) return false;
    if (!tick) tick = mach_absolute_time();
    if (state->traceWindow) {
        uint64_t ns; absolutetime_to_nanoseconds(tick, &ns);
        if (ns < state->traceStartNs) return false;
        if (ns >= state->traceEndNs) {
            if (!state->traceEnded) {
                state->traceEnded = true;
                const unsigned dropped = state->traceCount > state->traceLimit ? state->traceCount - state->traceLimit : 0;
                IOLog("BigSurfPipe window end tick=%llu events=%u dropped=%u limit=%u\n", tick, state->traceCount, dropped,
                      state->traceLimit);
            }
            return false;
        }
        if (!state->traceStarted) {
            // #100 D4 drag stage 1b: the GT's frequency limits once (a max of 800 is Lunar Lake's MERT cap)
            state->traceStarted = true;
            BsxeGtFreq f{kBsxeGtFreqVersion, 1, 0, 0, 0, 0, 0, 0};
            IOReturn rc = state->nub->callPlatformFunction(kBsxeGtFreqSelector, false, &f, nullptr, nullptr, nullptr);
            IOLog("BigSurfPipe window start tick=%llu gt_rc=%d gt_err=%d gt_act=%u gt_min=%u gt_max=%u gt_rpe=%u gt_rp0=%u\n",
                  tick, rc, f.err, f.act, f.min, f.max, f.rpe, f.rp0);
        }
    }
    unsigned index = state->traceCount++;
    const unsigned limit = state->traceLimit;
    if (index >= limit) {
        unsigned dropped = index - limit + 1;
        if ((dropped & (dropped - 1)) == 0) IOLog("BigSurfPipe trace dropped=%u\n", dropped);
        return false;
    }
    if (arm && arm->gate.acquired)
        IOLog("BigSurfPipe trace tick=%llu surface=%u seq=%u event=%u rc=%d end_wait_start=%llu end_wait_end=%llu gate_enter=%llu gate_acquired=%llu\n",
              tick, surface, sequence, event, result, arm->endWaitStart, arm->endWaitEnd, arm->gate.enter, arm->gate.acquired);
    else
        IOLog("BigSurfPipe trace tick=%llu surface=%u seq=%u event=%u rc=%d\n", tick, surface, sequence, event, result);
    return true;
}

// The mapping goes before the descriptor's wiring it maps. Never the entry the plane shows (free flips to
// RAM first; performTransaction does not evict it).
// #676: the three readouts, written together from the counters so they can never disagree with each other.
static void publishPins(BigSurfDisplayPipe::State::PinCounts *c)
{
    if (!c || !c->framebuffer) return;
    c->framebuffer->setProperty("PresentPinsHeld", uint64_t(c->held), 32);
    c->framebuffer->setProperty("PresentPinsReleased", uint64_t(c->released), 32);
    c->framebuffer->setProperty("PresentPinsLeakedUnconfirmed", uint64_t(c->leaked), 32);
}
// #676 R19: the first pin left unconfirmed names itself — address, bytes and class — the way page-leave-mapped and
// pte-foreign record their first occurrence, so a boot that never panics still says which surface was left wired.
// The class is this side's own view: a scanout pin (BigSurfXe's ownership registry files those under ext).
static void noteFirstLeak(BigSurfDisplayPipe::State::PinCounts *c, BigSurfDisplayPipe::State::HeldPin *h)
{
    if (!c || !c->framebuffer || !h || c->leakedFirst) return;
    char text[96];
    snprintf(text, sizeof text, "0x%llx:%u:scanout", (unsigned long long)h->gpuAddress, h->bytes);
    if (c->framebuffer->setProperty("PresentPinsLeakedFirst", text)) c->leakedFirst = true;
}
static void retainCounts(BigSurfDisplayPipe::State::PinCounts *c) { if (c) ++c->refs; }
static void releaseCounts(BigSurfDisplayPipe::State::PinCounts *c)
{
    if (!c) return;
    if (--c->refs == 0) { if (c->framebuffer) c->framebuffer->release(); IOFree(c, sizeof(*c)); }
}
// #676: the pin lease a flip carries. The framebuffer reports it once: latched true when the flip's target is live,
// false when the flip was superseded or dropped first. Released pins are unpinned and the record freed; an unlatched
// report keeps every page wired (freeing what the plane may still scan is the failure this guards) and only counts.
namespace {
struct PinLease {
    BigSurfDisplayPipe::State::PinCounts *counts;   // refcounted: the readouts outlive the pipe
    IOService *nub;           // retained: the pins belong to it
    BigSurfDisplayPipe::State::HeldPin *pins;
    unsigned count;
};
void releasePins(void *ctx, bool latched) {
    auto *lease = static_cast<PinLease *>(ctx);
    if (latched) {
        for (auto *h = lease->pins; h; ) {
            lease->nub->callPlatformFunction(kBsxeScanoutUnpinSelector, false, h->pin, nullptr, nullptr, nullptr);
            auto *next = h->next; IOFree(h, sizeof(*h)); h = next;
        }
        if (lease->counts) {   // a gauge that falls and a total that only grows
            lease->counts->held -= lease->counts->held >= lease->count ? lease->count : lease->counts->held;
            lease->counts->released += lease->count;
            publishPins(lease->counts);
        }
    } else {
        // Unconfirmed: the pages stay wired and stay counted as held, so nothing is lost silently and the leak is
        // visible in both the gauge and the total.
        if (lease->counts) { noteFirstLeak(lease->counts, lease->pins);
                             lease->counts->leaked += lease->count; publishPins(lease->counts); }
        lease->pins = nullptr;   // the nodes stay with the caller's list: counted, never freed
    }
    releaseCounts(lease->counts);
    lease->nub->release();
    IOFree(lease, sizeof(*lease));
}
}
// #676: release held pins whose flip has confirmed they are off the plane (or that were never on it).
static void releasePinsHeld(BigSurfDisplayPipe::State *state)
{
    unsigned n = 0;
    for (auto *h = state->holding; h; ) {
        if (state->nub) state->nub->callPlatformFunction(kBsxeScanoutUnpinSelector, false, h->pin, nullptr, nullptr, nullptr);
        auto *next = h->next; IOFree(h, sizeof(*h)); h = next; ++n;
    }
    state->holding = nullptr;
    if (n && state->counts) {
        state->counts->held -= state->counts->held >= n ? n : state->counts->held;
        state->counts->released += n;
        publishPins(state->counts);
    }
}
static void releaseEntry(BigSurfDisplayPipe::State *state, BigSurfDisplayPipe::State::Entry &entry)
{
    // #676: the plane may still scan this surface (its flip has not latched, or it was just superseded), so the pin
    // is not dropped here: it waits for a flip that latches. See State::holding.
    if (entry.pin && state->nub) {
        if (entry.held) {   // allocated with the pin, so this path allocates nothing
            entry.held->pin = entry.pin; entry.held->next = state->holding; state->holding = entry.held;
            entry.held = nullptr;
            if (state->counts) { ++state->counts->held; publishPins(state->counts); }
        } else if (state->counts) {
            // No node (a pin made before this change, or a failed allocation at pin time): it stays wired and is
            // counted. Unpinning here would free pages the plane may still scan, which is what #676 B prevents.
            noteFirstLeak(state->counts, nullptr);
            ++state->counts->leaked; publishPins(state->counts);
        }
    }
    if (entry.map) entry.map->release();
    if (entry.descriptor) { entry.descriptor->complete(); entry.descriptor->release(); }
    if (entry.surface) entry.surface->release();
    bzero(&entry, sizeof(entry));
}

// Ends an armed wait; after the End call the callback has finished or will never run.
static void endWait(BigSurfDisplayPipe::State *state)
{
    if (state->pending.wait)
        state->nub->callPlatformFunction(bsaccel::kSurfaceWaitEndSelector, false, state->pending.wait, nullptr, nullptr, nullptr);
    state->pending.wait = nullptr;
}

// Drops the pending record. A flip it armed has written PLANE_SURF, so its target is what the plane shows
// from the next vblank on, whether or not its done has run.
static void retirePending(BigSurfDisplayPipe::State *state)
{
    endWait(state);
    if (state->pending.flipping) state->shown = state->pending.next;
    state->pending.transaction = nullptr; state->pending.slot = nullptr; state->pending.next = nullptr;
    state->pending.flipping = false; state->pending.flip = nullptr;
}

// Fence callback: thread context with the fence mutex held, so it only raises the transaction interrupt.
// The family then asks isTransactionComplete on the pipe work loop, where the flip or copy runs.
static void surfaceWritten(void *context)
{
    auto *pipe = static_cast<BigSurfDisplayPipe *>(context);
    pipe->fState->pending.signaled = 1;
    pipe->signalTransactionInterrupt(nullptr);
}

// Flip done: the vblank caller's thread with the framebuffer's vblank lock held, possibly
// inside the flip call, so like surfaceWritten it only records and raises the transaction interrupt.
// It also runs inside a later flip call that supersedes the request; either way only its own record is marked.
static void flipLatched(void *context, uint64_t tick)
{
    auto *flip = static_cast<BigSurfDisplayPipe::State::Flip *>(context);
    flip->tick = tick;
    flip->latched = 1;
    flip->pipe->signalTransactionInterrupt(nullptr);
}

// The done of a flip free() gave up waiting for: it replaces that request so nothing calls into the pipe. The
// request's pin lease is carried to the replacing flip by the framebuffer (ScanoutFlip.hpp), so #676 still reports
// the pins exactly once.
static void flipAbandoned(void *, uint64_t) {}
// Arms a flip of the plane to entry's pages (null: the RAM binding) at the surface's geometry; the
// framebuffer checks it against the current mode. The record is reset first: done may run inside the call.
// #963: a chip-wide sequence stays monotonic across re-creation of a family pipe.
static uint32_t gFlipSequence;
static IOReturn requestFlip(BigSurfDisplayPipe *pipe, BigSurfDisplayPipe::State::Entry *entry, IOSurface *surface,
                            unsigned sequence, void (*done)(void *, uint64_t) = flipLatched, FlipArmTicks *arm = nullptr)
{
    BigSurfDisplayPipe::State *state = pipe->fState;
    BigSurfDisplayPipe::State::Flip *flip = done == flipLatched ? &state->flips[state->flipNext] : nullptr;
    if (flip) *flip = BigSurfDisplayPipe::State::Flip{pipe, 0, 0, 0, 0, 0, 0, 0, 0};
    // #676: the pins waiting for a flip ride this request and are released only once it has latched.
    PinLease *lease = nullptr;
    if (state->holding) {
        lease = static_cast<PinLease *>(IOMallocZero(sizeof(*lease)));
        if (lease) {
            lease->counts = state->counts; retainCounts(state->counts);
            lease->nub = state->nub; lease->nub->retain();
            lease->pins = state->holding;
            for (auto *h = lease->pins; h; h = h->next) ++lease->count;
        } else if (state->counts) {
            // No lease: the pins stay held (they are still in State::holding) and the loss is counted, never
            // released on this path.
            noteFirstLeak(state->counts, state->holding);
            for (auto *h = state->holding; h; h = h->next) ++state->counts->leaked;
            publishPins(state->counts);
        }
    }
    bsaccel::FlipRequest request{bsaccel::kFlipVersion, surface->getPixelFormat(), static_cast<uint32_t>(surface->getWidth()),
        static_cast<uint32_t>(surface->getHeight()), surface->getBytesPerRow(), entry ? entry->pin : nullptr,
        entry ? entry->gpuAddress : 0, done, flip, lease ? releasePins : nullptr, lease, {}};
    // #841: a flip that completes a transaction carries its present request (version 3, bigsurf-vrr=1).
    if (flip && state->flipVersion == bsaccel::kFlipVersion) {
        request.version = bsaccel::kFlipVersion; request.present = state->request;
        request.present.sequence = __atomic_add_fetch(&gFlipSequence, 1, __ATOMIC_RELAXED);
    }
    else request.version = bsaccel::kFlipVersionNoPresent;
    IOReturn result = state->framebuffer->callPlatformFunction(bsaccel::kFlipSelector, false, &request,
                                                               arm ? &arm->gate : nullptr, nullptr, nullptr);
    if (result == kIOReturnBadArgument && request.version == bsaccel::kFlipVersion) {
        // A framebuffer before #841 takes version 2 only: this pipe sends version 2 from now on.
        state->flipVersion = bsaccel::kFlipVersionNoPresent; ++state->vrr->refusedV3; vrrPublish(state, true);
        request.version = bsaccel::kFlipVersionNoPresent; request.present = bsaccel::FlipPresent{};
        result = state->framebuffer->callPlatformFunction(bsaccel::kFlipSelector, false, &request,
                                                          arm ? &arm->gate : nullptr, nullptr, nullptr);
    }
    if (flip && result == kIOReturnSuccess && request.version == bsaccel::kFlipVersion) {
        const bsaccel::FlipPresent &p = request.present;
        flip->vrr = p.vrr; flip->outcome = p.outcome; flip->requested = p.requested; flip->target = p.target;
        flip->minFrame = p.minFrame; flip->maxFrame = p.maxFrame;
        state->vrr->armed(p); vrrPublish(state);
    }
    tracePipe(state, surface->getSurfaceID(), sequence, 8, result, 0, arm);
    probeRequest(state->probe, state->framebuffer, entry ? FormatProbe::Flip : FormatProbe::RamFlip, request.format, result);
    if (lease) {
        if (result == kIOReturnSuccess) state->holding = nullptr;   // the framebuffer owns the list now
        else { releaseCounts(lease->counts); lease->nub->release(); IOFree(lease, sizeof(*lease)); }
    }
    if (result == kIOReturnSuccess) {
        state->pending.flipping = true; state->pending.flip = flip; state->pending.next = entry;
        if (flip) state->flipNext ^= 1;
    }
    return result;
}

static IOReturn copyEntry(BigSurfDisplayPipe::State *state, BigSurfDisplayPipe::State::Entry &slot, unsigned sequence)
{
    IOSurface *surface = slot.surface;
    tracePipe(state, surface->getSurfaceID(), sequence, 7, 0);
    if (!slot.map && !(slot.map = slot.descriptor->map(kIOMapReadOnly))) {
        tracePipe(state, surface->getSurfaceID(), sequence, 2, kIOReturnVMError);
        return kIOReturnVMError;
    }
    bsaccel::CopyRequest request{bsaccel::kCopyVersion, surface->getPixelFormat(),
        reinterpret_cast<const void *>(slot.map->getVirtualAddress()),
        slot.map->getLength(), surface->getWidth(),
        surface->getHeight(), surface->getBytesPerRow()};
    IOReturn result = state->framebuffer->callPlatformFunction(bsaccel::kCopySelector, false, &request,
                                                                nullptr, nullptr, nullptr);
    tracePipe(state, surface->getSurfaceID(), sequence, 2, result);
    probeRequest(state->probe, state->framebuffer, FormatProbe::Copy, request.format, result);
    return result;
}

// Shows slot's frame once its write fence has signaled (fence state 1 or 2): a flip to the surface's own
// pages. Without a recorded fence, a mapping or the framebuffer's consent, the copy into the RAM block and
// a flip back to the RAM binding when the plane shows a surface. pending.flipping says a flip was armed:
// the transaction completes at its latch; otherwise the frame is shown when this returns Success.
static IOReturn present(BigSurfDisplayPipe *pipe, BigSurfDisplayPipe::State::Entry &slot, unsigned sequence, uint32_t fence,
                        FlipArmTicks *arm = nullptr)
{
    BigSurfDisplayPipe::State *state = pipe->fState;
    state->pending.flipping = false; state->pending.flip = nullptr;
    if (slot.pin && fence != bsaccel::kSurfaceNoFence &&
        requestFlip(pipe, &slot, slot.surface, sequence, flipLatched, arm) == kIOReturnSuccess)
        return kIOReturnSuccess;
    IOReturn result = copyEntry(state, slot, sequence);
    if (result == kIOReturnSuccess && state->shown) requestFlip(pipe, nullptr, slot.surface, sequence);
    return result;
}

bool BigSurfDisplayPipe::bindFramebuffer(IOService *framebuffer, IOService *nub, bool trace, unsigned slot)
{
    if (!framebuffer || !nub || fState) return false;
    State *state = static_cast<State *>(IOMallocZero(sizeof(State)));
    if (!state) return false;
    framebuffer->retain(); nub->retain();
    state->framebuffer = framebuffer;
    // #676: the pin readouts live in this block, refcounted, so a lease released after this pipe is gone still
    // updates them.
    state->counts = static_cast<State::PinCounts *>(IOMallocZero(sizeof(State::PinCounts)));
    if (state->counts) { state->counts->framebuffer = framebuffer; framebuffer->retain(); state->counts->refs = 1;
                         publishPins(state->counts); }
    state->nub = nub;
    state->trace = trace;
    unsigned delay = 0;
    state->traceLimit = 512;
    if (trace && PE_parse_boot_argn("bigsurf-present-trace-after", &delay, sizeof(delay)) && delay <= 86400) {
        unsigned seconds = 0;
        const TraceWindow window = traceWindowFor(PE_parse_boot_argn("bigsurf-present-trace-for", &seconds, sizeof(seconds)),
                                                  seconds);
        state->traceWindow = true;
        state->traceLimit = window.limit;
        state->traceStartNs = (uint64_t)delay * 1000000000ULL;
        state->traceEndNs = state->traceStartNs + window.lengthNs;
    }
    // bigsurf-flip=1 flips fenced surfaces; otherwise every surface is copied as before.
    unsigned flip = 0;
    state->flip = PE_parse_boot_argn("bigsurf-flip", &flip, sizeof(flip)) && flip == 1;
    state->slot = slot; state->announce = true;
    if (formatProbeEnabled()) state->probe = static_cast<FormatProbe *>(IOMallocZero(sizeof(FormatProbe)));
    unsigned gamma = 0;   // #604: bigsurf-gamma=1, the post-gamma consumer
    if (PE_parse_boot_argn(bsaccel::kGammaBootArg, &gamma, sizeof(gamma)) && gamma == 1)
        state->gamma = static_cast<bsaccel::GammaRequest *>(IOMallocZero(sizeof(bsaccel::GammaRequest)));
    if (state->gamma && state->probe) state->probe->gamma = true;
    // #841 VRR9: bigsurf-vrr=1 (the VRR twin's offer) turns the present request and the stamps on, on the kernel the
    // transaction offsets were read from; on another the readout says abi 0 and the pipe flips as before (version 2).
    unsigned vrr = 0;
    state->flipVersion = bsaccel::kFlipVersionNoPresent;
    if (PE_parse_boot_argn(bsaccel::kVrrBootArg, &vrr, sizeof(vrr)) && vrr == 1)
        state->vrr = static_cast<bsaccel::VrrReadout *>(IOMallocZero(sizeof(bsaccel::VrrReadout)));
    state->familyAbi = bsaccel::vrrAbiMatches(::version, 256, ::version_major, ::version_minor, ::version_revision);
    if (state->vrr) {
        state->vrr->abi = state->familyAbi;
        state->vrr->on = state->vrr->abi;
        if (state->vrr->on) state->flipVersion = bsaccel::kFlipVersion;
    }
    state->marks = BigSurfMarkReadout::create();
    if (state->marks && !framebuffer->setProperty(BigSurfMarkReadout::key, state->marks)) {
        state->marks->release(); state->marks = nullptr;
    }
    if (state->familyAbi) state->feedback = BigSurfFeedbackReadout::create();
    if (state->feedback && !framebuffer->setProperty(BigSurfFeedbackReadout::key, state->feedback)) {
        state->feedback->release(); state->feedback = nullptr;
    }
    fState = state;
    vrrPublish(state, true);
    // BigSurfXe's pipe A vblank becomes the framebuffer's source; a refusal leaves its timer.
    framebuffer->callPlatformFunction(bsaccel::kBindGpuSelector, false, nub, nullptr, nullptr, nullptr);
    return true;
}

// #373 F4: each display transaction marks a frame for BigSurfPower's frame boost. The link
// (kern.bigsurf_power.link, CTLFLAG_KERN, published at BigSurfPower's patcher load, before the AuxKC loads) is
// looked up once; without bsp-link=1 it stays null, and Link::mark stays null without bsp-boost=1.
#include "../../BigSurfPower/Link.hpp"
extern "C" int sysctlbyname(const char *, void *, size_t *, void *, size_t);
static bsp::Link *gPowerLink;
static uint32_t gPowerLinkLooked;
static bool markFrame(uint64_t &tick)
{
    if (!__atomic_load_n(&gPowerLinkLooked, __ATOMIC_ACQUIRE)) {
        uint64_t address = 0;
        size_t size = sizeof(address);
        bsp::Link *l = nullptr;
        if (!sysctlbyname("kern.bigsurf_power.link", &address, &size, nullptr, 0) && size == sizeof(address))
            l = reinterpret_cast<bsp::Link *>(uintptr_t(address));
        __atomic_store_n(&gPowerLink, bsp::linkUsable(l) ? l : nullptr, __ATOMIC_RELEASE);
        __atomic_store_n(&gPowerLinkLooked, 1U, __ATOMIC_RELEASE);
    }
    tick = mach_absolute_time();
    return bsp::linkMark(__atomic_load_n(&gPowerLink, __ATOMIC_ACQUIRE), 1 /* boost::Frame */, tick);
}

IOReturn BigSurfDisplayPipe::performTransaction(IOAccelDisplayPipeTransaction2 *transaction)
{
    fCompletedCopy = nullptr;
    if (!transaction) return kIOReturnBadArgument;
    uint64_t markTick;
    const bool markIssued = markFrame(markTick); // Keep the mark before transaction handling, including failures.
    // The previous true completion has now gone through the family's notification path.
    FeedbackSample &previous = fState->completedFeedback;
    if (previous.valid) {
        fState->feedback->record(previous, familyField<uint32_t>(this, kPipeNotificationId),
                                 familyField<int32_t>(this, kPipeNotificationResult));
        previous.valid = false;
    }
    // The family performs only with no live transaction: a pending record left here was retired by the family.
    retirePending(fState);
    const uint64_t dirty = transaction->getTransactionDirtyBits();
    probeTransaction(fState->probe, fState->framebuffer, transaction, dirty);
    if (fState->gamma && (dirty & bsaccel::kDirtyPostGamma)) postGamma(fState, transaction);
    // #841: WindowServer's present request for this frame (the timestamp, the per-frame line limits)
    fState->request = bsaccel::FlipPresent{};
    if (fState->flipVersion == bsaccel::kFlipVersion) {
        fState->request = bsaccel::vrrRequest(dirty, (dirty & bsaccel::kDirtyTimeStamp) ? transaction->getTimeStamp() : 0,
                                              reinterpret_cast<const uint8_t *>(transaction));
        fState->vrr->requests += fState->request.requested != 0;
        fState->vrr->limits += fState->request.limits;
    }
    IOSurface *surface = transaction->getPlaneIOSurface(0, 0);
    if (fState->feedback)
        fState->repeatSurface = surface && fState->shown && surface == fState->shown->surface;
    OSObject *resource = transaction->getPlaneResource(0, 0);
    const unsigned surfaceID = surface ? surface->getSurfaceID() : 0;
    if (fState->marks) fState->marks->record(markIssued, surface != nullptr, surfaceID, resource != nullptr, dirty, markTick);
    if (!surface) {
        if (resource) return kIOReturnUnsupported;
        fCompletedCopy = transaction; signalTransactionInterrupt(nullptr); return kIOReturnSuccess;
    }
    unsigned sequence = ++fState->sequence;
    tracePipe(fState, surfaceID, sequence, 1, 0);
    IOMemoryDescriptor *descriptor = surface->getMemoryDescriptor();
    if (!descriptor) { tracePipe(fState, surfaceID, sequence, 2, kIOReturnNoMemory); return kIOReturnNoMemory; }
    State::Entry *slot = nullptr;
    for (auto &entry : fState->entries) {
        if (entry.surface == surface && entry.descriptor == descriptor) { slot = &entry; break; }
        if (entry.surface == surface && &entry != fState->shown) releaseEntry(fState, entry);
    }
    if (!slot) {
        // Least recently used, never the entry the plane shows.
        for (auto &entry : fState->entries)
            if (&entry != fState->shown && (!slot || !entry.surface || (slot->surface && entry.age < slot->age))) slot = &entry;
        releaseEntry(fState, *slot);
        surface->retain(); descriptor->retain();
        IOReturn result = descriptor->prepare();
        if (result != kIOReturnSuccess) { tracePipe(fState, surfaceID, sequence, 2, result); descriptor->release(); surface->release(); return result; }
        slot->surface = surface; slot->descriptor = descriptor;
        // The scanout mapping lives as long as the entry; a refusal leaves the copy.
        BsxeScanoutPin pin{kBsxeScanoutVersion, surface->getPixelFormat(), descriptor, static_cast<uint32_t>(surface->getWidth()),
            static_cast<uint32_t>(surface->getHeight()), surface->getBytesPerRow(), nullptr, 0};
        // #676: the node that will carry this pin off the plane is allocated here, while the pin is made, so the
        // release path never allocates. No node, no pin: the copy path carries the frame instead.
        if (fState->flip && fState->nub && !slot->held)
            slot->held = static_cast<State::HeldPin *>(IOMalloc(sizeof(State::HeldPin)));
        if (slot->held) {   // #676 R19: what the leak record will name, captured with the pin
            slot->held->gpuAddress = pin.gpuAddress;
            slot->held->bytes = descriptor->getLength() > 0xffffffffULL ? 0xffffffffU : uint32_t(descriptor->getLength());
        }
        if (fState->flip && fState->nub && slot->held) {
            const IOReturn pinned = fState->nub->callPlatformFunction(kBsxeScanoutPinSelector, false, &pin, nullptr, nullptr, nullptr);
            probeRequest(fState->probe, fState->framebuffer, FormatProbe::Pin, pin.format, pinned);
            if (pinned == kIOReturnSuccess) { slot->pin = pin.pin; slot->gpuAddress = pin.gpuAddress; }
        }
    }
    slot->age = ++fState->clock;
    // #989: a transaction that will flip this head has begun (trace event 1): BigSurfXe's bridge hears of it before
    // the fence wait, where so far it saw a flip only when it was armed (ScanoutFlip.hpp). Only for a surface with a
    // scanout pin; a surface without one is copied and arms no flip of its own.
    if (fState->announce && fState->nub && slot->pin) {
        BsxeKmsTransaction begun{kBsxeTransactionVersion, fState->slot};
        const IOReturn told = fState->nub->callPlatformFunction(kBsxeTransactionSelector, false, &begun, nullptr, nullptr, nullptr);
        if (told != kIOReturnSuccess && told != kIOReturnNotReady) {
            fState->announce = false;
            IOLog("BigSurfPipe slot %u: transactions not announced rc=0x%x\n", fState->slot, static_cast<unsigned>(told));
        }
    }
    // Wait for the surface's last GPU write as commit_tail waits on the plane's fence. Cleared before the
    // arm, since the callback may run inside it. free() drops the nub, so a perform during the base free copies.
    bsaccel::BsxeSurfaceWait wait{bsaccel::kSurfaceWaitVersion, surfaceID,
        reinterpret_cast<uint64_t>(surface), surfaceWritten, this, 0, 0, nullptr};
    fState->pending.signaled = 0;
    uint32_t found = fState->nub && fState->nub->callPlatformFunction(bsaccel::kSurfaceWaitArmSelector, false, &wait,
        nullptr, nullptr, nullptr) == kIOReturnSuccess ? wait.state : bsaccel::kSurfaceNoFence;
    tracePipe(fState, surfaceID, sequence, 5, static_cast<int>(found));
    if (fState->vrr && slot->pin && found == bsaccel::kSurfaceNoFence) {
        ++fState->vrr->missingFence;
        vrrPublish(fState, true);
    }
    if (found == bsaccel::kSurfaceArmed) {
        fState->pending.transaction = transaction; fState->pending.slot = slot;
        fState->pending.sequence = sequence; fState->pending.wait = wait.wait;
        return kIOReturnSuccess;
    }
    IOReturn result = present(this, *slot, sequence, found);
    if (result != kIOReturnSuccess) return result;
    if (fState->pending.flipping) {
        fState->pending.transaction = transaction; fState->pending.slot = slot; fState->pending.sequence = sequence;
        return kIOReturnSuccess;
    }
    // The copy is finished: raise the transaction interrupt as ICL's flip-done interrupt does, so the
    // family's transaction_interrupt_gated retires it now instead of at the next event or timeout.
    fCompletedCopy = transaction; signalTransactionInterrupt(nullptr);
    return kIOReturnSuccess;
}

// Legacy desktop path: IOAccelLegacySurface::submit_swap passes the back buffer and, when the surface
// is the full-screen one, getFramebufferResource(fb, 0) = pipe+0xe0 (0x156ec, 0x4a13a) to the
// surface's submitSwapBlit slot. That resource is the framebuffer's aperture (initFramebufferResource),
// so the frame goes through the framebuffer's copy endpoint, which serializes with modeset and teardown.
// Other destinations are surface-to-surface swaps with no GPU to perform them. The family has wired the
// source (prepare_buffers); resource fields as initSurfaceBuffer recorded them (0x232fe-0x23363) and
// the backing descriptor at memory+0xd0 (IOAccelSysMemory::withOptions 0x548dc). That descriptor lives
// only as long as the resource's memory: an IOMultiMemoryDescriptor over pages the family frees with
// the resource, so nothing of it is kept past this call (round 4 panic: a cached one was completed after
// its parts were gone, IOMultiMemoryDescriptor::complete <- copySwap). The family wired it for the swap,
// so the copy only needs a mapping for its duration.
void BigSurfDisplayPipe::copySwap(IOAccelResource2 *source, IOAccelResource2 *destination)
{
    const auto *pipe = reinterpret_cast<const uint8_t *>(this);
    if (destination != *reinterpret_cast<IOAccelResource2 *const *>(pipe + 0xe0)) return;
    const auto *fields = reinterpret_cast<const uint8_t *>(source);
    const uint8_t *memory = *reinterpret_cast<const uint8_t *const *>(fields + 0x88);
    IOMemoryDescriptor *descriptor = *reinterpret_cast<IOMemoryDescriptor *const *>(memory + 0xd0);
    unsigned sequence = ++fState->sequence;
    IOMemoryMap *map = descriptor->map(kIOMapReadOnly);
    if (!map) { tracePipe(fState, 0, sequence, 4, kIOReturnVMError); return; }
    uint16_t bytes = *reinterpret_cast<const uint16_t *>(fields + 0xd8);
    bsaccel::CopyRequest request{bsaccel::kCopyVersion, bytes == 4 ? bsaccel::kBGRA : 0u,
        reinterpret_cast<const void *>(map->getVirtualAddress()), map->getLength(),
        *reinterpret_cast<const uint16_t *>(fields + 0xb0), *reinterpret_cast<const uint16_t *>(fields + 0xb2),
        *reinterpret_cast<const uint64_t *>(fields + 0xb8)};
    IOReturn result = fState->framebuffer->callPlatformFunction(bsaccel::kCopySelector, false, &request,
                                                                 nullptr, nullptr, nullptr);
    map->release();
    tracePipe(fState, 0, sequence, 4, result);
    probeRequest(fState->probe, fState->framebuffer, FormatProbe::Swap, bytes, result);
}

bool BigSurfDisplayPipe::isTransactionComplete(IOAccelDisplayPipeTransaction2 *transaction)
{
    if (!transaction) return false;
    // An unbound pipe has no state and falls through to the base.
    if (fState && transaction == fState->pending.transaction) {
        State::Entry *slot = fState->pending.slot;
        unsigned sequence = fState->pending.sequence;
        unsigned id = slot->surface->getSurfaceID();
        if (fState->pending.wait) {
            if (!fState->pending.signaled) return false;
            const bool sampled = tracePipe(fState, id, sequence, 6, 0);
            FlipArmTicks arm;
            if (sampled) arm = FlipArmTicks{mach_absolute_time(), 0, {0, 0}};
            endWait(fState);
            if (sampled) arm.endWaitEnd = mach_absolute_time();
            // A failed copy drops the frame; the transaction is retired either way.
            IOReturn result = present(this, *slot, sequence, bsaccel::kSurfaceArmed, sampled ? &arm : nullptr);
            if (fState->pending.flipping) return false;
            tracePipe(fState, id, sequence, 3, result);
            retirePending(fState);
            return completeWithFeedback(fState, transaction);
        }
        // An armed flip completes when it has latched.
        State::Flip *flip = fState->pending.flip;
        if (!flip->latched) return false;
        // Event 10 dates notification only. The frame latched with no measured active edge.
        const bool traced = tracePipe(fState, id, sequence, flip->tick ? 9 : 10, 0, flip->tick);
        if (flip->vrr && flip->tick) {   // #841: the latch of a frame of the VRR twin, as Apple reports it
            bsaccel::VrrStamp stamp = bsaccel::vrrStamp(flip->tick, flip->minFrame, flip->maxFrame);
            reportVRRStampInfo(reinterpret_cast<IOAccelDisplayPipeVRRTimeStampInfo *>(&stamp));
            fState->vrr->latch(flip->tick, flip->target);
            if (traced)
                IOLog("BigSurfPipe vrr seq=%u requested=%llu target=%llu latch=%llu min=%llu max=%llu outcome=%u\n", sequence,
                      flip->requested, flip->target, flip->tick, flip->minFrame, flip->maxFrame, flip->outcome);
            vrrPublish(fState);
        }
        retirePending(fState);
        tracePipe(fState, id, sequence, 3, 0);
        return completeWithFeedback(fState, transaction, flip->tick);
    }
    if (transaction == fCompletedCopy) {
        tracePipe(fState, 0, fState->sequence, 3, 0);
        fCompletedCopy = nullptr; return completeWithFeedback(fState, transaction);
    }
    return IOAccelLegacyDisplayPipe::isTransactionComplete(transaction);
}

void BigSurfDisplayPipe::free()
{
    State *saved = fState;
    // teardown_workloop in the base free zeroes the event source a later signal would use.
    if (saved) {
        // A flip still armed (a RAM flip too) carries a done that points at this pipe; the RAM flip below
        // supersedes it, which runs that done once inside the call.
        State::Entry *armed = saved->pending.flipping ? saved->pending.slot : nullptr;
        retirePending(saved);
        // Back to the RAM binding and its latch before the mappings go, as Linux unpins after the vblank.
        // Bounded by the framebuffer's timer fallback (4 periods) plus the two ticks that see the latch.
        State::Entry *geometry = saved->shown ? saved->shown : armed;
        // #676: every pin still held goes to this RAM flip, which releases them when its target is live (Linux's
        // drm_atomic_helper_shutdown disables the plane before anything is freed). A flip that never confirms keeps
        // them wired and is counted, never freed: an unconfirmed flip leaves present()'s copy unread.
        for (auto &entry : saved->entries)
            if (entry.pin && saved->nub) {
                if (entry.held) {
                    entry.held->pin = entry.pin; entry.held->next = saved->holding; saved->holding = entry.held;
                    entry.held = nullptr;
                    if (saved->counts) ++saved->counts->held;
                } else if (saved->counts) {
                    noteFirstLeak(saved->counts, nullptr);   // no node: the address is not known here
                    ++saved->counts->leaked;
                }
                entry.pin = nullptr;
            }
        publishPins(saved->counts);
        if (!geometry) {
            // shown == null and no flip armed: the last retirement was the RAM flip that latched, so the plane is on
            // the RAM binding and every held surface is already off-screen. Nothing to wait for.
            releasePinsHeld(saved);
        } else if (requestFlip(this, nullptr, geometry->surface, ++saved->sequence) == kIOReturnSuccess) {
            State::Flip *ram = saved->pending.flip;
            for (unsigned ms = 0; !ram->latched && ms < 6 * 17; ++ms) IOSleep(1);
            // Still pending: an inert request replaces it so a later latch never calls into this freed pipe. Its
            // done points at nothing, and #676's lease is carried to the replacing flip, so the pins are released
            // by that flip's latch — or counted as leaked if it never comes.
            if (!ram->latched) requestFlip(this, nullptr, geometry->surface, saved->sequence, flipAbandoned);
        }
        if (saved->holding && saved->counts) {
            // The RAM flip was refused or never asked for: nothing will confirm these, so they stay wired and are
            // counted as leaked (the gauge already holds them; the total records that they are unconfirmed).
            noteFirstLeak(saved->counts, saved->holding);
            for (auto *h = saved->holding; h; h = h->next) ++saved->counts->leaked;
            publishPins(saved->counts);
        }
        retirePending(saved);
        saved->shown = nullptr;   // a perform inside the base free copies and flips nothing
        saved->framebuffer->callPlatformFunction(bsaccel::kBindGpuSelector, false, nullptr, nullptr, nullptr, nullptr);
        saved->nub->release(); saved->nub = nullptr;
    }
    IOAccelLegacyDisplayPipe::free();
    if (saved) {
        for (auto &entry : saved->entries) releaseEntry(saved, entry);
        releaseCounts(saved->counts); saved->counts = nullptr;
        if (saved->marks) {
            saved->framebuffer->removeProperty(BigSurfMarkReadout::key);
            saved->marks->release(); // A concurrent registry reader retains its own property reference.
        }
        if (saved->feedback) {
            saved->framebuffer->removeProperty(BigSurfFeedbackReadout::key);
            saved->feedback->release();
        }
        saved->framebuffer->release();
        if (saved->probe) IOFree(saved->probe, sizeof(FormatProbe));
        if (saved->gamma) IOFree(saved->gamma, sizeof(bsaccel::GammaRequest));
        if (saved->vrr) IOFree(saved->vrr, sizeof(bsaccel::VrrReadout));
        IOFree(saved, sizeof(State));
    }
}
