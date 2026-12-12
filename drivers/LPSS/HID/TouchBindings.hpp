// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

namespace BigSurfTouch {

// Touch gesture bindings: the trigger rows the classifier (TouchGestures.hpp) looks
// up at its decision points. A row says which sequences are reserved and which
// built-in emitter runs; what an `Agent` row means lives in the touch agent, keyed
// by row id. With no custom table the classifier uses the built-in table of its
// TouchShellGestures preset.
enum : uint8_t { BindEdge = 1, BindSwipe = 2, BindPinch = 3, BindTap = 4, BindCorner = 5 };
// Where: an edge of the rotated screen (edge rows) or a direction (swipe rows: up
// is Top, down is Bottom); pinch rows use In and Out; corner rows (A8) a corner of
// the rotated screen.
enum : uint8_t { WhereTop = 1, WhereBottom = 2, WhereLeft = 3, WhereRight = 4, WhereIn = 1, WhereOut = 2 };
enum : uint8_t { CornerTopLeft = 1, CornerTopRight = 2, CornerBottomLeft = 3, CornerBottomRight = 4 };
enum : uint8_t {
    OutAgent = 1,             // the 0x586 message with the row id
    OutSwallow = 2,           // reserved, nothing sent
    OutNotificationSwipe = 3, // left/right edge: the trackpad's Notification Center swipe
    OutPointerToEdge = 4,     // the pointer to the row's edge, no button (the Dock reveal)
    OutForward3 = 5,          // swipe: three contacts from where they landed, then live
    OutSpread = 6,            // swipe: thumb and three fingers moving apart (Show Desktop)
    // Built-in tables only: the 0x585 shell action, performed by today's agent.
    OutAppSwitch = 7, OutLauncher = 8, OutControlCenter = 9, OutMissionControl = 10,
    // A12 the pointer to a target edge or corner of the rotated screen, no button, from
    // any trigger: a reveal (the Dock, the Stage Manager strip, a hot corner). A second
    // fire of the same target with no other pointer output between sends the pointer
    // back to the finger. Not in relative mode, whose pointer is macOS's own.
    OutPointerTop = 11, OutPointerBottom = 12, OutPointerLeft = 13, OutPointerRight = 14,
    OutPointerTopLeft = 15, OutPointerTopRight = 16, OutPointerBottomLeft = 17, OutPointerBottomRight = 18,
};
inline bool pointerTarget(uint8_t output) { return output >= OutPointerTop && output <= OutPointerBottomRight; }
struct BindingRow {
    uint8_t id, kind, where, fingersLo, fingersHi, output;
    uint16_t from, to; // edge rows: [from, to) along the rotated edge, 0..32768 (x for top/bottom, y for left/right)
    uint8_t depth;     // edge rows: band depth in 0.1 mm; 0 is the configured ~5 mm band; corner rows: box side in 0.1 mm
    uint16_t travel;   // edge rows: inward travel in 0.1 mm before the row fires; 0 fires at the slop;
                       // corner rows: the displacement's length
    // A11 edge and corner rows: 0, or a hold stage that fires after reaching `travel` and
    // resting within the slop for hold x 10 ms (20-100). Optional registry key "Hold".
    uint8_t hold = 0;
};
// #972 a row id is 1..255, the eight bits it has in the 0x586 word. 255 rows hold every
// table without overlap: 18 zones of 10 mm on each edge of the 183 mm side with three
// stages each, the four corners with three, and the 21 multi-finger rows, 249 in all.
constexpr unsigned maxBindingRows = 255;
constexpr uint8_t maxFingers = 10;

// TouchShellGestures "trackpad": the edges as macOS's trackpad and the iPad have them.
static const BindingRow trackpadBindings[] = {
    {1, BindEdge, WhereRight, 1, 1, OutNotificationSwipe, 0, 32768, 0, 0},
    {2, BindEdge, WhereLeft, 1, 1, OutNotificationSwipe, 0, 32768, 0, 0},
    {3, BindEdge, WhereTop, 1, 1, OutMissionControl, 0, 26214, 0, 0},
    {4, BindEdge, WhereTop, 1, 1, OutControlCenter, 26214, 32768, 0, 0},
    {5, BindEdge, WhereBottom, 1, 1, OutPointerToEdge, 0, 32768, 0, 0},
};
// "windows" adds the Windows 11 touch shell (#79): the bottom edge's right fifth is
// Quick Settings (S09) and a long swipe from the rest opens the launcher (S07);
// three fingers sideways switch to the last app (S03), down is Show Desktop (S02).
// A 3+ finger swipe with no row (up, or four or more sideways) is forwarded as three
// contacts. The down row starts at two: a finger lifted before the direction was
// read keeps it.
static const BindingRow windowsBindings[] = {
    {1, BindEdge, WhereRight, 1, 1, OutNotificationSwipe, 0, 32768, 0, 0},
    {2, BindEdge, WhereLeft, 1, 1, OutNotificationSwipe, 0, 32768, 0, 0},
    {3, BindEdge, WhereTop, 1, 1, OutMissionControl, 0, 26214, 0, 0},
    {4, BindEdge, WhereTop, 1, 1, OutControlCenter, 26214, 32768, 0, 0},
    {5, BindEdge, WhereBottom, 1, 1, OutPointerToEdge, 0, 26214, 0, 0},
    {6, BindEdge, WhereBottom, 1, 1, OutLauncher, 0, 26214, 0, 400},
    {7, BindEdge, WhereBottom, 1, 1, OutControlCenter, 26214, 32768, 0, 0},
    {8, BindSwipe, WhereLeft, 3, 3, OutAppSwitch, 0, 0, 0, 0},
    {9, BindSwipe, WhereRight, 3, 3, OutAppSwitch, 0, 0, 0, 0},
    {10, BindSwipe, WhereBottom, 2, maxFingers, OutSpread, 0, 0, 0, 0},
};

// A5 a custom table (TouchBindings), replacing the preset's while it has rows.
// `serial` changes with every accepted write, so a sequence start copies it only then.
// #972 `overlap` (TouchBindingsOverlap): the edges whose zones may overlap, bit Where-1.
struct BindingTable {
    BindingRow rows[maxBindingRows]{};
    unsigned count = 0;
    uint16_t generation = 0;
    uint32_t serial = 0;
    uint8_t overlap = 0;
};
// #972 an edge holds any number of zones, each at least 10 mm long: what a fingertip hits.
constexpr int64_t minZoneUm = 10000;
// A zone (or corner) holds up to two travel stages and one A11 hold stage: short, hold, long.
constexpr unsigned maxStagesPerZone = 2, maxHoldStagesPerZone = 1;
constexpr uint8_t allEdges = 0xf;
inline bool edgeOverlaps(uint8_t overlap, uint8_t where) { return overlap >> (where - 1) & 1; }
constexpr uint8_t minHold = 20, maxHold = 100;
// A6 custom multi-finger rows: three to five fingers. Two fingers are scroll, zoom,
// rotate and the secondary click, so a two-finger row is refused (never held).
constexpr uint8_t minRowFingers = 3, maxRowFingers = 5;
// A8 corner rows: a box of 8-25 mm per side in a corner of the rotated screen, one
// finger, agent or swallow, no stretch. Two 25 mm boxes cannot meet on a 183 mm side,
// so corners need no overlap rule.
constexpr uint8_t minCornerDepth = 80, maxCornerDepth = 250;
inline bool validCornerRow(const BindingRow &r) {
    return r.where >= CornerTopLeft && r.where <= CornerBottomRight && r.fingersLo == 1 && r.fingersHi == 1 &&
           (r.output == OutAgent || r.output == OutSwallow || pointerTarget(r.output)) && !r.from && !r.to &&
           r.depth >= minCornerDepth && r.depth <= maxCornerDepth && (!r.travel || (r.travel >= 50 && r.travel <= 1000)) &&
           (!r.hold || (r.hold >= minHold && r.hold <= maxHold));
}
inline bool overlaps(const BindingRow &a, const BindingRow &b) { return a.from < b.to && b.from < a.to; }
inline bool sameZone(const BindingRow &a, const BindingRow &b) { return a.where == b.where && a.from == b.from && a.to == b.to; }
// #972 which of two edge rows that both hold the touch's start takes it, `r` coming after
// `best` in the table: within one zone the stage with less travel; between two zones the
// shorter one, and of two as long the one listed first. Zones that do not overlap never
// both hold a start, so only the first clause decides there.
inline bool stageBefore(const BindingRow &r, const BindingRow &best) {
    if (sameZone(r, best)) return r.travel < best.travel;
    return r.to - r.from < best.to - best.from;
}
// A6 a swipe, pinch or tap row of a custom table: 3..5 fingers, no edge fields.
// Swipe rows may use the finger-following emitters; pinch and tap rows fire once.
inline bool validMultiRow(const BindingRow &r) {
    if (r.fingersLo < minRowFingers || r.fingersHi > maxRowFingers || r.fingersLo > r.fingersHi) return false;
    if (r.from || r.to || r.depth || r.travel || r.hold) return false;
    const bool once = r.output == OutAgent || r.output == OutSwallow || pointerTarget(r.output);
    switch (r.kind) {
    case BindSwipe: return r.where >= WhereTop && r.where <= WhereRight && (once || r.output == OutForward3 || r.output == OutSpread);
    case BindPinch: return (r.where == WhereIn || r.where == WhereOut) && once;
    case BindTap: return r.where == 0 && once;
    default: return false;
    }
}
// The limits of a custom table, all or nothing. `shortEdgeUm` is the panel's
// shorter side: one table serves every rotation, so a zone is at least 10 mm long
// on whichever side its edge lies. Edge rows: one finger; outputs agent, swallow,
// pointer-to-edge, and the Notification Center swipe on the left and right edges,
// alone in its zone and at the slop (it follows the finger). A zone is the edge rows
// with one edge and one stretch; zones on one edge do not overlap unless the edge's
// bit of `overlap` is set (#972), and an edge holds as many as fit. Swipe, pinch and
// tap rows (validMultiRow): no two of one kind and place share a finger count. Corner
// rows (validCornerRow): the stages of one corner share its box and differ in travel.
// A11 a zone or corner has at most two travel stages and one hold stage; the hold stage
// needs a travel stage beside it and its travel is below the furthest travel stage's.
inline bool sameStageZone(const BindingRow &a, const BindingRow &b) {
    return a.kind == b.kind && (a.kind == BindCorner ? a.where == b.where : sameZone(a, b));
}
// `r` joins the stages of rows[0..i) in its zone: one band or box, distinct travel
// among the travel stages, at most two of those and one hold stage.
inline bool stagesFit(const BindingRow *rows, unsigned i) {
    const BindingRow &r = rows[i];
    unsigned stages = r.hold ? 0 : 1, holds = r.hold ? 1 : 0;
    for (unsigned j = 0; j < i; ++j) {
        const BindingRow &o = rows[j];
        if (!sameStageZone(o, r)) continue;
        if (o.depth != r.depth || (!o.hold && !r.hold && o.travel == r.travel)) return false;
        if (o.hold) ++holds; else ++stages;
    }
    return stages <= maxStagesPerZone && holds <= maxHoldStagesPerZone;
}
inline bool holdFits(const BindingRow *rows, unsigned count, const BindingRow &h) {
    bool stage = false;
    uint16_t furthest = 0;
    for (unsigned j = 0; j < count; ++j) {
        const BindingRow &o = rows[j];
        if (o.hold || !sameStageZone(o, h)) continue;
        stage = true;
        if (o.travel > furthest) furthest = o.travel;
    }
    return stage && (!furthest || h.travel < furthest);
}
inline bool validateBindings(const BindingRow *rows, unsigned count, int64_t shortEdgeUm, uint8_t overlap = 0) {
    if (count > maxBindingRows || overlap > allEdges) return false;
    for (unsigned i = 0; i < count; ++i) {
        const BindingRow &r = rows[i];
        if (!r.id) return false;
        for (unsigned j = 0; j < i; ++j) if (rows[j].id == r.id) return false;
        if (r.hold && !holdFits(rows, count, r)) return false;
        if (r.kind == BindCorner) {
            if (!validCornerRow(r) || !stagesFit(rows, i)) return false;
            continue;
        }
        if (r.kind != BindEdge) {
            if (!validMultiRow(r)) return false;
            for (unsigned j = 0; j < i; ++j) {
                const BindingRow &o = rows[j];
                if (o.kind == r.kind && o.where == r.where && o.fingersLo <= r.fingersHi && r.fingersLo <= o.fingersHi) return false;
            }
            continue;
        }
        if (r.where < WhereTop || r.where > WhereRight) return false;
        if (r.fingersLo != 1 || r.fingersHi != 1) return false;
        const bool sideEdge = r.where == WhereLeft || r.where == WhereRight;
        if (r.output != OutAgent && r.output != OutSwallow && r.output != OutPointerToEdge && !pointerTarget(r.output) &&
            !(r.output == OutNotificationSwipe && sideEdge && !r.travel)) return false;
        if (r.from >= r.to || r.to > 32768 || int64_t(r.to - r.from) * shortEdgeUm < minZoneUm * 32768) return false;
        if (r.depth < 20 || r.depth > 200 || (r.travel && (r.travel < 50 || r.travel > 1000))) return false;
        if (r.hold && (r.hold < minHold || r.hold > maxHold || r.output == OutNotificationSwipe)) return false;
        if (!stagesFit(rows, i)) return false;
        for (unsigned j = 0; j < i; ++j) {
            const BindingRow &o = rows[j];
            if (o.kind != BindEdge || o.where != r.where) continue;
            if (sameZone(o, r)) {
                if (o.output == OutNotificationSwipe || r.output == OutNotificationSwipe) return false;
            } else if (overlaps(o, r) && !edgeOverlaps(overlap, r.where)) return false;
        }
    }
    return true;
}
// The 0x586 message word of a fired agent row: bits 0-7 row id, 8-23 table
// generation, 24-27 kind, 28-31 where, 32-35 fingers, 36-45 where it started along
// the edge in 1/1000, 46-53 travel in mm, 54-55 phase (0 fired).
inline uint64_t bindingWord(const BindingRow &r, uint16_t generation, unsigned fingers, unsigned permille, unsigned travelMm) {
    if (permille > 999) permille = 999;
    if (travelMm > 255) travelMm = 255;
    return uint64_t(r.id) | uint64_t(generation) << 8 | uint64_t(r.kind & 15) << 24 | uint64_t(r.where & 15) << 28 |
           uint64_t(fingers & 15) << 32 | uint64_t(permille) << 36 | uint64_t(travelMm) << 46;
}

// The rows a sequence is classified with, latched when it starts.
struct BindingView {
    const BindingRow *rows = trackpadBindings;
    unsigned count = sizeof(trackpadBindings) / sizeof(trackpadBindings[0]);
};
inline BindingView builtinBindings(bool windows) {
    BindingView v;
    if (windows) { v.rows = windowsBindings; v.count = sizeof(windowsBindings) / sizeof(windowsBindings[0]); }
    return v;
}
// The swipe, pinch or tap row (`kind`) for `fingers` at `where`, or null. A12 relative
// mode skips the pointer targets: such a row is as if absent there.
inline const BindingRow *multiRow(const BindingView &v, uint8_t kind, uint8_t where, unsigned fingers, bool relative = false) {
    for (unsigned i = 0; i < v.count; ++i) {
        const BindingRow &r = v.rows[i];
        if (relative && pointerTarget(r.output)) continue;
        if (r.kind == kind && r.where == where && fingers >= r.fingersLo && fingers <= r.fingersHi) return &r;
    }
    return nullptr;
}
inline const BindingRow *swipeRow(const BindingView &v, uint8_t where, unsigned fingers, bool relative = false) {
    return multiRow(v, BindSwipe, where, fingers, relative);
}
// A6 the multi-finger rule: a count with a swipe or pinch row is withheld until its
// direction is read; a count with none goes to macOS at commit as before.
inline bool holdsFor(const BindingView &v, unsigned fingers, bool relative = false) {
    for (unsigned i = 0; i < v.count; ++i) {
        const BindingRow &r = v.rows[i];
        if (relative && pointerTarget(r.output)) continue;
        if ((r.kind == BindSwipe || r.kind == BindPinch) && fingers >= r.fingersLo && fingers <= r.fingersHi) return true;
    }
    return false;
}

} // namespace BigSurfTouch
