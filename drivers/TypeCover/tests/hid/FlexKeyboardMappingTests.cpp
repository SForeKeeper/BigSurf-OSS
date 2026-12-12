#include "SyntheticKeyboards.hpp"
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/FlexKeyboardMapping.hpp"
#include <cassert>
#include <initializer_list>
#include <vector>
using namespace TypeCover;
// The Copilot key over Bluetooth: IOHIDEventDriver dispatches one event per
// changed element, the chord's Shift and GUI before F23, so the mapping takes
// one report's events together.
struct Sent { KeyUsage key; bool down; int index; };
static const KeyUsage kShift {kPageKeyboard, 0xe1}, kGUI {kPageKeyboard, 0xe3}, kF23 {kPageKeyboard, 0x72},
                      kOption {kPageKeyboard, 0xe6}, kF13 {kPageKeyboard, 0x68}, kC {kPageKeyboard, 0x06};
static std::vector<Sent> send(FlexKeyboardMapping &s, const KeyMapping &m, const KeyReportLayout &l, uint64_t ns,
                              std::initializer_list<FlexKeyboardMapping::KeyEvent> ev) {
    std::vector<FlexKeyboardMapping::KeyEvent> v(ev);
    std::vector<Sent> out;
    s.report(v.data(), unsigned(v.size()), m, l, ns, [&](KeyUsage u, bool d, bool, int i) { out.push_back({u, d, i}); });
    return out;
}
static bool is(const std::vector<Sent> &o, std::initializer_list<Sent> want) {
    if (o.size() != want.size()) return false;
    unsigned i = 0;
    for (const Sent &w : want) { if (o[i].key != w.key || o[i].down != w.down || o[i].index != w.index) return false; ++i; }
    return true;
}
// #883 "action": the key sends nothing and counts one action per press;
// #885 "fn": Fn (Globe) as the Apple top-case usage, which this driver
// dispatches itself (dispatchesEvents), else the key passes as sent.
static void testCopilotActionAndFn(KeyReportLayout layout) {
    const KeyUsage kAppleFnUsage {0xff, 0x03};
    RemapTable table; KeyMapping m; m.table = &table;
    FlexKeyboardMapping s;
    m.options.copilotTarget = uint8_t(copilotTargetIndex("action"));
    assert(is(send(s, m, layout, 0, {{kShift, true}, {kGUI, true}, {kF23, true}}), {}));
    assert(s.copilot.actionPresses == 1 && s.copilot.takeActions() == 1 && s.copilot.takeActions() == 0);
    assert(s.copilot.output == 0);
    // Held: IOHIDEventDriver's repeat does not run it again; the release sends nothing.
    assert(is(send(s, m, layout, 0, {{kF23, true}}), {}) && s.copilot.actionPresses == 1);
    assert(is(send(s, m, layout, 0, {{kShift, false}, {kGUI, false}, {kF23, false}}), {}) && s.count == 0);
    // The consumer form runs it too.
    const KeyUsage assistant {kPageConsumer, 0x1cb};
    assert(is(send(s, m, layout, 0, {{assistant, true}}), {}) && is(send(s, m, layout, 0, {{assistant, false}}), {}));
    assert(s.copilot.actionPresses == 2 && s.copilot.takeActions() == 1);
    // A KeyRemap entry for the key wins: it sends its key and runs nothing.
    RemapEntry e[] = {{kCopilotKey, kF13}};
    assert(table.assign(e, 1));
    assert(is(send(s, m, layout, 0, {{assistant, true}}), {{kF13, true, 0}}));
    assert(is(send(s, m, layout, 0, {{assistant, false}}), {{kF13, false, 0}}) && s.copilot.actionPresses == 2);
    table = RemapTable {};
    // Fn: the Bluetooth driver sends it; a layout that cannot leaves the key as sent.
    m.options.copilotTarget = uint8_t(copilotTargetIndex("fn"));
    layout.dispatchesEvents = false;
    assert(is(send(s, m, layout, 0, {{kF23, true}}), {{kF23, true, 0}}));
    assert(is(send(s, m, layout, 0, {{kF23, false}}), {{kF23, false, 0}}));
    layout.dispatchesEvents = true;
    assert(is(send(s, m, layout, 0, {{kShift, true}, {kGUI, true}, {kF23, true}}), {{kAppleFnUsage, true, 2}}));
    assert(s.copilot.output == 0xff0003);
    // Fn held with an arrow: the arrow passes, Fn stays down until the key is up.
    const KeyUsage left {kPageKeyboard, 0x50};
    assert(is(send(s, m, layout, 0, {{left, true}}), {{left, true, 0}}));
    assert(is(send(s, m, layout, 0, {{left, false}}), {{left, false, 0}}));
    assert(is(send(s, m, layout, 0, {{kShift, false}, {kGUI, false}, {kF23, false}}), {{kAppleFnUsage, false, 2}}));
    assert(s.count == 0 && s.copilot.actionPresses == 2);
}
static void testCopilot(const KeyReportLayout &layout) {
    const uint64_t ms = 1000000ull;
    RemapTable table; KeyMapping m; m.table = &table;
    FlexKeyboardMapping s;
    // As sent: every event passes.
    assert(is(send(s, m, layout, 0, {{kShift, true}, {kGUI, true}, {kF23, true}}),
              {{kShift, true, 0}, {kGUI, true, 1}, {kF23, true, 2}}));
    assert(is(send(s, m, layout, 0, {{kShift, false}, {kGUI, false}, {kF23, false}}),
              {{kShift, false, 0}, {kGUI, false, 1}, {kF23, false, 2}}));
    assert(s.copilot.chordPresses == 1 && s.copilot.output == 0x70072);
    // Mapped: the chord modifiers send nothing, F23 sends the target, in
    // either event order.
    m.options.copilotTarget = uint8_t(copilotTargetIndex("right-option"));
    assert(is(send(s, m, layout, 0, {{kShift, true}, {kGUI, true}, {kF23, true}}), {{kOption, true, 2}}));
    assert(is(send(s, m, layout, 0, {{kF23, false}}), {{kOption, false, 0}}));
    assert(is(send(s, m, layout, 0, {{kShift, false}, {kGUI, false}}), {}) && s.count == 0);
    assert(is(send(s, m, layout, 0, {{kF23, true}, {kGUI, true}, {kShift, true}}), {{kOption, true, 0}}));
    assert(is(send(s, m, layout, 0, {{kShift, false}, {kGUI, false}}), {}));
    assert(is(send(s, m, layout, 0, {{kF23, false}}), {{kOption, false, 0}}) && s.count == 0);
    // A user's Shift held from before stays; C while the key is held.
    assert(is(send(s, m, layout, 0, {{kShift, true}}), {{kShift, true, 0}}));
    assert(is(send(s, m, layout, 500 * ms, {{kGUI, true}, {kF23, true}}), {{kOption, true, 1}}));
    assert(is(send(s, m, layout, 510 * ms, {{kC, true}}), {{kC, true, 0}}));
    assert(is(send(s, m, layout, 520 * ms, {{kC, false}, {kGUI, false}, {kF23, false}}), {{kC, false, 0}, {kOption, false, 2}}));
    assert(is(send(s, m, layout, 600 * ms, {{kShift, false}}), {{kShift, false, 0}}) && s.count == 0);
    // Staged: Shift and GUI one report ahead are released by F23's report.
    assert(is(send(s, m, layout, 1000 * ms, {{kShift, true}, {kGUI, true}}), {{kShift, true, 0}, {kGUI, true, 1}}));
    assert(is(send(s, m, layout, 1008 * ms, {{kF23, true}}), {{kShift, false, -1}, {kGUI, false, -1}, {kOption, true, 0}}));
    assert(is(send(s, m, layout, 1100 * ms, {{kShift, false}, {kGUI, false}, {kF23, false}}), {{kOption, false, 2}}));
    assert(s.copilot.stagedPresses == 1 && s.copilot.chordPresses == 4);
    // Outside the window they are the user's.
    send(s, m, layout, 2000 * ms, {{kShift, true}, {kGUI, true}});
    assert(is(send(s, m, layout, 2100 * ms, {{kF23, true}}), {{kOption, true, 0}}));
    send(s, m, layout, 2200 * ms, {{kShift, false}, {kGUI, false}, {kF23, false}});
    assert(s.count == 0 && s.copilot.stagedPresses == 1);
    // A key target repeats like any key; a setting change while held keeps the press.
    m.options.copilotTarget = uint8_t(copilotTargetIndex("f13"));
    assert(is(send(s, m, layout, 0, {{kShift, true}, {kGUI, true}, {kF23, true}}), {{kF13, true, 2}}));
    m.options.copilotTarget = uint8_t(copilotTargetIndex("none"));
    assert(is(send(s, m, layout, 0, {{kF23, false}, {kShift, false}, {kGUI, false}}), {{kF13, false, 0}}));
    assert(is(send(s, m, layout, 0, {{kShift, true}, {kGUI, true}, {kF23, true}}), {}) && s.copilot.output == 0);
    assert(is(send(s, m, layout, 0, {{kF23, false}, {kShift, false}, {kGUI, false}}), {}) && s.count == 0);
    // The consumer form, and Bluetooth detach while held.
    m.options.copilotTarget = uint8_t(copilotTargetIndex("right-command"));
    assert(is(send(s, m, layout, 0, {{kCopilotKey, true}}), {{KeyUsage {kPageKeyboard, 0xe7}, true, 0}}));
    std::vector<Sent> out;
    s.releaseAll([&](KeyUsage u, bool d, bool) { out.push_back({u, d, 0}); });
    assert(is(out, {{KeyUsage {kPageKeyboard, 0xe7}, false, 0}}) && s.copilot.consumerPresses == 1);
}
int main() {
 const auto& descriptor = TestKeyboard::flex;
 FlexKeyboardMapping state; KeyReportLayout layout;
 assert(layout.parse(descriptor, sizeof(descriptor)));
 assert(layout.keys.present && layout.modifiers.present && layout.consumer.present && layout.fn.present);
 RemapTable table; KeyMapping m; m.table=&table; m.options.swapOptionCommand=true;
 struct E { KeyUsage key; bool down, repeat; } events[32]; unsigned n=0;
 auto emit=[&](KeyUsage u,bool d,bool r) { events[n++]={u,d,r}; };
 KeyUsage a{kPageKeyboard,0xe2}, b{kPageKeyboard,0xe3};
 state.event(a,true,m,layout,emit); assert(n==1 && events[0].key==b && events[0].down);
 m.options.swapOptionCommand=false;
 state.event(a,true,m,layout,emit); assert(n==2 && events[1].repeat && events[1].key==b);
 state.event(a,false,m,layout,emit); assert(n==3 && events[2].key==b && !events[2].down);
 RemapEntry pair[] = {{{kPageKeyboard,4},{kPageConsumer,0xe9}},{{kPageKeyboard,5},{kPageConsumer,0xe9}}};
 assert(table.assign(pair,2));
 state.event({kPageKeyboard,4},true,m,layout,emit); state.event({kPageKeyboard,5},true,m,layout,emit);
 assert(n==4 && events[3].key==KeyUsage({kPageConsumer,0xe9}));
 state.event({kPageKeyboard,4},false,m,layout,emit); assert(n==4);
 state.releaseAll(emit); assert(n==5 && !events[4].down && events[4].key==KeyUsage({kPageConsumer,0xe9}));
 state.event({kPageKeyboard,0x68},true,m,layout,emit); state.event({kPageKeyboard,0x68},false,m,layout,emit);
 assert(n==7 && events[5].down && !events[6].down);
 RemapEntry overrideSwap[] = {{{kPageKeyboard,0xe2},{kPageKeyboard,4}}};
 assert(table.assign(overrideSwap,1)); m.options.swapOptionCommand=true;
 state.event(a,true,m,layout,emit); assert(events[n-1].key==KeyUsage({kPageKeyboard,4}));
 state.event(a,false,m,layout,emit);
 RemapEntry unsupported[] = {{{kPageKeyboard,4},{kPageKeyboard,0xdd}}};
 assert(table.assign(unsupported,1));
 state.event({kPageKeyboard,4},true,m,layout,emit);
 assert(events[n-1].key==KeyUsage({kPageKeyboard,4}));
 state.releaseAll(emit);
 testCopilot(layout);
 testCopilotActionAndFn(layout);
}
