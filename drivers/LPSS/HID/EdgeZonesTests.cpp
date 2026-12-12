// SPDX-License-Identifier: BSD-3-Clause
// #972 an edge holds any number of zones: the classifier's zone for a touch among N
// zones, the table's 255 rows, zones that overlap only on an edge that allows it, and
// the rule where they do (the shorter zone, then the one listed first), on the
// production classifier and validateBindings.
#include "TouchGestures.hpp"
#include <cassert>
#include <cstdio>
using namespace BigSurfTouch;
static const uint64_t ms = 1000000ull;

static Frame one(int32_t x, int32_t y) {
    Frame f{};
    Contact &c = f.contacts[f.count++];
    c.id = 1; c.x = x; c.y = y; c.tip = true; c.hasConfidence = true;
    return f;
}
static BindingRow edge(uint8_t id, uint8_t where, uint16_t from, uint16_t to, uint8_t output = OutAgent, uint16_t travel = 0,
                       uint8_t depth = 50, uint8_t hold = 0) {
    BindingRow r{id, BindEdge, where, 1, 1, output, from, to, depth, travel};
    r.hold = hold;
    return r;
}
static uint8_t bit(uint8_t where) { return uint8_t(1u << (where - 1)); }

// One finger starting `along` the edge and `inset` panel units inside it, moving `travel`
// units straight inward in two steps, then lifting. Returns the row that fired (0: none).
static unsigned swipe(Gestures &g, uint8_t where, int32_t along, int32_t travel = 3600, int32_t inset = 100) {
    static uint64_t t = 0;
    t += 1000 * ms;
    int32_t x = along, y = inset, dx = 0, dy = travel;
    if (where == WhereBottom) { y = 32767 - inset; dy = -travel; }
    if (where == WhereLeft) { x = inset; y = along; dx = travel; dy = 0; }
    if (where == WhereRight) { x = 32767 - inset; y = along; dx = -travel; dy = 0; }
    g.counters.lastBindingRow = 0;
    g.accept(one(x, y), t);
    g.accept(one(x + dx / 2, y + dy / 2), t + 20 * ms);
    g.accept(one(x + dx, y + dy), t + 40 * ms);
    g.accept(Frame{}, t + 60 * ms);
    assert(g.state == GestureState::Idle);
    return g.counters.lastBindingRow;
}

// 18 zones of the minimum length (10 mm on the 183.1 mm side: 1790 units) on one edge,
// each its own row: every zone's first and last unit, and the stretch beyond the last.
static void eighteenZonesOnAnEdge() {
    const uint8_t edges[] = {WhereTop, WhereBottom, WhereLeft, WhereRight};
    for (uint8_t where : edges) {
        BindingRow rows[18];
        for (unsigned i = 0; i < 18; ++i) rows[i] = edge(uint8_t(i + 1), where, uint16_t(i * 1790), uint16_t(i * 1790 + 1790));
        Gestures g;
        assert(g.setBindings(rows, 18, 1) && g.custom.count == 18 && !g.custom.overlap);
        for (unsigned i = 0; i < 18; ++i) {
            assert(swipe(g, where, int32_t(i * 1790)) == i + 1);
            assert(swipe(g, where, int32_t(i * 1790 + 1789)) == i + 1);
        }
        assert(swipe(g, where, 18 * 1790) == 0 && swipe(g, where, 32767) == 0);
        assert(g.counters.bindingFires == 36);
        // One unit shorter than 10 mm is no zone.
        rows[17].to = uint16_t(rows[17].to - 1);
        assert(!g.setBindings(rows, 18, 2) && g.custom.generation == 1);
    }
}

// The fullest table without overlap is 249 rows: 18 zones on each edge with two travel
// stages and a hold stage, the corners with three, and the 21 multi-finger rows. Six
// more zones lie over others on an edge that allows it: 255, the last row id. 256 rows
// are no table.
static void tableHolds255Rows() {
    static BindingRow rows[256];
    unsigned n = 0;
    auto add = [&](BindingRow r) { r.id = uint8_t(n + 1); rows[n++] = r; };
    for (uint8_t where = WhereTop; where <= WhereRight; ++where) {
        for (unsigned i = 0; i < 18; ++i) {
            const uint16_t from = uint16_t(i * 1790), to = uint16_t(from + 1790);
            add(edge(0, where, from, to));
            add(edge(0, where, from, to, OutAgent, 400));
            add(edge(0, where, from, to, OutAgent, 150, 50, 30));
        }
    }
    for (uint8_t corner = CornerTopLeft; corner <= CornerBottomRight; ++corner) {
        add(BindingRow{0, BindCorner, corner, 1, 1, OutAgent, 0, 0, 150, 0});
        add(BindingRow{0, BindCorner, corner, 1, 1, OutAgent, 0, 0, 150, 400});
        BindingRow hold{0, BindCorner, corner, 1, 1, OutAgent, 0, 0, 150, 150}; hold.hold = 30;
        add(hold);
    }
    for (uint8_t fingers = minRowFingers; fingers <= maxRowFingers; ++fingers) {
        for (uint8_t where = WhereTop; where <= WhereRight; ++where) add(BindingRow{0, BindSwipe, where, fingers, fingers, OutAgent, 0, 0, 0, 0});
        add(BindingRow{0, BindPinch, WhereIn, fingers, fingers, OutAgent, 0, 0, 0, 0});
        add(BindingRow{0, BindPinch, WhereOut, fingers, fingers, OutAgent, 0, 0, 0, 0});
        add(BindingRow{0, BindTap, 0, fingers, fingers, OutAgent, 0, 0, 0, 0});
    }
    assert(n == 249);
    Gestures g;
    assert(g.setBindings(rows, n, 1) && g.custom.count == 249);
    // The last zone of the right edge, its three stages in rows 214-216: short at the slop, long at 40 mm.
    assert(swipe(g, WhereRight, 17 * 1790 + 5) == 214);
    assert(swipe(g, WhereRight, 17 * 1790 + 5, 5400) == 215);
    for (unsigned i = 0; i < 6; ++i) add(edge(0, WhereTop, uint16_t(i * 5000 + 100), uint16_t(i * 5000 + 2100)));
    assert(n == 255);
    assert(!g.setBindings(rows, n, 2) && g.custom.count == 249);          // they overlap, and the top edge does not allow it
    assert(g.setBindings(rows, n, 2, bit(WhereTop)) && g.custom.count == 255 && g.custom.overlap == bit(WhereTop));
    rows[255] = edge(1, WhereBottom, 0, 1790);
    assert(!validateBindings(rows, 256, 183100, allEdges));
    assert(!g.setBindings(rows, 256, 3, allEdges) && g.custom.count == 255 && g.custom.generation == 2);
    // Row 255's zone (25100-27100, 2000 long) lies over 1790-long zones: at 27000 the sixteenth zone (rows 46-48) is shorter.
    assert(swipe(g, WhereTop, 27000) == 46);
}

// Zones overlap only on an edge whose bit is set; a refusal keeps the table in force.
static void overlapNeedsItsEdge() {
    const BindingRow rows[] = {edge(1, WhereTop, 0, 32768), edge(2, WhereTop, 8000, 16000), edge(3, WhereBottom, 0, 16384),
                               edge(4, WhereBottom, 16384, 32768)};
    Gestures g;
    const BindingRow keep[] = {edge(1, WhereLeft, 0, 32768)};
    assert(g.setBindings(keep, 1, 7));
    const uint8_t refusedMasks[] = {0, bit(WhereBottom), bit(WhereLeft), bit(WhereRight), uint8_t(bit(WhereBottom) | bit(WhereLeft) | bit(WhereRight)), 0x10, 0x1f};
    for (uint8_t mask : refusedMasks) assert(!g.setBindings(rows, 4, 8, mask) && g.custom.count == 1 && g.custom.generation == 7 && !g.custom.overlap);
    assert(g.setBindings(rows, 4, 8, bit(WhereTop)) && g.custom.overlap == bit(WhereTop));
    assert(g.setBindings(rows, 4, 9, allEdges) && g.custom.overlap == allEdges);
    // A table without overlap is taken with or without the bit, and the bit is kept as written.
    assert(g.setBindings(rows + 2, 2, 10, bit(WhereBottom)) && g.custom.overlap == bit(WhereBottom));
    assert(g.setBindings(rows + 2, 2, 11) && !g.custom.overlap);
    // The stages of one zone share its stretch: that is one zone, not an overlap.
    const BindingRow stages[] = {edge(1, WhereTop, 0, 16384), edge(2, WhereTop, 0, 16384, OutAgent, 300)};
    assert(g.setBindings(stages, 2, 12));
}

// Where zones overlap the shorter one takes the touch; of two as long, the one listed first.
static void shorterZoneThenListOrder() {
    const BindingRow rows[] = {
        edge(1, WhereTop, 0, 32768),      // the whole edge
        edge(2, WhereTop, 8000, 16000),   // 8000 long, inside 1
        edge(3, WhereTop, 10000, 12000),  // 2000 long, inside 2
        edge(4, WhereTop, 14000, 20000),  // 6000 long, over the end of 2
        edge(5, WhereTop, 20000, 26000),  // 6000 long
        edge(6, WhereTop, 23000, 29000),  // 6000 long, over the end of 5
    };
    const int32_t along[] = {0, 7999, 8000, 9999, 10000, 11999, 12000, 13999, 14000, 15999, 16000, 19999,
                             20000, 22999, 23000, 25999, 26000, 28999, 29000, 32767};
    const unsigned want[] = {1, 1, 2, 2, 3, 3, 2, 2, 4, 4, 4, 4, 5, 5, 5, 5, 6, 6, 1, 1};
    Gestures g;
    assert(g.setBindings(rows, 6, 1, bit(WhereTop)));
    for (unsigned i = 0; i < sizeof(along) / sizeof(along[0]); ++i) assert(swipe(g, WhereTop, along[i]) == want[i]);
    // The same zones listed the other way round: only the tie between 5 and 6 changes.
    BindingRow reversed[6];
    for (unsigned i = 0; i < 6; ++i) reversed[i] = rows[5 - i];
    assert(g.setBindings(reversed, 6, 2, bit(WhereTop)));
    for (unsigned i = 0; i < sizeof(along) / sizeof(along[0]); ++i) {
        const unsigned tie = along[i] >= 23000 && along[i] < 26000 ? 6 : want[i];
        assert(swipe(g, WhereTop, along[i]) == tie);
    }
    // The rule is the same on a side edge, along y.
    const BindingRow side[] = {edge(1, WhereLeft, 0, 32768), edge(2, WhereLeft, 12000, 20000)};
    assert(g.setBindings(side, 2, 3, bit(WhereLeft)));
    assert(swipe(g, WhereLeft, 11999) == 1 && swipe(g, WhereLeft, 12000) == 2 && swipe(g, WhereLeft, 19999) == 2 && swipe(g, WhereLeft, 20000) == 1);
}

// The zone is chosen first, then its stages: the short zone's stages run although the
// long zone under it has a stage with less travel, and the long zone's never do.
static void theZoneThenItsStages() {
    const BindingRow rows[] = {
        edge(1, WhereBottom, 0, 32768),                   // long zone, at the slop
        edge(2, WhereBottom, 0, 32768, OutAgent, 200),    // long zone, 20 mm
        edge(3, WhereBottom, 10000, 14000, OutAgent, 300), // short zone, 30 mm only
        edge(4, WhereBottom, 20000, 24000),               // another short zone: slop, then 40 mm
        edge(5, WhereBottom, 20000, 24000, OutAgent, 400),
    };
    Gestures g;
    assert(g.setBindings(rows, 5, 1, bit(WhereBottom)));
    // In the short zone: nothing at 20 mm (rows 1 and 2 are the long zone's), row 3 at 30 mm.
    assert(swipe(g, WhereBottom, 12000, 4500) == 0 && g.counters.bindingFires == 0);
    assert(swipe(g, WhereBottom, 12000, 6000) == 3 && g.counters.bindingFires == 1);
    // Beside it the long zone: row 1 at the slop, row 2 at 20 mm.
    assert(swipe(g, WhereBottom, 5000, 1000) == 1 && swipe(g, WhereBottom, 5000, 4500) == 2);
    // In the other short zone: row 4, then row 5 at 40 mm; row 2 (20 mm, the long zone) is passed over.
    assert(swipe(g, WhereBottom, 22000, 4500) == 4);
    const uint32_t fires = g.counters.bindingFires;
    assert(swipe(g, WhereBottom, 22000, 7600) == 5 && g.counters.bindingFires == fires + 2);
}

// A zone holds the touch only inside its own band: a short zone 2 mm deep lies over a
// long one 20 mm deep, and a touch 5 mm in from the edge belongs to the long one. In
// relative mode a zone whose only stage moves the pointer does not take the touch.
static void bandAndModeDecideBeforeLength() {
    const BindingRow rows[] = {edge(1, WhereTop, 0, 32768, OutAgent, 0, 200), edge(2, WhereTop, 10000, 14000, OutAgent, 0, 20)};
    Gestures g;
    assert(g.setBindings(rows, 2, 1, bit(WhereTop)));
    const int32_t at5mm = GestureConfig::units(5000, g.config.heightUm);
    assert(swipe(g, WhereTop, 12000, 3600, 100) == 2);
    assert(swipe(g, WhereTop, 12000, 3600, at5mm) == 1);
    const BindingRow pointer[] = {edge(1, WhereTop, 0, 32768), edge(2, WhereTop, 10000, 14000, OutPointerTop)};
    Gestures r; r.wanted.mode = TouchMode::Trackpad;
    assert(r.setBindings(pointer, 2, 1, bit(WhereTop)));
    assert(swipe(r, WhereTop, 12000) == 1);
    Gestures d;
    assert(d.setBindings(pointer, 2, 1, bit(WhereTop)));
    assert(swipe(d, WhereTop, 12000) == 2);
}

// A corner keeps its precedence among any number of zones: a diagonal swipe from its box
// is the corner's, a straight one from the same start the zone's.
static void cornersComeFirst() {
    BindingRow rows[19];
    for (unsigned i = 0; i < 18; ++i) rows[i] = edge(uint8_t(i + 1), WhereTop, uint16_t(i * 1790), uint16_t(i * 1790 + 1790));
    rows[18] = BindingRow{19, BindCorner, CornerTopLeft, 1, 1, OutAgent, 0, 0, 150, 0};
    Gestures g;
    assert(g.setBindings(rows, 19, 1));
    assert(swipe(g, WhereTop, 300, 3600, 300) == 1);
    g.counters.lastBindingRow = 0;
    const uint64_t t = 900000 * ms;
    const int32_t dx = GestureConfig::units(8000, g.config.widthUm), dy = GestureConfig::units(8000, g.config.heightUm);
    g.accept(one(300, 300), t);
    g.accept(one(300 + dx, 300 + dy), t + 20 * ms);
    g.accept(Frame{}, t + 40 * ms);
    assert(g.counters.lastBindingRow == 19 && g.counters.cornerSwipes == 1);
}

// Tables whose zones do not overlap are decided as before #972. The rule before: of the
// edge's rows whose stretch holds the start, the one with the least travel. Swept along
// every edge of the two built-in tables and of a custom table shaped as the system preset.
static unsigned before972(const BindingRow *rows, unsigned count, uint8_t where, int32_t along) {
    const BindingRow *best = nullptr;
    for (unsigned i = 0; i < count; ++i) {
        const BindingRow &r = rows[i];
        if (r.kind != BindEdge || r.where != where || r.hold || along < r.from || along >= r.to) continue;
        if (!best || r.travel < best->travel) best = &r;
    }
    return best && !best->travel ? best->id : 0;
}
static void tablesWithoutOverlapAsBefore() {
    const BindingRow system[] = {
        edge(1, WhereLeft, 0, 32768), edge(2, WhereRight, 0, 32768, OutPointerRight), edge(3, WhereBottom, 0, 32768),
        edge(4, WhereTop, 0, 22938), edge(5, WhereTop, 22938, 32768),
        BindingRow{6, BindCorner, CornerTopLeft, 1, 1, OutAgent, 0, 0, 150, 0}, BindingRow{7, BindCorner, CornerTopRight, 1, 1, OutAgent, 0, 0, 150, 0},
        BindingRow{8, BindCorner, CornerBottomLeft, 1, 1, OutAgent, 0, 0, 150, 0}, BindingRow{9, BindCorner, CornerBottomRight, 1, 1, OutAgent, 0, 0, 150, 0},
        edge(10, WhereBottom, 0, 32768, OutAgent, 600), edge(11, WhereBottom, 0, 32768, OutAgent, 150, 50, 30),
    };
    struct Table { const BindingRow *rows; unsigned count; Shell shell; bool custom; };
    const Table tables[] = {
        {trackpadBindings, sizeof(trackpadBindings) / sizeof(trackpadBindings[0]), Shell::Trackpad, false},
        {windowsBindings, sizeof(windowsBindings) / sizeof(windowsBindings[0]), Shell::Windows, false},
        {system, sizeof(system) / sizeof(system[0]), Shell::Trackpad, true},
    };
    for (const Table &table : tables) {
        Gestures g; g.wanted.shell = table.shell;
        if (table.custom) assert(g.setBindings(table.rows, table.count, 1));
        unsigned swipes = 0;
        for (uint8_t where = WhereTop; where <= WhereRight; ++where) {
            for (int32_t along = 0; along <= 32767; along += along < 32700 ? 97 : 1) {
                assert(swipe(g, where, along, 1200) == before972(table.rows, table.count, where, along));
                ++swipes;
            }
        }
        assert(swipes > 1300);
    }
}

int main() {
    eighteenZonesOnAnEdge();
    tableHolds255Rows();
    overlapNeedsItsEdge();
    shorterZoneThenListOrder();
    theZoneThenItsStages();
    bandAndModeDecideBeforeLength();
    cornersComeFirst();
    tablesWithoutOverlapAsBefore();
    std::puts("edge zones tests passed");
}
