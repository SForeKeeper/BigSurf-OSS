// Key remapping and typing quiet time with synthetic HID layouts and reports.
#include "SyntheticKeyboards.hpp"
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/KeyRemap.hpp"
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/TypingQuiet.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

using namespace TypeCover;

constexpr auto& typeCoverKeyboard = TestKeyboard::cover;
constexpr auto& flexKeyboard = TestKeyboard::flex;

typedef std::vector<uint8_t> Bytes;
struct Out {
    std::vector<Bytes> reports;
    void operator()(const uint8_t *b, size_t n) { reports.push_back(Bytes(b, b + n)); }
};
// Report 1: id, modifiers, ten keyboard usages, as the cover sends it.
static Bytes kbd(uint8_t mods, std::initializer_list<uint8_t> keys) {
    Bytes r(12, 0); r[0] = 1; r[1] = mods;
    unsigned i = 2; for (uint8_t k : keys) r[i++] = k;
    return r;
}
static Bytes csmr(uint16_t usage) { return Bytes {3, uint8_t(usage & 0xff), uint8_t(usage >> 8)}; }
static Bytes fnReport(bool fn, bool lock) { return Bytes {0x5b, uint8_t((fn ? 1 : 0) | (lock ? 2 : 0))}; }
static bool hasKey(const Bytes &r, uint8_t usage) {
    for (unsigned i = 2; i < 12; ++i) if (r[i] == usage) return true;
    return false;
}
static RemapEntry pair(uint16_t fp, uint16_t fu, uint16_t tp, uint16_t tu) { return RemapEntry {KeyUsage {fp, fu}, KeyUsage {tp, tu}}; }
struct Keyboard {
    KeyReportLayout layout;
    KeyRemapper remapper;
    explicit Keyboard(const uint8_t *d, size_t n) { assert(layout.parse(d, n)); }
    template<class Table>
    Out send(const Table &t, const Bytes &r, bool *typed = nullptr, uint64_t ns = 0) {
        Out o; bool k = remapper.process(layout, t, r.data(), r.size(), [&](const uint8_t *b, size_t n) { o(b, n); }, ns);
        if (typed) *typed = k;
        return o;
    }
};

static void testLayouts() {
    for (int cover = 0; cover < 2; ++cover) {
        KeyReportLayout l;
        assert(cover ? l.parse(flexKeyboard, sizeof(flexKeyboard)) : l.parse(typeCoverKeyboard, sizeof(typeCoverKeyboard)));
        assert(l.numbered);
        assert(l.modifiers.present && l.modifiers.id == 1 && l.modifiers.bit == 8);
        assert(l.keys.present && l.keys.id == 1 && l.keys.byte == 2 && l.keys.count == 10 && l.keys.max == 0x91);
        assert(l.consumer.present && l.consumer.id == 3 && l.consumer.byte == 1 && l.consumer.count == 1 && l.consumer.max == 0x3ff);
        // Generic Desktop 0x97 (Fn) and 0x98 (Fn lock): input bits 0 and 1 of report 0x5b.
        assert(l.fn.present && l.fn.id == 0x5b && l.fn.bit == 8);
        assert(l.fnLock.present && l.fnLock.id == 0x5b && l.fnLock.bit == 9);
        assert(l.bytes[1] == 12 && l.bytes[3] == 3 && l.bytes[0x5b] == 2);
        assert(l.encodes(KeyUsage {kPageKeyboard, 0x91}) && !l.encodes(KeyUsage {kPageKeyboard, 0x92}));
        assert(l.encodes(KeyUsage {kPageConsumer, 0x3ff}) && !l.encodes(KeyUsage {kPageConsumer, 0x400}));
        assert(l.encodes(KeyUsage {kPageKeyboard, 0xe7}));
    }
    // A truncated descriptor, or a long item, is refused.
    KeyReportLayout l;
    assert(!l.parse(typeCoverKeyboard, 21));
    const uint8_t longItem[] = {0xfe, 0x00, 0x00};
    assert(!l.parse(longItem, sizeof(longItem)));
}

static void testTable() {
    RemapTable t;
    RemapEntry swap[] = {pair(7, 0xe0, 7, 0xe3), pair(7, 0xe3, 7, 0xe0)};
    assert(t.assign(swap, 2) && t.count == 2);
    assert(t.lookup(KeyUsage {7, 0xe0}).usage == 0xe3 && t.lookup(KeyUsage {7, 0x04}).usage == 0x04);
    RemapEntry self[] = {pair(7, 0x3a, 7, 0x3b), pair(7, 0x04, 7, 0x04)};
    assert(!t.assign(self, 2) && t.count == 2 && t.entries[0].to.usage == 0xe3);  // all or nothing
    RemapEntry twice[] = {pair(7, 0x3a, 7, 0x3b), pair(7, 0x3a, 7, 0x3c)};
    assert(!t.assign(twice, 2));
    RemapEntry toFn[] = {pair(7, 0xe0, 1, 0x97)};
    assert(!t.assign(toFn, 1));
    RemapEntry fromFn[] = {pair(1, 0x97, 7, 0xe0), pair(7, 0x40, 0x0c, 0xcd), pair(0x0c, 0x6f, 7, 0x3b)};
    assert(t.assign(fromFn, 3));
    RemapEntry badPage[] = {pair(9, 1, 7, 4)};
    assert(!t.assign(badPage, 1));
    RemapEntry noKey[] = {pair(7, 0x01, 7, 0x04)};  // ErrorRollOver is not a key
    assert(!t.assign(noKey, 1));
    RemapEntry many[RemapTable::kMaxEntries + 1];
    for (unsigned i = 0; i <= RemapTable::kMaxEntries; ++i) many[i] = pair(7, uint16_t(0x04 + i), 7, 0x3a);
    assert(!t.assign(many, RemapTable::kMaxEntries + 1));
    assert(t.assign(many, RemapTable::kMaxEntries));
    assert(t.assign(nullptr, 0) && t.count == 0);
}

static void testPassThrough() {
    Keyboard k(typeCoverKeyboard, sizeof(typeCoverKeyboard));
    RemapTable empty;
    Bytes r = kbd(0x02, {0x04, 0x05});
    Out o = k.send(empty, r);
    assert(o.reports.size() == 1 && o.reports[0] == r);
    // #703 KeyboardReleasedKeys reads this at a detach: the modifier and both
    // keys, with no remap table.
    assert(k.remapper.heldCount() == 3);
    // A table that does not touch the held keys changes nothing either.
    RemapTable t; RemapEntry e[] = {pair(7, 0x3a, 7, 0x3b)}; assert(t.assign(e, 1));
    r = kbd(0x02, {0x04, 0x05, 0x06});
    o = k.send(t, r);
    assert(o.reports.size() == 1 && o.reports[0] == r);
}

static void testKeyAndModifierSwap() {
    Keyboard k(typeCoverKeyboard, sizeof(typeCoverKeyboard));
    RemapTable t;
    RemapEntry e[] = {pair(7, 0xe0, 7, 0xe3), pair(7, 0xe3, 7, 0xe0), pair(7, 0x3e, 7, 0x3a)};
    assert(t.assign(e, 3));
    bool typed = false;
    Out o = k.send(t, kbd(0x01, {}), &typed);       // left control down
    assert(o.reports.size() == 1 && o.reports[0][1] == 0x08 && !typed);
    o = k.send(t, kbd(0x09, {0x3e}), &typed);       // + left GUI + F5
    assert(o.reports[0][1] == 0x09 && hasKey(o.reports[0], 0x3a) && !hasKey(o.reports[0], 0x3e) && typed);
    o = k.send(t, kbd(0x00, {}));
    assert(o.reports.size() == 1 && o.reports[0] == kbd(0x00, {}));
    // Back to identity: later reports pass unchanged.
    Bytes plain = kbd(0x00, {0x04});
    o = k.send(t, plain);
    assert(o.reports.size() == 1 && o.reports[0] == plain && k.remapper.heldCount() == 1);
}

// A key held while its mapping changes releases what it pressed.
static void testRolloverAcrossTableChange() {
    Keyboard k(flexKeyboard, sizeof(flexKeyboard));
    RemapTable t; RemapEntry ab[] = {pair(7, 0x04, 7, 0x05)}; assert(t.assign(ab, 1));
    Out o = k.send(t, kbd(0, {0x04}));
    assert(hasKey(o.reports[0], 0x05) && !hasKey(o.reports[0], 0x04));
    RemapEntry ac[] = {pair(7, 0x04, 7, 0x06)}; assert(t.assign(ac, 1));
    o = k.send(t, kbd(0, {0x04, 0x07}));            // a still held, d pressed
    assert(hasKey(o.reports[0], 0x05) && hasKey(o.reports[0], 0x07) && !hasKey(o.reports[0], 0x06));
    o = k.send(t, kbd(0, {0x07}));                  // a released: b goes up, never c
    assert(!hasKey(o.reports[0], 0x05) && !hasKey(o.reports[0], 0x06) && hasKey(o.reports[0], 0x07));
    o = k.send(t, kbd(0, {0x07, 0x04}));            // pressed again: the new mapping
    assert(hasKey(o.reports[0], 0x06) && hasKey(o.reports[0], 0x07));
    o = k.send(t, kbd(0, {}));
    assert(o.reports[0] == kbd(0, {}));
    // ErrorRollOver: the array is undefined, held keys stay as they were.
    o = k.send(t, kbd(0, {0x04}));
    assert(hasKey(o.reports[0], 0x06));
    o = k.send(t, kbd(0x02, {1, 1, 1, 1, 1, 1, 1, 1, 1, 1}));
    assert(o.reports[0][1] == 0x02 && o.reports[0][2] == 1 && k.remapper.heldCount() == 2);
    o = k.send(t, kbd(0, {0x04}));
    assert(hasKey(o.reports[0], 0x06) && o.reports[0][1] == 0 && k.remapper.heldCount() == 1);
    o = k.send(t, kbd(0, {}));
    assert(o.reports[0] == kbd(0, {}) && k.remapper.heldCount() == 0);
}

// Keyboard to consumer and back: the other report is synthesized from the
// last one the cover sent, and released when the key comes up.
static void testCrossPage() {
    Keyboard k(typeCoverKeyboard, sizeof(typeCoverKeyboard));
    RemapTable t; RemapEntry e[] = {pair(7, 0x40, 0x0c, 0xcd), pair(0x0c, 0x6f, 7, 0x3b)}; assert(t.assign(e, 2));
    Out o = k.send(t, kbd(0, {0x40}));              // F7 -> play/pause
    assert(o.reports.size() == 2 && o.reports[0] == kbd(0, {}) && o.reports[1] == csmr(0xcd));
    o = k.send(t, kbd(0, {}));
    assert(o.reports.size() == 2 && o.reports[0] == kbd(0, {}) && o.reports[1] == csmr(0));
    // Brightness up -> F2 while a is held on the keyboard report.
    o = k.send(t, kbd(0, {0x04}));
    assert(o.reports.size() == 1 && o.reports[0] == kbd(0, {0x04}));
    o = k.send(t, csmr(0x6f));
    assert(o.reports.size() == 2 && o.reports[0] == csmr(0));
    assert(hasKey(o.reports[1], 0x04) && hasKey(o.reports[1], 0x3b));
    o = k.send(t, csmr(0));
    assert(o.reports.size() == 2 && o.reports[0] == csmr(0) && o.reports[1] == kbd(0, {0x04}));
    // An unmapped consumer key passes on its own.
    o = k.send(t, csmr(0xe9));
    assert(o.reports.size() == 1 && o.reports[0] == csmr(0xe9));
    o = k.send(t, csmr(0));
    // A target the report cannot carry is not applied.
    RemapEntry wide[] = {pair(7, 0x04, 7, 0xa0)}; assert(t.assign(wide, 1));
    o = k.send(t, kbd(0, {0x04}));
    assert(o.reports.size() == 1 && o.reports[0] == kbd(0, {0x04}));
    k.send(t, kbd(0, {}));
}

// Fn reported as System Function Shift: Fn -> left control, the Fn lock bit kept.
static void testFn() {
    Keyboard k(flexKeyboard, sizeof(flexKeyboard));
    RemapTable empty;
    Out o = k.send(empty, fnReport(true, true));
    assert(o.reports.size() == 1 && o.reports[0] == fnReport(true, true));
    assert(k.remapper.fnPresses == 1 && k.remapper.fnLockKnown && k.remapper.fnLocked);
    k.send(empty, fnReport(false, true));
    RemapTable t; RemapEntry e[] = {pair(1, 0x97, 7, 0xe0)}; assert(t.assign(e, 1));
    o = k.send(t, fnReport(true, false));
    assert(o.reports.size() == 2 && o.reports[0] == fnReport(false, false) && o.reports[1] == kbd(0x01, {}));
    assert(k.remapper.fnPresses == 2 && !k.remapper.fnLocked);
    // The Flex's call-mute report (0x5e) passes and takes no remap slot.
    Bytes mute {0x5e, 0x01};
    o = k.send(t, mute);
    assert(o.reports.size() == 1 && o.reports[0] == mute);
    o = k.send(t, kbd(0x00, {0x06}));               // Fn+c becomes control+c
    assert(o.reports.size() == 1 && o.reports[0] == kbd(0x01, {0x06}));
    o = k.send(t, kbd(0x00, {}));
    o = k.send(t, fnReport(false, false));
    assert(o.reports.size() == 2 && o.reports[0] == fnReport(false, false) && o.reports[1] == kbd(0x00, {}));
}

// More keys than the array holds: ErrorRollOver, as the cover itself reports it.
static void testOverflow() {
    Keyboard k(typeCoverKeyboard, sizeof(typeCoverKeyboard));
    RemapTable t; RemapEntry e[] = {pair(0x0c, 0xcd, 7, 0x3a)}; assert(t.assign(e, 1));
    k.send(t, csmr(0xcd));
    Out o = k.send(t, kbd(0, {4, 5, 6, 7, 8, 9, 10, 11, 12, 13}));
    for (unsigned i = 2; i < 12; ++i) assert(o.reports[0][i] == kUsageErrorRollOver);
    o = k.send(t, kbd(0, {4}));
    assert(hasKey(o.reports[0], 4) && hasKey(o.reports[0], 0x3a));
    k.send(t, kbd(0, {}));
    o = k.send(t, csmr(0));
    assert(o.reports.size() == 2 && o.reports[1] == kbd(0, {}));
}

// The driver owns one table; each cover's keyboard keeps its own held keys.
// A set parked during a swap uses the current table when it returns, and a
// close (detach) leaves nothing latched.
static void testCoverSwap() {
    RemapTable table; RemapEntry e[] = {pair(7, 0x04, 7, 0x05)}; assert(table.assign(e, 1));
    Keyboard typeCover(typeCoverKeyboard, sizeof(typeCoverKeyboard));
    Keyboard flex(flexKeyboard, sizeof(flexKeyboard));
    Out o = typeCover.send(table, kbd(0, {0x04}));
    assert(hasKey(o.reports[0], 0x05));
    // Detach mid-press: SurfaceHIDDevice::releaseInput counts the held key
    // (#703 KeyboardReleasedKeys), neutralizes every report below the
    // remapper and resets it.
    assert(typeCover.remapper.heldCount() == 1);
    typeCover.remapper.reset();
    assert(typeCover.remapper.heldCount() == 0);
    // The Flex attaches; aced changes the table while the Type Cover is parked.
    o = flex.send(table, kbd(0, {0x04}));
    assert(hasKey(o.reports[0], 0x05));
    RemapEntry f[] = {pair(7, 0x04, 7, 0x06)}; assert(table.assign(f, 1));
    o = flex.send(table, kbd(0, {}));
    assert(o.reports[0] == kbd(0, {}));
    flex.remapper.reset();
    // The Type Cover comes back: its first press uses the new table, and no
    // release of the old mapping is sent for the press that was cut off.
    o = typeCover.send(table, kbd(0, {0x04}));
    assert(o.reports.size() == 1 && hasKey(o.reports[0], 0x06) && !hasKey(o.reports[0], 0x05));
    o = typeCover.send(table, kbd(0, {}));
    assert(o.reports.size() == 1 && o.reports[0] == kbd(0, {}));
}

static void testTypingQuiet() {
    const uint64_t ms = 1000000;
    assert(TypingQuiet::drop(1000 * ms + 100 * ms, 1000 * ms, 400 * ms, false));
    assert(!TypingQuiet::drop(1000 * ms + 400 * ms, 1000 * ms, 400 * ms, false));
    // A touch already down when typing starts keeps moving.
    assert(!TypingQuiet::drop(1000 * ms + 100 * ms, 1000 * ms, 400 * ms, true));
    assert(!TypingQuiet::drop(1000 * ms + 100 * ms, 1000 * ms, 0, false));
    assert(!TypingQuiet::drop(50 * ms, 0, 400 * ms, false));           // no key yet
    assert(TypingQuiet::validMS(0) && TypingQuiet::validMS(2000) && !TypingQuiet::validMS(2001));
}

// Run the wire remapper when IOHID rejects a report or the keyboard detaches
// mid-press. Only a delivered physical down/up pair can date recovered typing.
static void testCompletedWirePress() {
    Keyboard k(typeCoverKeyboard, sizeof(typeCoverKeyboard));
    RemapTable table;
    auto send = [&](const Bytes &packet, uint64_t queued, unsigned rejectReport = 0) {
        unsigned calls = 0;
        return k.remapper.processWire(k.layout, table, packet.data(), packet.size(),
            [&](const uint8_t *, size_t) { return ++calls != rejectReport; }, queued + 1000, queued);
    };
    const Bytes down = kbd(0, {4}), up = kbd(0, {}), modifier = kbd(1, {});
    auto press = send(down, 100);
    assert(press.typed && !press.completedPressNs);
    assert(!send(down, 110).typed);
    assert(send(up, 120).completedPressNs == 100);
    assert(!send(up, 130).completedPressNs);
    assert(!send(modifier, 140).typed && !send(up, 150).completedPressNs);

    assert(send(down, 200, 1).typed); // the existing typing quiet signal
    assert(!send(up, 210).completedPressNs);
    assert(send(down, 220).typed);
    assert(!send(up, 230, 1).completedPressNs);
    assert(!send(up, 240).completedPressNs);
    assert(send(down, 300).typed);
    k.remapper.reset(); // releaseInput clears the remapper before its neutral HID reports.
    assert(!send(up, 310).completedPressNs);

    RemapEntry entry = pair(kPageConsumer, 0xcd, kPageKeyboard, 0x3a);
    assert(table.assign(&entry, 1));
    assert(send(down, 400).typed);
    assert(send(csmr(0xcd), 410, 2).typed); // the remap's keyboard output was refused
    send(csmr(0), 420);
    assert(!send(up, 430).completedPressNs);
    assert(send(down, 500).typed && send(up, 510).completedPressNs == 500);
}

static KeyMapping mapping(const RemapTable *t, bool swap, bool standard) {
    KeyMapping m; m.table = t; m.options.swapOptionCommand = swap; m.options.standardFunctionKeys = standard;
    return m;
}

// KeyModifierSwap: Option <-> Command on each side, nothing else, on both covers.
static void testOptionCommandSwap() {
    for (int cover = 0; cover < 2; ++cover) {
        Keyboard k(cover ? flexKeyboard : typeCoverKeyboard, cover ? sizeof(flexKeyboard) : sizeof(typeCoverKeyboard));
        RemapTable empty;
        KeyMapping on = mapping(&empty, true, false), off = mapping(&empty, false, false);
        // Bit n of the modifier byte is usage E0+n.
        const uint8_t in[8] = {0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80};
        const uint8_t out[8] = {0x01, 0x02, 0x08, 0x04, 0x10, 0x20, 0x80, 0x40};
        for (unsigned b = 0; b < 8; ++b) {
            Out o = k.send(on, kbd(in[b], {}));
            assert(o.reports.size() == 1 && o.reports[0] == kbd(out[b], {}));
            o = k.send(on, kbd(0, {}));
            assert(o.reports.size() == 1 && o.reports[0] == kbd(0, {}));
            o = k.send(off, kbd(in[b], {}));
            assert(o.reports.size() == 1 && o.reports[0] == kbd(in[b], {}));
            k.send(off, kbd(0, {}));
        }
        // Chords: Alt+C copies (Command+C); Win+Tab is Option+Tab; both sides at once.
        Out o = k.send(on, kbd(0x04, {0x06}));
        assert(o.reports.size() == 1 && o.reports[0] == kbd(0x08, {0x06}));
        k.send(on, kbd(0, {}));
        o = k.send(on, kbd(0x08, {0x2b}));
        assert(o.reports[0] == kbd(0x04, {0x2b}));
        k.send(on, kbd(0, {}));
        o = k.send(on, kbd(0x0c | 0xc0 | 0x03, {0x04}));   // ctrl shift alt cmd ralt rcmd + a
        assert(o.reports.size() == 1 && o.reports[0] == kbd(0xcf, {0x04}));
        o = k.send(on, kbd(0x04 | 0x01, {0x04}));          // cmd, rcmd, ralt, shift up
        assert(o.reports[0] == kbd(0x09, {0x04}));
        o = k.send(on, kbd(0, {}));
        assert(o.reports[0] == kbd(0, {}) && k.remapper.heldCount() == 0);
    }
}

// A setting change while a modifier is held: the key releases what it
// pressed, the next press follows the new setting, nothing stays down.
static void testSwapChangeWhileHeld() {
    Keyboard k(typeCoverKeyboard, sizeof(typeCoverKeyboard));
    RemapTable empty;
    KeyMapping on = mapping(&empty, true, false), off = mapping(&empty, false, false);
    Out o = k.send(on, kbd(0x04, {}));                  // Alt down: Command
    assert(o.reports[0] == kbd(0x08, {}));
    o = k.send(off, kbd(0x04, {0x06}));                 // swap off, Alt still held, C
    assert(o.reports.size() == 1 && o.reports[0] == kbd(0x08, {0x06}));
    o = k.send(off, kbd(0x04, {}));
    assert(o.reports[0] == kbd(0x08, {}));
    o = k.send(off, kbd(0, {}));                        // released: Command up
    assert(o.reports.size() == 1 && o.reports[0] == kbd(0, {}) && k.remapper.heldCount() == 0);
    o = k.send(off, kbd(0x04, {}));                     // next press: Option
    assert(o.reports[0] == kbd(0x04, {}));
    // On while Alt (Option) is held, then Win pressed: Win becomes Option too;
    // releasing either keeps Option while the other is held, then all up.
    o = k.send(on, kbd(0x0c, {}));
    assert(o.reports[0] == kbd(0x04, {}));
    o = k.send(on, kbd(0x08, {}));                      // Alt up, Win held
    assert(o.reports[0] == kbd(0x04, {}));
    o = k.send(on, kbd(0, {}));
    assert(o.reports[0] == kbd(0, {}) && k.remapper.heldCount() == 0);
    // Right side, turned off while held.
    o = k.send(on, kbd(0x80, {}));
    assert(o.reports[0] == kbd(0x40, {}));
    o = k.send(off, kbd(0, {}));
    assert(o.reports[0] == kbd(0, {}) && k.remapper.heldCount() == 0);
}

// The owner's KeyRemap entry for a key wins over the built-in rewrites; keys
// it does not name still get them.
static void testRemapOverBuiltIn() {
    Keyboard k(typeCoverKeyboard, sizeof(typeCoverKeyboard));
    RemapTable t; RemapEntry e[] = {pair(7, 0xe2, 7, 0xe0), pair(0x0c, 0x6f, 7, 0x3c)}; assert(t.assign(e, 2));
    KeyMapping m = mapping(&t, true, true);
    Out o = k.send(m, kbd(0x04, {}));                   // Alt -> Control (KeyRemap)
    assert(o.reports[0] == kbd(0x01, {}));
    o = k.send(m, kbd(0x0c, {}));                       // Win -> Option (swap)
    assert(o.reports[0] == kbd(0x05, {}));
    k.send(m, kbd(0, {}));
    o = k.send(m, csmr(0x6f));                          // brightness up -> F3 (KeyRemap), not F2
    assert(o.reports.size() == 2 && o.reports[0] == csmr(0) && o.reports[1] == kbd(0, {0x3c}));
    k.send(m, csmr(0));
    KeyMapping none = mapping(nullptr, false, false);
    o = k.send(none, kbd(0x04, {}));
    assert(o.reports.size() == 1 && o.reports[0] == kbd(0x04, {}));
    k.send(none, kbd(0, {}));
}

// KeyFunctionRow standard: each listed key's action becomes its F-key and its
// F-key becomes the action; special passes both; other keys are untouched.
static void testFunctionRow() {
    for (int cover = 0; cover < 2; ++cover) {
        Keyboard k(cover ? flexKeyboard : typeCoverKeyboard, cover ? sizeof(flexKeyboard) : sizeof(typeCoverKeyboard));
        RemapTable empty;
        KeyMapping standard = mapping(&empty, false, true), special = mapping(&empty, false, false);
        assert(kFunctionRowKeys == 8);
        for (unsigned i = 0; i < kFunctionRowKeys; ++i) {
            uint8_t f = uint8_t(kFunctionRow[i].fkey.usage);
            uint16_t a = kFunctionRow[i].action.usage;
            assert(kFunctionRow[i].fkey.page == kPageKeyboard && f == 0x3a + i && kFunctionRow[i].action.page == kPageConsumer);
            assert(k.layout.encodes(kFunctionRow[i].fkey) && k.layout.encodes(kFunctionRow[i].action));
            // Without Fn the firmware sends the action: standard turns it into the F-key.
            Out o = k.send(standard, csmr(a));
            assert(o.reports.size() == 2 && o.reports[0] == csmr(0) && o.reports[1] == kbd(0, {f}));
            o = k.send(standard, csmr(0));
            assert(o.reports.size() == 2 && o.reports[0] == csmr(0) && o.reports[1] == kbd(0, {}));
            // With Fn the firmware sends the F-key: standard turns it into the action.
            o = k.send(standard, kbd(0, {f}));
            assert(o.reports.size() == 2 && o.reports[0] == kbd(0, {}) && o.reports[1] == csmr(a));
            o = k.send(standard, kbd(0, {}));
            assert(o.reports.size() == 2 && o.reports[0] == kbd(0, {}) && o.reports[1] == csmr(0));
            // Special: what the firmware sent.
            o = k.send(special, csmr(a));
            assert(o.reports.size() == 1 && o.reports[0] == csmr(a));
            k.send(special, csmr(0));
            o = k.send(special, kbd(0, {f}));
            assert(o.reports.size() == 1 && o.reports[0] == kbd(0, {f}));
            k.send(special, kbd(0, {}));
        }
        // F9-F12 and keys outside the table pass in standard mode.
        for (uint8_t f = 0x42; f <= 0x45; ++f) {
            Out o = k.send(standard, kbd(0, {f}));
            assert(o.reports.size() == 1 && o.reports[0] == kbd(0, {f}));
            k.send(standard, kbd(0, {}));
        }
        Out o = k.send(standard, csmr(0x0b7));              // stop: not a listed action
        assert(o.reports.size() == 1 && o.reports[0] == csmr(0x0b7));
        k.send(standard, csmr(0));
        // Shift+F5 with Fn held stays Shift with the action (volume up).
        o = k.send(standard, kbd(0x02, {0x3e}));
        assert(o.reports.size() == 2 && o.reports[0] == kbd(0x02, {}) && o.reports[1] == csmr(0x0e9));
        // Mode switched while the key is held: it releases what it pressed.
        o = k.send(special, kbd(0x02, {}));
        assert(o.reports.size() == 2 && o.reports[0] == kbd(0x02, {}) && o.reports[1] == csmr(0));
        k.send(special, kbd(0, {}));
        assert(k.remapper.heldCount() == 0);
        // Readouts: F-keys bit n is F(n+1); consumer usages in first-press order.
        assert((k.remapper.functionKeysSeen & 0xfffu) == 0xfffu);
        assert(k.remapper.consumerSeenCount == KeyRemapper::kConsumerSeen && k.remapper.consumerSeen[0] == 0x070);
    }
}

// The Copilot key: Left Shift (bit 1) + Left GUI (bit 3) + F23, or consumer 0x1CB.
static const uint8_t kChordMods = 0x0a;
static const uint64_t kMs = 1000000ull;
static KeyMapping copilotTo(const RemapTable *t, const char *target) {
    KeyMapping m; m.table = t; int i = copilotTargetIndex(target); assert(i >= 0);
    m.options.copilotTarget = uint8_t(i); return m;
}
static bool one(const Out &o, const Bytes &r) { return o.reports.size() == 1 && o.reports[0] == r; }

static void testCopilotTargets() {
    assert(copilotTargetIndex("as-sent") == 0 && copilotTargetIndex("bogus") < 0 && copilotTargetIndex(nullptr) < 0);
    struct { const char *name; uint8_t mods; uint8_t key; bool typed; } rows[] = {
        {"right-command", 0x80, 0, false}, {"right-option", 0x40, 0, false}, {"right-control", 0x10, 0, false},
        {"context-menu", 0, 0x65, true}, {"f13", 0, 0x68, true}, {"f16", 0, 0x6b, true}, {"f19", 0, 0x6e, true},
        {"none", 0, 0, false},
    };
    for (int cover = 0; cover < 2; ++cover) {
        Keyboard k(cover ? flexKeyboard : typeCoverKeyboard, cover ? sizeof(flexKeyboard) : sizeof(typeCoverKeyboard));
        RemapTable empty;
        // As sent (the default): the chord passes untouched.
        KeyMapping asSent = copilotTo(&empty, "as-sent");
        assert(one(k.send(asSent, kbd(kChordMods, {0x72})), kbd(kChordMods, {0x72})));
        assert(one(k.send(asSent, kbd(0, {})), kbd(0, {})));
        assert(k.remapper.copilot.chordPresses == 1 && k.remapper.copilot.output == 0x70072);
        for (auto &row : rows) {
            KeyMapping m = copilotTo(&empty, row.name);
            bool typed = false;
            Out o = k.send(m, kbd(kChordMods, {0x72}), &typed);
            // Shift and GUI are absorbed; the target is a real modifier bit or a key in the array.
            assert(one(o, row.key ? kbd(row.mods, {row.key}) : kbd(row.mods, {})) && typed == row.typed);
            KeyUsage to = kCopilotTargets[copilotTargetIndex(row.name)].to;
            assert(k.remapper.copilot.output == ((uint32_t(to.page) << 16) | to.usage));
            assert(one(k.send(m, kbd(0, {})), kbd(0, {})) && k.remapper.heldCount() == 0);
        }
        assert(k.remapper.copilot.chordPresses == 1 + sizeof(rows) / sizeof(rows[0]));
        assert(!k.remapper.copilot.stagedPresses && !k.remapper.copilot.f23Presses && !k.remapper.copilot.consumerPresses);
    }
}

static void testCopilotUserModifiers() {
    Keyboard k(typeCoverKeyboard, sizeof(typeCoverKeyboard));
    RemapTable empty;
    KeyMapping m = copilotTo(&empty, "right-option");
    // Shift held by the user: it stays, the chord's GUI is absorbed.
    assert(one(k.send(m, kbd(0x02, {}), nullptr, 0), kbd(0x02, {})));
    assert(one(k.send(m, kbd(kChordMods, {0x72}), nullptr, 500 * kMs), kbd(0x42, {})));
    assert(one(k.send(m, kbd(0x02, {}), nullptr, 600 * kMs), kbd(0x02, {})));
    assert(one(k.send(m, kbd(0, {}), nullptr, 700 * kMs), kbd(0, {})));
    // GUI (Command) held by the user: Command + target, the chord's Shift is absorbed.
    assert(one(k.send(m, kbd(0x08, {}), nullptr, 1000 * kMs), kbd(0x08, {})));
    assert(one(k.send(m, kbd(kChordMods, {0x72}), nullptr, 1500 * kMs), kbd(0x48, {})));
    // C while both are held: Command + Option + C.
    assert(one(k.send(m, kbd(kChordMods, {0x72, 0x06}), nullptr, 1510 * kMs), kbd(0x48, {0x06})));
    assert(one(k.send(m, kbd(0x08, {}), nullptr, 1600 * kMs), kbd(0x08, {})));
    assert(one(k.send(m, kbd(0, {}), nullptr, 1700 * kMs), kbd(0, {})));
    assert(k.remapper.copilot.chordPresses == 2 && k.remapper.copilot.stagedPresses == 0);
    // Shift pressed after the Copilot key is the user's.
    k.send(m, kbd(kChordMods, {0x72}), nullptr, 2000 * kMs);
    assert(one(k.send(m, kbd(kChordMods | 0x20, {0x72, 0x05}), nullptr, 2100 * kMs), kbd(0x60, {0x05})));
    k.send(m, kbd(0, {}), nullptr, 2200 * kMs);
    assert(k.remapper.heldCount() == 0);
}

static void testCopilotReleaseOrder() {
    Keyboard k(typeCoverKeyboard, sizeof(typeCoverKeyboard));
    RemapTable empty;
    for (const char *target : {"right-command", "f13"}) {
        KeyMapping m = copilotTo(&empty, target);
        Bytes down = strcmp(target, "f13") ? kbd(0x80, {}) : kbd(0, {0x68});
        // F23 up first, then the modifiers: the target goes up with F23 and
        // the modifiers stay silent until they come up.
        assert(one(k.send(m, kbd(kChordMods, {0x72})), down));
        assert(one(k.send(m, kbd(kChordMods, {})), kbd(0, {})));
        assert(one(k.send(m, kbd(0x02, {})), kbd(0, {})));
        assert(one(k.send(m, kbd(0, {})), kbd(0, {})));
        // The modifiers up first: the target stays down until F23 comes up.
        assert(one(k.send(m, kbd(kChordMods, {0x72})), down));
        assert(one(k.send(m, kbd(0, {0x72})), down));
        assert(one(k.send(m, kbd(0, {})), kbd(0, {})));
        // Everything in one report.
        assert(one(k.send(m, kbd(kChordMods, {0x72})), down));
        assert(one(k.send(m, kbd(0, {})), kbd(0, {})) && k.remapper.heldCount() == 0);
    }
}

static void testCopilotStaged() {
    Keyboard k(typeCoverKeyboard, sizeof(typeCoverKeyboard));
    RemapTable empty;
    KeyMapping m = copilotTo(&empty, "right-option");
    // Shift + GUI one report before F23: they went out, and F23's report
    // releases them as it presses the target.
    assert(one(k.send(m, kbd(kChordMods, {}), nullptr, 0), kbd(kChordMods, {})));
    assert(one(k.send(m, kbd(kChordMods, {0x72}), nullptr, 8 * kMs), kbd(0x40, {})));
    assert(one(k.send(m, kbd(0, {}), nullptr, 100 * kMs), kbd(0, {})));
    // Shift, then GUI, then F23.
    k.send(m, kbd(0x02, {}), nullptr, 1000 * kMs);
    k.send(m, kbd(kChordMods, {}), nullptr, 1005 * kMs);
    assert(one(k.send(m, kbd(kChordMods, {0x72}), nullptr, 1010 * kMs), kbd(0x40, {})));
    k.send(m, kbd(0, {}), nullptr, 1100 * kMs);
    assert(k.remapper.copilot.stagedPresses == 2 && k.remapper.copilot.chordPresses == 0);
    // Outside the window both are the user's.
    k.send(m, kbd(kChordMods, {}), nullptr, 2000 * kMs);
    assert(one(k.send(m, kbd(kChordMods, {0x72}), nullptr, 2100 * kMs), kbd(kChordMods | 0x40, {})));
    k.send(m, kbd(0, {}), nullptr, 2200 * kMs);
    // Another key between the modifiers and F23 ends the prefix.
    k.send(m, kbd(kChordMods, {}), nullptr, 3000 * kMs);
    k.send(m, kbd(kChordMods, {0x04}), nullptr, 3002 * kMs);
    assert(one(k.send(m, kbd(kChordMods, {0x04, 0x72}), nullptr, 3004 * kMs), kbd(kChordMods | 0x40, {0x04})));
    k.send(m, kbd(0, {}), nullptr, 3100 * kMs);
    assert(k.remapper.copilot.chordPresses == 2 && k.remapper.copilot.stagedPresses == 2);
    // As sent, a staged chord passes untouched and is still counted.
    KeyMapping asSent = copilotTo(&empty, "as-sent");
    k.send(asSent, kbd(kChordMods, {}), nullptr, 4000 * kMs);
    assert(one(k.send(asSent, kbd(kChordMods, {0x72}), nullptr, 4008 * kMs), kbd(kChordMods, {0x72})));
    k.send(asSent, kbd(0, {}), nullptr, 4100 * kMs);
    assert(k.remapper.copilot.stagedPresses == 3);
}

static void testCopilotRollover() {
    Keyboard k(typeCoverKeyboard, sizeof(typeCoverKeyboard));
    RemapTable empty;
    KeyMapping m = copilotTo(&empty, "f13");
    // A held, then the Copilot key, then C: all three keys in the array.
    assert(one(k.send(m, kbd(0, {0x04})), kbd(0, {0x04})));
    assert(one(k.send(m, kbd(kChordMods, {0x04, 0x72})), kbd(0, {0x04, 0x68})));
    assert(one(k.send(m, kbd(kChordMods, {0x04, 0x72, 0x06})), kbd(0, {0x04, 0x68, 0x06})));
    assert(one(k.send(m, kbd(kChordMods, {0x72, 0x06})), kbd(0, {0x68, 0x06})));
    // ErrorRollOver leaves the held keys as they were.
    assert(one(k.send(m, kbd(kChordMods, {1, 1, 1, 1, 1, 1, 1, 1, 1, 1})), kbd(0, {1, 1, 1, 1, 1, 1, 1, 1, 1, 1})));
    assert(one(k.send(m, kbd(0, {})), kbd(0, {})) && k.remapper.heldCount() == 0);
}

static void testCopilotSettingWhileHeld() {
    Keyboard k(typeCoverKeyboard, sizeof(typeCoverKeyboard));
    RemapTable empty;
    KeyMapping option = copilotTo(&empty, "right-option"), f13 = copilotTo(&empty, "f13"), asSent = copilotTo(&empty, "as-sent");
    // Changed while held: the press keeps what it went down with.
    assert(one(k.send(option, kbd(kChordMods, {0x72})), kbd(0x40, {})));
    assert(one(k.send(f13, kbd(kChordMods, {0x72, 0x06})), kbd(0x40, {0x06})));
    assert(one(k.send(f13, kbd(0, {})), kbd(0, {})));
    assert(one(k.send(f13, kbd(kChordMods, {0x72})), kbd(0, {0x68})));
    assert(one(k.send(asSent, kbd(0, {})), kbd(0, {})));
    // Pressed as sent, then mapped: it is released as sent.
    assert(one(k.send(asSent, kbd(kChordMods, {0x72})), kbd(kChordMods, {0x72})));
    assert(one(k.send(option, kbd(0, {})), kbd(0, {})) && k.remapper.heldCount() == 0);
}

static void testCopilotOtherForms() {
    Keyboard k(typeCoverKeyboard, sizeof(typeCoverKeyboard));
    RemapTable empty;
    KeyMapping f13 = copilotTo(&empty, "f13"), command = copilotTo(&empty, "right-command");
    // Consumer 0x1CB: its report clears, the keyboard report carries the target.
    Out o = k.send(f13, csmr(0x1cb));
    assert(o.reports.size() == 2 && o.reports[0] == csmr(0) && o.reports[1] == kbd(0, {0x68}));
    o = k.send(f13, csmr(0));
    assert(o.reports.size() == 2 && o.reports[0] == csmr(0) && o.reports[1] == kbd(0, {}));
    // A user's Shift stays with the consumer form.
    k.send(command, kbd(0x02, {}));
    o = k.send(command, csmr(0x1cb));
    assert(o.reports.size() == 2 && o.reports[0] == csmr(0) && o.reports[1] == kbd(0x82, {}));
    k.send(command, csmr(0));
    k.send(command, kbd(0, {}));
    // F23 alone.
    assert(one(k.send(command, kbd(0, {0x72})), kbd(0x80, {})));
    assert(one(k.send(command, kbd(0, {})), kbd(0, {})));
    assert(k.remapper.copilot.consumerPresses == 2 && k.remapper.copilot.f23Presses == 1 && !k.remapper.copilot.chordPresses);
    // A KeyRemap entry for the Copilot key (0x0C 0x1CB) wins over the option.
    RemapTable t;
    RemapEntry e[] = {pair(0x0c, 0x1cb, 7, 0x69)};
    assert(t.assign(e, 1));
    KeyMapping table = copilotTo(&t, "right-option");
    assert(one(k.send(table, kbd(kChordMods, {0x72})), kbd(0, {0x69})));
    assert(one(k.send(table, kbd(0, {})), kbd(0, {})));
    // ... and maps the key on its own, with the option as sent.
    KeyMapping tableOnly = copilotTo(&t, "as-sent");
    assert(one(k.send(tableOnly, kbd(kChordMods, {0x72})), kbd(0, {0x69})));
    assert(one(k.send(tableOnly, kbd(0, {})), kbd(0, {})));
}

// #883 "action": the key sends nothing, counts one action per press, and a
// KeyRemap entry for it still wins.
static void testCopilotAction() {
    assert(copilotTargetIndex("action") == kCopilotTargetAction && copilotTargetIndex("fn") == kCopilotTargetFn);
    for (int cover = 0; cover < 2; ++cover) {
        Keyboard k(cover ? flexKeyboard : typeCoverKeyboard, cover ? sizeof(flexKeyboard) : sizeof(typeCoverKeyboard));
        RemapTable empty;
        KeyMapping action = copilotTo(&empty, "action");
        bool typed = true;
        assert(one(k.send(action, kbd(kChordMods, {0x72}), &typed), kbd(0, {})) && !typed);
        assert(k.remapper.copilot.actionPresses == 1 && k.remapper.copilot.output == 0);
        assert(k.remapper.copilot.takeActions() == 1 && k.remapper.copilot.takeActions() == 0);
        // Held across reports: one action; the release sends nothing either.
        assert(one(k.send(action, kbd(kChordMods, {0x72, 0x04})), kbd(0, {0x04})));
        assert(one(k.send(action, kbd(0, {})), kbd(0, {})) && k.remapper.copilot.actionPresses == 1);
        // The consumer form and F23 alone.
        Out o = k.send(action, csmr(0x1cb));
        assert(o.reports.size() == 1 && o.reports[0] == csmr(0));
        k.send(action, csmr(0));
        assert(one(k.send(action, kbd(0, {0x72})), kbd(0, {})));
        k.send(action, kbd(0, {}));
        assert(k.remapper.copilot.actionPresses == 3 && k.remapper.copilot.takeActions() == 2);
        // The table entry wins: its key, no action.
        RemapTable t;
        RemapEntry e[] = {pair(0x0c, 0x1cb, 7, 0x69)};
        assert(t.assign(e, 1));
        KeyMapping table = copilotTo(&t, "action");
        assert(one(k.send(table, kbd(kChordMods, {0x72})), kbd(0, {0x69})));
        k.send(table, kbd(0, {}));
        assert(k.remapper.copilot.actionPresses == 3 && k.remapper.copilot.takeActions() == 0);
        // Changed to "action" while held: the held key keeps its output and runs nothing.
        KeyMapping f13 = copilotTo(&empty, "f13");
        assert(one(k.send(f13, kbd(kChordMods, {0x72})), kbd(0, {0x68})));
        assert(one(k.send(action, kbd(kChordMods, {0x72})), kbd(0, {0x68})));
        assert(one(k.send(action, kbd(0, {})), kbd(0, {})) && k.remapper.copilot.takeActions() == 0);
    }
}

// #885 the served descriptor's Fn report, and "fn" through it.
static void testCopilotFn() {
    for (int cover = 0; cover < 2; ++cover) {
        const uint8_t *d = cover ? flexKeyboard : typeCoverKeyboard;
        const size_t n = cover ? sizeof(flexKeyboard) : sizeof(typeCoverKeyboard);
        std::vector<uint8_t> served(n + kAppleFnCollectionBytes);
        assert(appendAppleFnCollection(d, n, served.data(), served.size() - 1) == 0);
        size_t length = appendAppleFnCollection(d, n, served.data(), served.size());
        assert(length == n + kAppleFnCollectionBytes && !memcmp(served.data(), d, n));
        KeyReportLayout own, with;
        assert(own.parse(d, n) && with.parse(served.data(), length));
        // The cover's own fields are where they were; Fn is bit 0 of report 0xF0, two bytes.
        assert(with.keys.byte == own.keys.byte && with.modifiers.bit == own.modifiers.bit && with.consumer.byte == own.consumer.byte);
        assert(with.fn.present == own.fn.present && with.fn.bit == own.fn.bit && !own.appleFn.present);
        assert(with.appleFn.present && with.appleFn.id == 0xf0 && with.appleFn.bit == 8 && with.bytes[0xf0] == 2);
        assert(with.encodes(kAppleFn) && !own.encodes(kAppleFn));
        // In place, as the device builds it.
        std::vector<uint8_t> inPlace(d, d + n); inPlace.resize(n + kAppleFnCollectionBytes);
        assert(appendAppleFnCollection(inPlace.data(), n, inPlace.data(), inPlace.size()) == length && inPlace == served);
        // A descriptor that already names 0xF0 gets 0xF1.
        std::vector<uint8_t> twice(length + kAppleFnCollectionBytes);
        assert(appendAppleFnCollection(served.data(), length, twice.data(), twice.size()) == length + kAppleFnCollectionBytes);
        assert(twice[length + 7] == 0xf1);

        RemapTable empty;
        KeyMapping fn = copilotTo(&empty, "fn");
        // Without the report the key passes as sent.
        Keyboard plain(d, n);
        assert(one(plain.send(fn, kbd(kChordMods, {0x72})), kbd(kChordMods, {0x72})));
        Keyboard k(served.data(), length);
        Out o = k.send(fn, kbd(kChordMods, {0x72}));
        const Bytes fnDown {0xf0, 1}, fnUp {0xf0, 0};
        // Shift and GUI absorbed, then the Fn report; nothing typed.
        assert(o.reports.size() == 2 && o.reports[0] == kbd(0, {}) && o.reports[1] == fnDown);
        assert(k.remapper.copilot.output == 0xff0003 && k.remapper.copilot.actionPresses == 0);
        // An arrow with Fn held: the arrow goes out, the Fn report is unchanged and not resent.
        assert(one(k.send(fn, kbd(kChordMods, {0x72, 0x50})), kbd(0, {0x50})));
        assert(one(k.send(fn, kbd(kChordMods, {0x72})), kbd(0, {})));
        o = k.send(fn, kbd(0, {}));
        assert(o.reports.size() == 2 && o.reports[0] == kbd(0, {}) && o.reports[1] == fnUp && k.remapper.heldCount() == 0);
        // Other targets never send the Fn report.
        KeyMapping option = copilotTo(&empty, "right-option");
        assert(one(k.send(option, kbd(kChordMods, {0x72})), kbd(0x40, {})));
        assert(one(k.send(option, kbd(0, {})), kbd(0, {})));
        // The consumer form: its report clears, then the Fn report.
        o = k.send(fn, csmr(0x1cb));
        assert(o.reports.size() == 2 && o.reports[0] == csmr(0) && o.reports[1] == fnDown);
        o = k.send(fn, csmr(0));
        assert(o.reports.size() == 2 && o.reports[0] == csmr(0) && o.reports[1] == fnUp);
    }
    // An unnumbered descriptor gets no report.
    const uint8_t unnumbered[] = {0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
                                  0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0xc0};
    uint8_t out[sizeof(unnumbered) + kAppleFnCollectionBytes];
    assert(appendAppleFnCollection(unnumbered, sizeof(unnumbered), out, sizeof(out)) == 0);
}

int main() {
    testLayouts();
    testTable();
    testPassThrough();
    testKeyAndModifierSwap();
    testRolloverAcrossTableChange();
    testCrossPage();
    testFn();
    testOverflow();
    testCoverSwap();
    testTypingQuiet();
    testCompletedWirePress();
    testOptionCommandSwap();
    testSwapChangeWhileHeld();
    testRemapOverBuiltIn();
    testFunctionRow();
    testCopilotTargets();
    testCopilotUserModifiers();
    testCopilotReleaseOrder();
    testCopilotStaged();
    testCopilotRollover();
    testCopilotSettingWhileHeld();
    testCopilotOtherForms();
    testCopilotAction();
    testCopilotFn();
    puts("PASS: cover keyboard layouts from both descriptors, table validation, pass-through, key/modifier swap, "
         "press-latched rollover, cross-page and Fn remaps, overflow, cover swap, typing quiet window, Option/Command swap, function row, "
         "Copilot key (targets, user modifiers, release order, staged chord, rollover, setting while held, consumer/F23/table forms, "
         "action target, Fn report)");
}
