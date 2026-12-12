#ifndef TYPECOVER_KEY_REMAP_HPP
#define TYPECOVER_KEY_REMAP_HPP
#include <stddef.h>
#include <stdint.h>
#include <string.h>
namespace TypeCover {
// #652: key remapping in the cover keyboard's report path. The keyboard is
// driven by macOS's AppleUserHIDEventDriver, so the rewrite happens on the raw
// input reports before IOHIDDevice::handleReport.
//
// Both covers' keyboards (Type Cover 045e:09ae, Flex 045e:0c8b) declare the
// same fields in their HID report descriptors.
//  - report 1: modifier bitmap E0..E7, then a 10-byte keyboard array 0..0x91;
//  - report 3: one 16-bit consumer usage 0..0x3ff;
//  - report 0x5b, System Control: Generic Desktop 0x97 System Function Shift
//    (the Fn key), 0x98 Fn Shift Lock and 0x99 its indicator, one input bit each.
// Fn and Fn lock are inputs only; neither descriptor has an output or feature
// usage for them, so the host can read Fn lock but not set it.

struct KeyUsage {
    uint16_t page {0}, usage {0};
};
static inline bool operator==(const KeyUsage &a, const KeyUsage &b) { return a.page == b.page && a.usage == b.usage; }
static inline bool operator!=(const KeyUsage &a, const KeyUsage &b) { return !(a == b); }

enum : uint16_t { kPageGenericDesktop = 0x01, kPageKeyboard = 0x07, kPageConsumer = 0x0c, kPageAppleVendorTopCase = 0xff };
enum : uint16_t { kUsageFunctionShift = 0x97, kUsageFunctionShiftLock = 0x98, kUsageLeftControl = 0xe0,
                  kUsageRightGUI = 0xe7, kUsageErrorRollOver = 0x01 };

static inline bool isModifier(KeyUsage u) {
    return u.page == kPageKeyboard && u.usage >= kUsageLeftControl && u.usage <= kUsageRightGUI;
}
static inline bool isKeyboardKey(KeyUsage u) { return u.page == kPageKeyboard && u.usage >= 0x04 && u.usage <= 0xdd; }
static inline bool isConsumer(KeyUsage u) { return u.page == kPageConsumer && u.usage >= 0x01 && u.usage <= 0x0fff; }
static inline bool isFn(KeyUsage u) { return u.page == kPageGenericDesktop && u.usage == kUsageFunctionShift; }
// #885: Fn (Globe) as macOS reads it, the Apple vendor top-case usage
// kHIDUsage_AV_TopCase_KeyboardFn (page 0x00FF, usage 0x03). IOHIDEventDriver
// keeps that element, and IOHIDEventService counts NX_SECONDARYFNMASK for it,
// only while AppleVendorSupported is set on the service or a provider
// (refs/iohidfamily IOHIDEventDriver.cpp parseKeyboardElement,
// IOHIDEventService.cpp). Neither cover declares it, so the wired keyboard's
// served descriptor gets one more report that carries it
// (appendAppleFnCollection) and the Bluetooth driver dispatches it itself.
static const KeyUsage kAppleFn {kPageAppleVendorTopCase, 0x03};
static inline bool isAppleFn(KeyUsage u) { return u == kAppleFn; }

struct RemapEntry { KeyUsage from, to; };

// The table aced writes through SurfaceHIDDriver's KeyRemap key.
struct RemapTable {
    static const unsigned kMaxEntries = 32;
    RemapEntry entries[kMaxEntries] {};
    unsigned count {0};

    static bool validSource(KeyUsage u) { return isKeyboardKey(u) || isModifier(u) || isConsumer(u) || isFn(u); }
    // The host cannot produce Fn: macOS reads Fn (Globe) only as the Apple
    // vendor top-case usage, which neither descriptor declares.
    static bool validTarget(KeyUsage u) { return isKeyboardKey(u) || isModifier(u) || isConsumer(u); }
    // All or nothing: every pair valid, no key onto itself, no key a source
    // twice. Swaps (a->b with b->a) are allowed.
    bool assign(const RemapEntry *list, unsigned n) {
        if (n > kMaxEntries || (n && !list)) return false;
        for (unsigned i = 0; i < n; ++i) {
            if (!validSource(list[i].from) || !validTarget(list[i].to) || list[i].from == list[i].to) return false;
            for (unsigned j = 0; j < i; ++j) if (list[j].from == list[i].from) return false;
        }
        for (unsigned i = 0; i < n; ++i) entries[i] = list[i];
        count = n;
        return true;
    }
    bool find(KeyUsage u, KeyUsage &to) const {
        for (unsigned i = 0; i < count; ++i) if (entries[i].from == u) { to = entries[i].to; return true; }
        return false;
    }
    KeyUsage lookup(KeyUsage u) const {
        KeyUsage to = u;
        find(u, to);
        return to;
    }
};

// Built-in rewrites set from Ace beside the KeyRemap table.
//  - KeyModifierSwap: the covers have a Windows layout (Ctrl, Fn, Windows,
//    Alt left of the space bar), so Windows arrives as Command (Left GUI E3)
//    and Alt as Option (Left Alt E2), each in the other's place on a Mac
//    keyboard. On: Left Option <-> Left Command and Right Option <-> Right
//    Command (E6 <-> E7).
//  - KeyFunctionRow: the cover firmware owns Fn and Fn lock; the host sees
//    only the usage the firmware chose for a top-row key (report 0x5B never
//    arrived on a physical Fn press). "standard" exchanges each top-row key's two usages
//    below, so the row sends what the firmware sends with Fn and the other way
//    round; "special" (the default) passes the firmware's choice. The cover's
//    own Fn lock still flips the row in either mode.
struct KeyOptions {
    bool swapOptionCommand {false};
    bool standardFunctionKeys {false};
    // KeyCopilotTarget: an index into kCopilotTargets, 0 "as-sent".
    uint8_t copilotTarget {0};
};
// The kernel message a press of the Copilot key sends with the "action"
// target (#883): iokit_vendor_specific_msg(kCopilotActionMessageCode) from
// SurfaceHIDDriver and FlexKeyboardHIDEventDriver to their interest clients,
// the press count as its argument. The touch agent (userspace/BigSurfTouch
// BindingPolicy.swift copilotKeyMessage) performs Ace's chosen action.
static const int kCopilotActionMessageCode = 0x587;
enum : uint16_t { kUsageLeftShift = 0xe1, kUsageLeftAlt = 0xe2, kUsageLeftGUI = 0xe3, kUsageRightControl = 0xe4,
                  kUsageRightAlt = 0xe6, kUsageApplication = 0x65, kUsageF13 = 0x68, kUsageF23 = 0x72,
                  kUsageAssistant = 0x1cb };

// #879: the Copilot key, right of the right Alt key. Windows keyboards send it as
// the chord Left Shift + Left GUI + F23 (0x72); a firmware may instead send
// the consumer usage AL Context-aware Desktop Assistant (0x0C 0x1CB, Linux
// KEY_ASSISTANT, hid-input.c). Both covers' descriptors carry either form
// (keyboard array to 0x91, consumer to 0x3ff) and declare no dedicated or
// vendor key usage, and no capture records which one the covers send. The
// remappers treat both as one logical key, kCopilotKey: a KeyRemap entry with
// it as the source wins, then the KeyCopilotTarget option. When the key is
// mapped, the chord's Shift and GUI pressed in the F23 report (or in the
// reports just before it, within kChordWindowNs and with nothing else
// changing) are absorbed: they send nothing until they come up. A Shift or
// GUI held before that is the user's and passes. Unmapped ("as-sent"), every
// usage passes as the cover sent it. CopilotKeyState counts which form came.
static const KeyUsage kCopilotKey {kPageConsumer, kUsageAssistant};
static const KeyUsage kNoKey {0, 0};
static inline bool isCopilotSource(KeyUsage u) {
    return u == kCopilotKey || (u.page == kPageKeyboard && u.usage == kUsageF23);
}
static inline uint8_t chordBit(KeyUsage u) {
    if (u.page != kPageKeyboard) return 0;
    return u.usage == kUsageLeftShift ? 1 : u.usage == kUsageLeftGUI ? 2 : 0;
}
struct CopilotTarget { const char *name; KeyUsage to; };
// Index 0 is "as-sent" (nothing mapped); "none" sends nothing. "action" (#883)
// sends nothing either and asks the touch agent to perform Ace's action
// (kCopilotActionMessageCode); "fn" (#885) is Fn (Globe), kAppleFn, where the
// keyboard can carry it (KeyReportLayout::encodes), else the key passes as sent.
static const CopilotTarget kCopilotTargets[] = {
    {"as-sent", {0, 0}},
    {"none", {0, 0}},
    {"right-command", {kPageKeyboard, kUsageRightGUI}},
    {"right-option", {kPageKeyboard, kUsageRightAlt}},
    {"right-control", {kPageKeyboard, kUsageRightControl}},
    {"context-menu", {kPageKeyboard, kUsageApplication}},
    {"f13", {kPageKeyboard, kUsageF13}}, {"f14", {kPageKeyboard, kUsageF13 + 1}},
    {"f15", {kPageKeyboard, kUsageF13 + 2}}, {"f16", {kPageKeyboard, kUsageF13 + 3}},
    {"f17", {kPageKeyboard, kUsageF13 + 4}}, {"f18", {kPageKeyboard, kUsageF13 + 5}},
    {"f19", {kPageKeyboard, kUsageF13 + 6}},
    {"action", {0, 0}}, {"fn", kAppleFn},
};
enum : uint8_t { kCopilotTargetAction = 13, kCopilotTargetFn = 14 };
static const unsigned kCopilotTargetCount = sizeof(kCopilotTargets) / sizeof(kCopilotTargets[0]);
// The index of a KeyCopilotTarget name, or -1.
static inline int copilotTargetIndex(const char *name) {
    if (!name) return -1;
    for (unsigned i = 0; i < kCopilotTargetCount; ++i) {
        const char *a = kCopilotTargets[i].name, *b = name;
        while (*a && *a == *b) { ++a; ++b; }
        if (!*a && !*b) return int(i);
    }
    return -1;
}

// Which form of the Copilot key arrived, per press (readouts
// KeyboardCopilotChordPresses: Shift+GUI+F23 in one report or with a user's
// modifier held; ...StagedPresses: a chord modifier came in an earlier report
// inside the window; ...F23Presses: F23 without both modifiers;
// ...ConsumerPresses: 0x0C 0x1CB; KeyboardCopilotOutput: page << 16 | usage of
// what the last press sent, 0 for nothing), and the chord-modifier prefix.
struct CopilotKeyState {
    static const uint64_t kChordWindowNs = 40000000ull;
    uint32_t chordPresses {0}, stagedPresses {0}, f23Presses {0}, consumerPresses {0}, output {0};
    // #883 presses under the "action" target (KeyboardCopilotActionPresses),
    // and those whose message the driver has not sent yet (takeActions).
    uint32_t actionPresses {0}, actionsPending {0};
    void noteAction() { ++actionPresses; ++actionsPending; }
    uint32_t takeActions() { uint32_t n = actionsPending; actionsPending = 0; return n; }
    uint8_t prefixMask {0};
    uint64_t prefixStartNs {0};

    bool prefixValid(uint64_t nowNs) const { return prefixMask && nowNs - prefixStartNs <= kChordWindowNs; }
    void notePress(KeyUsage source, bool bothModifiers, bool staged, KeyUsage out) {
        if (source == kCopilotKey) ++consumerPresses;
        else if (!bothModifiers) ++f23Presses;
        else if (staged) ++stagedPresses;
        else ++chordPresses;
        output = (uint32_t(out.page) << 16) | out.usage;
    }
    // After each report: a report that only presses Shift and GUI extends the
    // prefix; any other change, or the Copilot press itself, ends it.
    void noteReport(uint8_t newChord, bool otherChange, bool copilotPressed, uint64_t nowNs) {
        if (copilotPressed || otherChange) { prefixMask = 0; return; }
        if (!newChord) return;
        if (!prefixMask) prefixStartNs = nowNs;
        prefixMask = uint8_t(prefixMask | newChord);
    }
};

// One top-row key: its F-key and the printed action the firmware sends for it
// in the other layer. The covers' descriptors allow every entry (keyboard
// array up to 0x91, consumer array up to 0x3ff); no capture records which
// usage each key sends (the driver publishes no payloads), so the actions are
// the covers' printed legends as assumed here, checked on the Surface with
// KeyboardTopRowConsumerUsages and KeyboardFunctionKeysSeen. A key whose
// action the firmware performs itself (keyboard backlight) sends nothing to
// translate and is not listed.
struct FunctionRowKey { KeyUsage fkey, action; };
static const FunctionRowKey kFunctionRow[] = {
    {{kPageKeyboard, 0x3a}, {kPageConsumer, 0x070}},  // F1  brightness down
    {{kPageKeyboard, 0x3b}, {kPageConsumer, 0x06f}},  // F2  brightness up
    {{kPageKeyboard, 0x3c}, {kPageConsumer, 0x0e2}},  // F3  mute
    {{kPageKeyboard, 0x3d}, {kPageConsumer, 0x0ea}},  // F4  volume down
    {{kPageKeyboard, 0x3e}, {kPageConsumer, 0x0e9}},  // F5  volume up
    {{kPageKeyboard, 0x3f}, {kPageConsumer, 0x0b6}},  // F6  previous track
    {{kPageKeyboard, 0x40}, {kPageConsumer, 0x0cd}},  // F7  play/pause
    {{kPageKeyboard, 0x41}, {kPageConsumer, 0x0b5}},  // F8  next track
};
static const unsigned kFunctionRowKeys = sizeof(kFunctionRow) / sizeof(kFunctionRow[0]);

static inline KeyUsage builtInRewrite(const KeyOptions &o, KeyUsage u) {
    if (o.swapOptionCommand && u.page == kPageKeyboard) {
        switch (u.usage) {
        case kUsageLeftAlt: return KeyUsage {kPageKeyboard, kUsageLeftGUI};
        case kUsageLeftGUI: return KeyUsage {kPageKeyboard, kUsageLeftAlt};
        case kUsageRightAlt: return KeyUsage {kPageKeyboard, kUsageRightGUI};
        case kUsageRightGUI: return KeyUsage {kPageKeyboard, kUsageRightAlt};
        default: break;
        }
    }
    if (o.standardFunctionKeys) {
        for (unsigned i = 0; i < kFunctionRowKeys; ++i) {
            if (u == kFunctionRow[i].fkey) return kFunctionRow[i].action;
            if (u == kFunctionRow[i].action) return kFunctionRow[i].fkey;
        }
    }
    return u;
}

// What the remapper reads for each press: the owner's KeyRemap entry for the
// key the cover sent when there is one, otherwise the built-in rewrites.
struct KeyMapping {
    const RemapTable *table {nullptr};
    KeyOptions options;
    KeyUsage lookup(KeyUsage u) const {
        KeyUsage to = u;
        if (table && table->find(u, to)) return to;
        return builtInRewrite(options, u);
    }
    // What the Copilot key sends when it is mapped (kNoKey for "none").
    bool copilot(KeyUsage &to) const {
        if (table && table->find(kCopilotKey, to)) return true;
        if (!options.copilotTarget || options.copilotTarget >= kCopilotTargetCount) return false;
        to = kCopilotTargets[options.copilotTarget].to;
        return true;
    }
    // The Copilot key runs Ace's action: the option is "action" and no
    // KeyRemap entry names the key.
    bool copilotAction() const {
        KeyUsage to;
        return options.copilotTarget == kCopilotTargetAction && !(table && table->find(kCopilotKey, to));
    }
};
static inline bool copilotMapping(const RemapTable &t, KeyUsage &to) { return t.find(kCopilotKey, to); }
static inline bool copilotMapping(const KeyMapping &m, KeyUsage &to) { return m.copilot(to); }
static inline bool copilotAction(const RemapTable &) { return false; }
static inline bool copilotAction(const KeyMapping &m) { return m.copilotAction(); }

// Where the remappable fields sit in one keyboard's input reports, from its
// report descriptor. Fields of another shape are left alone.
struct KeyReportLayout {
    static const unsigned kMaxReportBytes = 64;
    struct Array { bool present {false}; uint8_t id {0}; uint16_t byte {0}; uint8_t count {0}; uint16_t max {0}; };
    struct Bit { bool present {false}; uint8_t id {0}; uint16_t bit {0}; };
    bool numbered {false};
    Bit modifiers;       // eight bits E0..E7 from .bit
    Array keys;          // 8-bit keyboard array, value == usage
    Array consumer;      // 16-bit consumer array, value == usage
    Bit fn, fnLock;
    Bit appleFn;         // #885 kAppleFn, in the report appendAppleFnCollection adds
    // Set by a driver that dispatches key events itself (the Bluetooth
    // FlexKeyboardHIDEventDriver): it can send kAppleFn without a field.
    bool dispatchesEvents {false};
    uint16_t bytes[256] {};  // input report length per ID, the ID byte included

    bool parse(const uint8_t *d, size_t n) {
        *this = KeyReportLayout {};
        struct Globals { uint32_t page, lmin, size, count, id; } g {0, 0, 0, 0, 0}, stack[8];
        unsigned depth = 0;
        uint32_t bits[256] {};
        uint32_t usages[16]; unsigned nusages = 0; bool usageOverflow = false;
        uint32_t umin = 0, umax = 0; bool haveMin = false, haveMax = false;
        for (size_t i = 0; i < n;) {
            uint8_t prefix = d[i++];
            if (prefix == 0xfe) return false;
            unsigned len = prefix & 3; if (len == 3) len = 4;
            if (len > n - i) return false;
            uint32_t v = 0;
            for (unsigned k = 0; k < len; ++k) v |= uint32_t(d[i + k]) << (8 * k);
            i += len;
            unsigned type = (prefix >> 2) & 3, tag = prefix >> 4;
            if (type == 1) {
                switch (tag) {
                case 0: g.page = v; break;
                case 1: g.lmin = v; break;
                case 7: g.size = v; break;
                case 8: if (!v || v > 255) return false; g.id = v; numbered = true; break;
                case 9: g.count = v; break;
                case 10: if (depth == 8) return false; stack[depth++] = g; break;
                case 11: if (!depth) return false; g = stack[--depth]; break;
                default: break;
                }
            } else if (type == 2) {
                if (tag == 0) {
                    if (nusages == 16) usageOverflow = true;
                    else usages[nusages++] = len == 4 ? v : (0x80000000u | v);
                } else if (tag == 1) { umin = v; haveMin = true; }
                else if (tag == 2) { umax = v; haveMax = true; }
            } else if (type == 0) {
                if (tag == 8) {
                    if (g.size > 32 || g.count > 4096) return false;
                    uint32_t at = bits[g.id];
                    uint32_t width = g.size * g.count;
                    if (at + width > (1u << 20)) return false;
                    bool constant = v & 1, variable = v & 2;
                    uint32_t fieldPage = g.page & 0xffff;
                    if (!constant && variable && fieldPage == kPageKeyboard && g.size == 1 && g.count == 8 &&
                        haveMin && haveMax && umin == kUsageLeftControl && umax == kUsageRightGUI && !modifiers.present)
                        modifiers = Bit {true, uint8_t(g.id), uint16_t(at)};
                    else if (!constant && !variable && fieldPage == kPageKeyboard && g.size == 8 && g.count && g.count <= 32 &&
                             haveMin && umin == 0 && g.lmin == 0 && !keys.present)
                        keys = Array {true, uint8_t(g.id), uint16_t(at / 8), uint8_t(g.count), uint16_t(haveMax ? umax : 0xff)};
                    else if (!constant && !variable && fieldPage == kPageConsumer && g.size == 16 && g.count && g.count <= 8 &&
                             haveMin && umin == 0 && g.lmin == 0 && !consumer.present)
                        consumer = Array {true, uint8_t(g.id), uint16_t(at / 8), uint8_t(g.count), uint16_t(haveMax ? umax : 0xffff)};
                    else if (!constant && variable && g.size == 1 && !usageOverflow) {
                        for (unsigned k = 0; k < nusages && k < g.count; ++k) {
                            uint32_t full = usages[k] & 0x80000000u ? ((g.page & 0xffff) << 16) | (usages[k] & 0xffff) : usages[k];
                            if (full == ((uint32_t(kPageGenericDesktop) << 16) | kUsageFunctionShift) && !fn.present)
                                fn = Bit {true, uint8_t(g.id), uint16_t(at + k)};
                            if (full == ((uint32_t(kPageGenericDesktop) << 16) | kUsageFunctionShiftLock) && !fnLock.present)
                                fnLock = Bit {true, uint8_t(g.id), uint16_t(at + k)};
                            if (full == ((uint32_t(kAppleFn.page) << 16) | kAppleFn.usage) && !appleFn.present)
                                appleFn = Bit {true, uint8_t(g.id), uint16_t(at + k)};
                        }
                    }
                    bits[g.id] = at + width;
                }
                if (tag == 8 || tag == 9 || tag == 10 || tag == 11) {
                    nusages = 0; usageOverflow = false; haveMin = haveMax = false; umin = umax = 0;
                }
            }
        }
        for (unsigned id = 0; id < 256; ++id) {
            if (!bits[id]) continue;
            uint32_t total = (bits[id] + 7) / 8 + (numbered ? 1 : 0);
            bytes[id] = total > kMaxReportBytes ? 0 : uint16_t(total);
        }
        unsigned base = numbered ? 1 : 0;
        // Bit offsets become byte offsets with the ID byte; a field in an
        // over-long report, or a bitmap not byte-aligned, is not remapped.
        if (modifiers.present && (!bytes[modifiers.id] || modifiers.bit % 8)) modifiers.present = false;
        if (modifiers.present) modifiers.bit = uint16_t(modifiers.bit + base * 8);
        if (keys.present && !bytes[keys.id]) keys.present = false;
        if (keys.present) keys.byte = uint16_t(keys.byte + base);
        if (consumer.present && !bytes[consumer.id]) consumer.present = false;
        if (consumer.present) consumer.byte = uint16_t(consumer.byte + base);
        if (fn.present && !bytes[fn.id]) fn.present = false;
        if (fn.present) fn.bit = uint16_t(fn.bit + base * 8);
        if (fnLock.present && !bytes[fnLock.id]) fnLock.present = false;
        if (fnLock.present) fnLock.bit = uint16_t(fnLock.bit + base * 8);
        if (appleFn.present && !bytes[appleFn.id]) appleFn.present = false;
        if (appleFn.present) appleFn.bit = uint16_t(appleFn.bit + base * 8);
        // The keyboard array and its modifiers must share one report.
        if (keys.present && modifiers.present && keys.id != modifiers.id) modifiers.present = false;
        return true;
    }
    // A usage this keyboard's reports can carry as an output.
    bool encodes(KeyUsage u) const {
        if (isModifier(u)) return modifiers.present;
        if (isKeyboardKey(u)) return keys.present && u.usage <= keys.max;
        if (isConsumer(u)) return consumer.present && u.usage <= consumer.max;
        if (isAppleFn(u)) return appleFn.present || dispatchesEvents;
        return false;
    }
};

// Per keyboard device: the keys held now and what each one pressed. A key's
// output is chosen when it goes down and kept until it comes up, so a table
// change during a press releases the usage that was pressed.
class KeyRemapper {
public:
    struct Held { KeyUsage from, to; uint8_t source; };
    enum : uint8_t { kSourceKeys, kSourceConsumer, kSourceFn };
    static const unsigned kMaxHeld = 32;
    static const unsigned kSlots = 4;

    // Called with the input gate held. `emit(bytes, length)` gets the
    // incoming report (rewritten when needed) first, then any other report
    // whose output changed. Returns true when a non-modifier keyboard key went
    // down (the touchpad's typing quiet time). `nowNs` is the report's arrival
    // (uptime), used only for the Copilot chord window.
    template<class Table, class Emit>
    bool process(const KeyReportLayout &layout, const Table &table, const uint8_t *in, size_t length, Emit emit,
                 uint64_t nowNs = 0) {
        bool typed = false;
        if (!in || !length || length > KeyReportLayout::kMaxReportBytes) { emit(in, length); return false; }
        uint8_t id = layout.numbered ? in[0] : 0;
        uint8_t ids[kSlots]; unsigned nids = reportIDs(layout, ids);
        bool remappable = false;
        for (unsigned r = 0; r < nids; ++r) if (ids[r] == id) remappable = true;
        // Other reports (the Flex's call-mute and haptic reports) pass untouched.
        if (!remappable) { emit(in, length); return false; }
        KeyUsage now[kMaxHeld]; unsigned count = 0; bool rollover = false;
        bool sources[3] {false, false, false};
        if (layout.modifiers.present && layout.modifiers.id == id && covers(layout.modifiers.bit / 8 + 1, length)) {
            sources[kSourceKeys] = true;
            uint8_t m = in[layout.modifiers.bit / 8];
            for (unsigned b = 0; b < 8; ++b) if (m & (1u << b)) add(now, count, KeyUsage {kPageKeyboard, uint16_t(kUsageLeftControl + b)});
        }
        if (layout.keys.present && layout.keys.id == id && covers(layout.keys.byte + layout.keys.count, length)) {
            sources[kSourceKeys] = true;
            for (unsigned k = 0; k < layout.keys.count; ++k) {
                uint8_t v = in[layout.keys.byte + k];
                if (v >= 1 && v <= 3) rollover = true;
                else if (v >= 4 && v <= layout.keys.max) add(now, count, KeyUsage {kPageKeyboard, v});
            }
        }
        if (layout.consumer.present && layout.consumer.id == id && covers(layout.consumer.byte + 2u * layout.consumer.count, length)) {
            sources[kSourceConsumer] = true;
            for (unsigned k = 0; k < layout.consumer.count; ++k) {
                uint16_t v = uint16_t(in[layout.consumer.byte + 2 * k] | (in[layout.consumer.byte + 2 * k + 1] << 8));
                if (v && v <= layout.consumer.max) add(now, count, KeyUsage {kPageConsumer, v});
            }
        }
        if (layout.fnLock.present && layout.fnLock.id == id && covers(layout.fnLock.bit / 8 + 1, length)) {
            fnLockKnown = true; fnLocked = bitAt(in, layout.fnLock.bit);
        }
        if (layout.fn.present && layout.fn.id == id && covers(layout.fn.bit / 8 + 1, length)) {
            sources[kSourceFn] = true;
            if (bitAt(in, layout.fn.bit)) add(now, count, KeyUsage {kPageGenericDesktop, kUsageFunctionShift});
        }
        bool remappedBefore = remapped();
        bool released = false;
        // Releases. During an ErrorRollOver report the array is undefined, so
        // array keys stay as they were; modifiers are still valid.
        for (unsigned h = 0; h < held_count;) {
            const Held &k = held[h];
            bool reported = sources[k.source] && !(rollover && k.source == kSourceKeys && !isModifier(k.from));
            if (reported && !contains(now, count, k.from)) {
                // Keep press order: the array and the consumer slots follow it.
                for (unsigned j = h + 1; j < held_count; ++j) held[j - 1] = held[j];
                --held_count;
                released = true;
                continue;
            }
            ++h;
        }
        // The Copilot key: which keys this report presses, and what the key
        // sends when it is among them.
        bool copilotDown = false, copilotMapped = false, otherPress = false;
        KeyUsage copilotFrom, copilotTo;
        uint8_t newChord = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (heldIndex(now[i]) >= 0) continue;
            if (isCopilotSource(now[i]) && !copilotDown) { copilotDown = true; copilotFrom = now[i]; }
            else if (uint8_t b = chordBit(now[i])) newChord = uint8_t(newChord | b);
            else otherPress = true;
        }
        if (copilotDown) {
            copilotMapped = copilotMapping(table, copilotTo) && (copilotTo == kNoKey || layout.encodes(copilotTo));
            bool chordForm = copilotFrom != kCopilotKey, prefix = copilot.prefixValid(nowNs);
            uint8_t chord = newChord, staged = 0;
            for (unsigned h = 0; h < held_count; ++h) {
                uint8_t b = chordBit(held[h].from);
                if (!b) continue;
                chord = uint8_t(chord | b);
                if (!prefix || !(copilot.prefixMask & b)) continue;
                staged = uint8_t(staged | b);
                // Pressed just before F23 as part of the chord: released now.
                if (chordForm && copilotMapped) held[h].to = kNoKey;
            }
            copilot.notePress(copilotFrom, chord == 3, staged != 0, copilotMapped ? copilotTo : copilotFrom);
            if (copilotMapped && copilotAction(table)) copilot.noteAction();
        }
        // Presses.
        for (unsigned i = 0; i < count; ++i) {
            if (heldIndex(now[i]) >= 0 || held_count == kMaxHeld) continue;
            KeyUsage to;
            if (copilotMapped && now[i] == copilotFrom) to = copilotTo;
            else if (copilotMapped && copilotFrom != kCopilotKey && chordBit(now[i])) to = kNoKey;
            else {
                to = table.lookup(now[i]);
                if (to != now[i] && !layout.encodes(to)) to = now[i];
            }
            uint8_t source = isConsumer(now[i]) ? kSourceConsumer : isFn(now[i]) ? kSourceFn : kSourceKeys;
            held[held_count++] = Held {now[i], to, source};
            if (isFn(now[i])) ++fnPresses;
            noteTopRow(now[i]);
            if (isKeyboardKey(to)) typed = true;
        }
        copilot.noteReport(newChord, otherPress || released, copilotDown, nowNs);
        remember(id, in, length);
        if (!remappedBefore && !remapped()) {
            emit(in, length);
            rememberEmitted(id, in, length);
            return typed;
        }
        // Rewrite the incoming report, then every other remappable report
        // whose output now differs from what was last sent.
        uint8_t out[KeyReportLayout::kMaxReportBytes];
        build(layout, id, in, length, rollover, out);
        emit(out, length);
        rememberEmitted(id, out, length);
        for (unsigned r = 0; r < nids; ++r) {
            if (ids[r] == id) continue;
            size_t len = layout.bytes[ids[r]];
            if (!len) continue;
            uint8_t base[KeyReportLayout::kMaxReportBytes] {};
            const Slot *s = slot(ids[r]);
            if (s && s->rawLength == len) memcpy(base, s->raw, len);
            else if (layout.numbered) base[0] = ids[r];
            build(layout, ids[r], base, len, false, out);
            if (s && s->sentLength == len && !memcmp(s->sent, out, len)) continue;
            if ((!s || !s->sentLength) && !memcmp(base, out, len)) continue;
            emit(out, len);
            rememberEmitted(ids[r], out, len);
        }
        return typed;
    }

    struct WireResult { bool typed; uint64_t completedPressNs; };

    // A physical key pressed on its own and released on the wire establishes a
    // complete typing cycle. The HID work loop supplies a synchronous emit
    // that returns true for each accepted report. Use the time SAM queued the
    // press because a packet can wait on the HID queue across a UART loss.
    template<class Table, class Emit>
    WireResult processWire(const KeyReportLayout &layout, const Table &table, const uint8_t *in,
                           size_t length, Emit emit, uint64_t nowNs, uint64_t queuedNs) {
        bool accepted = true;
        bool typed = process(layout, table, in, length, [&](const uint8_t *out, size_t n) {
            if (!emit(out, n)) accepted = false;
        }, nowNs);
        uint64_t completed = 0;
        if (!accepted) {
            // A remap may emit more than one HID report for a single SAM packet.
            pending_wire_press_ns = 0;
        } else if (layout.keys.present && in && length && (!layout.numbered || in[0] == layout.keys.id)) {
            if (typed && held_count == 1 && isKeyboardKey(held[0].from) && isKeyboardKey(held[0].to)) {
                pending_wire_press_ns = queuedNs;
            } else if (!held_count) {
                completed = pending_wire_press_ns;
                pending_wire_press_ns = 0;
            }
        }
        return {typed, completed};
    }

    // The device closed: every report was neutralized below the remapper.
    void reset() {
        pending_wire_press_ns = 0;
        held_count = 0;
        copilot.prefixMask = 0;
        for (unsigned i = 0; i < kSlots; ++i) slots[i] = Slot {};
    }

    unsigned heldCount() const { return held_count; }
    uint32_t fnPresses {0};
    CopilotKeyState copilot;
    // What the cover sent for its top row, never text keys: bit n is F(n+1)
    // for F1-F24 pressed at least once; the distinct consumer usages pressed,
    // first eight, in order. Readouts KeyboardFunctionKeysSeen and
    // KeyboardTopRowConsumerUsages.
    static const unsigned kConsumerSeen = 8;
    uint32_t functionKeysSeen {0};
    uint16_t consumerSeen[kConsumerSeen] {};
    unsigned consumerSeenCount {0};
    bool fnLockKnown {false}, fnLocked {false};

private:
    struct Slot { bool used {false}; uint8_t id {0}; uint8_t raw[KeyReportLayout::kMaxReportBytes] {}; size_t rawLength {0};
                  uint8_t sent[KeyReportLayout::kMaxReportBytes] {}; size_t sentLength {0}; };
    Held held[kMaxHeld] {};
    unsigned held_count {0};
    uint64_t pending_wire_press_ns {0};
    Slot slots[kSlots] {};

    void noteTopRow(KeyUsage u) {
        if (u.page == kPageKeyboard && u.usage >= 0x3a && u.usage <= 0x45) functionKeysSeen |= 1u << (u.usage - 0x3a);
        else if (u.page == kPageKeyboard && u.usage >= 0x68 && u.usage <= 0x73) functionKeysSeen |= 1u << (u.usage - 0x68 + 12);
        else if (isConsumer(u)) {
            for (unsigned i = 0; i < consumerSeenCount; ++i) if (consumerSeen[i] == u.usage) return;
            if (consumerSeenCount < kConsumerSeen) consumerSeen[consumerSeenCount++] = u.usage;
        }
    }
    static bool covers(size_t end, size_t length) { return end <= length; }
    static bool bitAt(const uint8_t *b, unsigned bit) { return (b[bit / 8] >> (bit % 8)) & 1; }
    static void setBit(uint8_t *b, unsigned bit, bool on) {
        if (on) b[bit / 8] = uint8_t(b[bit / 8] | (1u << (bit % 8)));
        else b[bit / 8] = uint8_t(b[bit / 8] & ~(1u << (bit % 8)));
    }
    static bool contains(const KeyUsage *list, unsigned n, KeyUsage u) {
        for (unsigned i = 0; i < n; ++i) if (list[i] == u) return true;
        return false;
    }
    static void add(KeyUsage *list, unsigned &n, KeyUsage u) { if (n < kMaxHeld && !contains(list, n, u)) list[n++] = u; }
    int heldIndex(KeyUsage u) const {
        for (unsigned i = 0; i < held_count; ++i) if (held[i].from == u) return int(i);
        return -1;
    }
    bool remapped() const {
        for (unsigned i = 0; i < held_count; ++i) if (held[i].from != held[i].to) return true;
        return false;
    }
    static unsigned reportIDs(const KeyReportLayout &layout, uint8_t *ids) {
        unsigned n = 0;
        auto put = [&](bool present, uint8_t id) {
            if (!present) return;
            for (unsigned i = 0; i < n; ++i) if (ids[i] == id) return;
            if (n < kSlots) ids[n++] = id;
        };
        put(layout.modifiers.present || layout.keys.present, layout.keys.present ? layout.keys.id : layout.modifiers.id);
        put(layout.consumer.present, layout.consumer.id);
        put(layout.fn.present, layout.fn.id);
        put(layout.appleFn.present, layout.appleFn.id);
        return n;
    }
    Slot *slot(uint8_t id) {
        for (unsigned i = 0; i < kSlots; ++i) if (slots[i].used && slots[i].id == id) return &slots[i];
        return nullptr;
    }
    Slot *claim(uint8_t id) {
        if (Slot *s = slot(id)) return s;
        for (unsigned i = 0; i < kSlots; ++i) if (!slots[i].used) { slots[i].used = true; slots[i].id = id; return &slots[i]; }
        return nullptr;
    }
    void remember(uint8_t id, const uint8_t *b, size_t n) {
        if (Slot *s = claim(id)) { memcpy(s->raw, b, n); s->rawLength = n; }
    }
    void rememberEmitted(uint8_t id, const uint8_t *b, size_t n) {
        if (Slot *s = claim(id)) { memcpy(s->sent, b, n); s->sentLength = n; }
    }
    // The output of report `id`: `base` with every remappable field of that
    // report replaced by what the held keys pressed.
    void build(const KeyReportLayout &layout, uint8_t id, const uint8_t *base, size_t length, bool rollover, uint8_t *out) const {
        memcpy(out, base, length);
        if (layout.modifiers.present && layout.modifiers.id == id && layout.modifiers.bit / 8u < length) {
            uint8_t m = 0;
            for (unsigned i = 0; i < held_count; ++i)
                if (isModifier(held[i].to)) m = uint8_t(m | (1u << (held[i].to.usage - kUsageLeftControl)));
            out[layout.modifiers.bit / 8] = m;
        }
        if (layout.keys.present && layout.keys.id == id && !rollover && layout.keys.byte + layout.keys.count <= length) {
            unsigned n = 0, k = 0;
            for (unsigned i = 0; i < held_count; ++i) if (isKeyboardKey(held[i].to)) ++n;
            for (unsigned i = 0; i < layout.keys.count; ++i) out[layout.keys.byte + i] = n > layout.keys.count ? kUsageErrorRollOver : 0;
            if (n <= layout.keys.count) {
                for (unsigned i = 0; i < held_count; ++i) {
                    if (!isKeyboardKey(held[i].to)) continue;
                    bool dup = false;
                    for (unsigned j = 0; j < k; ++j) if (out[layout.keys.byte + j] == held[i].to.usage) dup = true;
                    if (!dup) out[layout.keys.byte + k++] = uint8_t(held[i].to.usage);
                }
            }
        }
        if (layout.consumer.present && layout.consumer.id == id && layout.consumer.byte + 2u * layout.consumer.count <= length) {
            // The latest presses win when more consumer usages are held than
            // the report carries.
            uint16_t v[8] {}; unsigned n = 0;
            for (int i = int(held_count) - 1; i >= 0 && n < layout.consumer.count; --i) {
                if (!isConsumer(held[i].to)) continue;
                bool dup = false;
                for (unsigned j = 0; j < n; ++j) if (v[j] == held[i].to.usage) dup = true;
                if (!dup) v[n++] = held[i].to.usage;
            }
            for (unsigned i = 0; i < layout.consumer.count; ++i) {
                out[layout.consumer.byte + 2 * i] = uint8_t(v[i] & 0xff);
                out[layout.consumer.byte + 2 * i + 1] = uint8_t(v[i] >> 8);
            }
        }
        if (layout.fn.present && layout.fn.id == id && layout.fn.bit / 8u < length) {
            bool on = false;
            for (unsigned i = 0; i < held_count; ++i) if (isFn(held[i].to)) on = true;
            setBit(out, layout.fn.bit, on);
        }
        if (layout.appleFn.present && layout.appleFn.id == id && layout.appleFn.bit / 8u < length) {
            bool on = false;
            for (unsigned i = 0; i < held_count; ++i) if (isAppleFn(held[i].to)) on = true;
            setBit(out, layout.appleFn.bit, on);
        }
    }
};

// #885: the wired keyboard's served report descriptor is the cover's own
// followed by one application collection (Generic Desktop Keyboard) whose
// input report carries kAppleFn in bit 0 and seven constant bits. The cover
// never sends that report; the remapper does (KeyRemapper::build). The ID is
// the first of 0xF0..0xFE that no Report ID item of the cover's descriptor
// names. Returns the new length, or 0 when the descriptor is unnumbered,
// malformed, has no free ID or does not fit `cap`. `out` is `d` or does not overlap it.
static const size_t kAppleFnCollectionBytes = 28;
static inline size_t appendAppleFnCollection(const uint8_t *d, size_t n, uint8_t *out, size_t cap) {
    if (!d || !out || n + kAppleFnCollectionBytes > cap) return 0;
    bool used[256] {}; bool numbered = false;
    for (size_t i = 0; i < n;) {
        uint8_t prefix = d[i++];
        if (prefix == 0xfe) return 0;
        unsigned len = prefix & 3; if (len == 3) len = 4;
        if (len > n - i) return 0;
        if ((prefix & 0xfc) == 0x84 && len) { used[d[i]] = true; numbered = true; }
        i += len;
    }
    if (!numbered) return 0;
    unsigned id = 0xf0;
    while (id < 0xff && used[id]) ++id;
    if (id == 0xff) return 0;
    const uint8_t tail[kAppleFnCollectionBytes] = {
        0x05, 0x01,             // Usage Page (Generic Desktop)
        0x09, 0x06,             // Usage (Keyboard)
        0xa1, 0x01,             // Collection (Application)
        0x85, uint8_t(id),      //   Report ID
        0x06, 0xff, 0x00,       //   Usage Page (0x00FF, Apple vendor top case)
        0x09, 0x03,             //   Usage (0x03, Keyboard Fn)
        0x15, 0x00, 0x25, 0x01, //   Logical Minimum 0, Maximum 1
        0x75, 0x01, 0x95, 0x01, //   Report Size 1, Count 1
        0x81, 0x02,             //   Input (Data, Variable, Absolute)
        0x95, 0x07,             //   Report Count 7
        0x81, 0x03,             //   Input (Constant, Variable): padding
        0xc0,                   // End Collection
    };
    if (out != d) memcpy(out, d, n);
    memcpy(out + n, tail, kAppleFnCollectionBytes);
    return n + kAppleFnCollectionBytes;
}
}
#endif
