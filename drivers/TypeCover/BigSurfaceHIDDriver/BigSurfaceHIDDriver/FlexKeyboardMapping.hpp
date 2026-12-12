#pragma once
#include "KeyRemap.hpp"
namespace TypeCover {
// Preserve the mapping chosen at key-down, including when settings change.
struct FlexKeyboardMapping {
    // Flex descriptor: 10 keys, 8 modifiers, 1 consumer, Fn and call-mute.
    static constexpr unsigned kMaxHeld = 32;
    struct Held { KeyUsage from, to; } held[kMaxHeld] {};
    unsigned count = 0;
    CopilotKeyState copilot;
    // One input report's key events, as IOHIDEventDriver dispatched them.
    struct KeyEvent { KeyUsage key; bool down; };

    // The Copilot key (KeyRemap.hpp): decided once per report, because the
    // chord's Shift and GUI arrive as their own events before F23. `emit` is
    // emit(usage, down, repeat, index of the event, -1 for a release this
    // report adds).
    template<class Emit> void report(const KeyEvent* ev, unsigned n, const KeyMapping& mapping, const KeyReportLayout& layout,
                                     uint64_t nowNs, Emit emit) {
        pending = Pending {};
        uint8_t newChord = 0; bool other = false;
        for (unsigned i = 0; i < n; ++i) {
            bool isHeld = find(ev[i].key) < count;
            if (!ev[i].down) { other |= isHeld; continue; }
            if (isHeld) continue;
            if (isCopilotSource(ev[i].key) && !pending.down) { pending.down = true; pending.from = ev[i].key; }
            else if (uint8_t b = chordBit(ev[i].key)) newChord = uint8_t(newChord | b);
            else other = true;
        }
        if (pending.down) {
            pending.mapped = copilotMapping(mapping, pending.to) && (pending.to == kNoKey || layout.encodes(pending.to));
            bool chordForm = pending.from != kCopilotKey, prefix = copilot.prefixValid(nowNs);
            uint8_t chord = newChord, staged = 0;
            for (unsigned h = 0; h < count; ++h) {
                uint8_t b = chordBit(held[h].from);
                if (!b || releasedIn(ev, n, held[h].from)) continue;
                chord = uint8_t(chord | b);
                if (!prefix || !(copilot.prefixMask & b)) continue;
                staged = uint8_t(staged | b);
                if (!chordForm || !pending.mapped || held[h].to == kNoKey) continue;
                // Pressed just before F23 as part of the chord: released now.
                KeyUsage to = held[h].to;
                held[h].to = kNoKey;
                if (!occupied(to)) emit(to, false, false, -1);
            }
            copilot.notePress(pending.from, chord == 3, staged != 0, pending.mapped ? pending.to : pending.from);
            if (pending.mapped && mapping.copilotAction()) copilot.noteAction();
        }
        for (unsigned i = 0; i < n; ++i)
            event(ev[i].key, ev[i].down, mapping, layout, [&](KeyUsage u, bool d, bool r) { emit(u, d, r, int(i)); });
        copilot.noteReport(newChord, other, pending.down, nowNs);
        pending = Pending {};
    }

    template<class Emit> void event(KeyUsage from, bool down, const KeyMapping& mapping, const KeyReportLayout& layout, Emit emit) {
        unsigned i = find(from);
        if (down) {
            if (i < count) {
                if (held[i].to != kNoKey) emit(held[i].to, true, true);
                return;
            }
            if (count == kMaxHeld) return;
            KeyUsage to;
            if (pending.mapped && from == pending.from) to = pending.to;
            else if (pending.mapped && pending.from != kCopilotKey && chordBit(from)) to = kNoKey;
            else {
                to = mapping.lookup(from);
                if (to != from && !layout.encodes(to)) to = from;
            }
            bool taken = occupied(to);
            held[count++] = {from, to};
            if (to != kNoKey && !taken) emit(to, true, false);
        } else if (i < count) {
            KeyUsage to = held[i].to;
            for (unsigned j = i + 1; j < count; ++j) held[j-1] = held[j];
            --count;
            if (to != kNoKey && !occupied(to)) emit(to, false, false);
        }
    }
    template<class Emit> void releaseAll(Emit emit) {
        while (count) {
            KeyUsage from = held[count - 1].from;
            KeyMapping empty;
            KeyReportLayout unused;
            event(from, false, empty, unused, emit);
        }
        copilot.prefixMask = 0;
    }

private:
    struct Pending { bool down = false, mapped = false; KeyUsage from, to; } pending;
    unsigned find(KeyUsage u) const {
        unsigned i = 0;
        while (i < count && held[i].from != u) ++i;
        return i;
    }
    bool occupied(KeyUsage to) const {
        for (unsigned j = 0; j < count; ++j) if (held[j].to == to) return true;
        return false;
    }
    static bool releasedIn(const KeyEvent* ev, unsigned n, KeyUsage u) {
        for (unsigned i = 0; i < n; ++i) if (!ev[i].down && ev[i].key == u) return true;
        return false;
    }
};
}
