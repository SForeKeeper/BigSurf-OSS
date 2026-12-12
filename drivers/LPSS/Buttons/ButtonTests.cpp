#include "ButtonReports.hpp"
#include "ButtonCore.hpp"
#include "../GPIO/SurfaceWakeRoute.hpp"
#include <cassert>
#include <vector>
#include <cstring>
using namespace BigSurfButtons;
static void powerKeyReports() {
    using namespace BigSurfButtons;
    const PowerAction lock = PowerAction::LockScreen, native = PowerAction::NativePower;
    Reports r = reports(0, lock);
    assert(r.volume[0] == 1 && r.volume[1] == 0 && r.power[0] == 2 && r.power[1] == 0 && r.keyboard[0] == 3 && r.keyboard[1] == 0 && r.keyboard[2] == 0);
    r = reports(1, lock); // power pressed, lock mode: Ctrl+Cmd+Q, never System Power Down
    assert(r.power[1] == 0 && r.keyboard[1] == 0x09 && r.keyboard[2] == 0x14);
    r = reports(1, native);  // native power selected
    assert(r.power[1] == 1 && r.keyboard[1] == 0 && r.keyboard[2] == 0);
    r = reports(1, PowerAction::CountOnly); // counted, nothing sent
    assert(r == released());
    r = reports(6, lock); // both volume keys
    assert(r.volume[1] == 3 && r.keyboard[2] == 0 && r.power[1] == 0);
    r = reports(2, lock); assert(r.volume[1] == 1);
    r = reports(4, lock); assert(r.volume[1] == 2);
    r = reports(0, lock, true); // the chord's Cmd+Shift+3
    assert(r.keyboard[1] == 0x0a && r.keyboard[2] == 0x20 && r.volume[1] == 0);
}

static void wakePress() {
    WakePress press;
    assert(press.filter(7) == 7);
    press.begin();
    press.observe(true, 10);
    assert(press.suppressing && press.filter(7) == 6);
    press.observe(false, 20);
    press.observe(true, 45); // release bounce
    press.observe(false, 50);
    press.observe(false, 99);
    assert(press.suppressing && press.filter(1) == 0);
    press.observe(false, 100);
    assert(!press.suppressing && press.filter(7) == 7);
    press.begin(); // power already released before the first post-resume sample
    press.observe(false, 120);
    press.observe(false, 170);
    assert(!press.suppressing);
}

// The report sink double: records what PlatformButtonHID::report would send.
struct Sink {
    std::vector<BigSurfButtons::Reports> sent;
    bool fail = false;
    bool operator()(const BigSurfButtons::Reports &r) { if (fail) return false; sent.push_back(r); return true; }
};
// Volume bits of each sent report, and whether any was a screenshot tap.
static std::vector<int> volumes(const Sink &s) { std::vector<int> v; for (auto &r : s.sent) v.push_back(r.volume[1]); return v; }
static int shots(const Sink &s) { int n = 0; for (auto &r : s.sent) n += r.keyboard[2] == BigSurfButtons::screenshotKey; return n; }
static bool released(const Sink &s) { return !s.sent.empty() && s.sent.back() == BigSurfButtons::released(); }

static void volumeChord() {
    using namespace BigSurfButtons;
    const uint64_t w = VolumeChord::chordWindowMs;
    auto policy = [] { ButtonPolicy p; p.setChord(ChordAction::Screenshot); return p; };
    // Up then down inside the window: one tap, no volume bit ever sent, any release order.
    for (int order = 0; order < 2; ++order) {
        ButtonPolicy p = policy(); Sink s;
        p.update(2, 0, s); assert(s.sent.empty() && p.pending());
        p.update(6, w - 1, s);
        assert(s.sent.size() == 2 && shots(s) == 1 && s.sent[0].keyboard[1] == screenshotModifiers && released(s));
        assert(p.chord.chords == 1 && !p.pending());
        p.update(order ? 2 : 4, w + 100, s); p.update(0, w + 200, s);
        assert(s.sent.size() == 2 && volumes(s) == (std::vector<int>{0, 0}));
        // Next single press acts as volume again after its window.
        p.update(4, 1000, s); p.update(4, 1000 + w, s); p.update(0, 1100 + w, s);
        assert(volumes(s) == (std::vector<int>{0, 0, 2, 0}) && released(s) && p.chord.chords == 1);
    }
    // Down first, then up; and both settling in the same sample.
    { ButtonPolicy p = policy(); Sink s; p.update(4, 0, s); p.update(6, 40, s); p.update(0, 400, s);
      assert(shots(s) == 1 && volumes(s) == (std::vector<int>{0, 0}) && released(s)); }
    { ButtonPolicy p = policy(); Sink s; p.update(6, 0, s); p.update(2, 30, s); p.update(0, 60, s);
      assert(shots(s) == 1 && s.sent.size() == 2 && released(s)); }
    // One button held long: it is volume after the window, the other then is volume too.
    { ButtonPolicy p = policy(); Sink s;
      p.update(2, 0, s); p.update(2, w - 1, s); assert(s.sent.empty());
      p.update(2, w, s); assert(volumes(s) == (std::vector<int>{1}));
      p.update(6, 500, s); p.update(4, 600, s); p.update(0, 700, s);
      assert(volumes(s) == (std::vector<int>{1, 3, 2, 0}) && shots(s) == 0 && p.chord.chords == 0); }
    // A tap shorter than the window is still a press and release.
    { ButtonPolicy p = policy(); Sink s; p.update(4, 0, s); p.update(0, 60, s);
      assert(volumes(s) == (std::vector<int>{2, 0}) && shots(s) == 0 && !p.pending()); }
    // Bounce: release and press again inside the window restarts it; no chord, no stuck bit.
    { ButtonPolicy p = policy(); Sink s;
      p.update(2, 0, s); p.update(0, 55, s); p.update(2, 110, s); p.update(2, 110 + w - 1, s);
      assert(volumes(s) == (std::vector<int>{1, 0}) && p.pending());
      p.update(2, 110 + w, s); p.update(0, 400, s);
      assert(volumes(s) == (std::vector<int>{1, 0, 1, 0}) && released(s)); }
    // One button swaps for the other in the same sample: tap, then a new window.
    { ButtonPolicy p = policy(); Sink s; p.update(2, 0, s); p.update(4, 50, s);
      assert(volumes(s) == (std::vector<int>{1, 0}) && p.pending());
      p.update(6, 60, s); p.update(0, 300, s); assert(shots(s) == 1 && released(s)); }
    // None (the default): both bits pass through as before.
    { ButtonPolicy p; Sink s; p.update(2, 0, s); p.update(6, 10, s); p.update(0, 20, s);
      assert(volumes(s) == (std::vector<int>{1, 3, 0}) && shots(s) == 0 && p.chord.chords == 0); }
    // Switching to none while a press is held back sends it; no bit stays held.
    { ButtonPolicy p = policy(); Sink s; p.update(2, 0, s); p.setChord(ChordAction::None); p.update(2, 20, s);
      p.update(0, 30, s); assert(volumes(s) == (std::vector<int>{1, 0}) && released(s)); }
    // A failed report stops and is retried by the next sample (the driver disconnects first).
    { ButtonPolicy p; Sink s; s.fail = true; assert(!p.update(2, 0, s)); assert(s.sent.empty()); }
}

// The root domain reading double: what readHibernateArm would return.
static HibernateArm armReading = HibernateArm::Armed;
static int armReads = 0;
static HibernateArm readArm(void *) { ++armReads; return armReading; }

static void actionSwitch() {
    using namespace BigSurfButtons;
    ButtonPolicy p; Sink s;
    p.readArm = readArm; armReading = HibernateArm::Armed;
    assert(!strcmp(name(p.power), "lock-screen") && !strcmp(name(p.chordAction), "none"));
    // Unknown values and keys are refused and change nothing.
    assert(!apply(p, "PowerKeyAction", "sleep") && !apply(p, "PowerKeyAction", nullptr) && !apply(p, "PowerKeyAction", ""));
    assert(!apply(p, "VolumeChordAction", "Screenshot") && !apply(p, "Other", "none") && !apply(p, nullptr, "none"));
    assert(p.power == PowerAction::LockScreen && p.chordAction == ChordAction::None);
    p.update(1, 0, s); p.update(0, 100, s);
    assert(s.sent.size() == 2 && s.sent[0].keyboard[2] == lockKey && s.sent[0].power[1] == 0 && released(s));
    assert(apply(p, "PowerKeyAction", "native-power") && !strcmp(name(p.power), "native-power"));
    p.update(1, 200, s); p.update(0, 300, s);
    assert(s.sent.size() == 4 && s.sent[2].power[1] == 1 && s.sent[2].keyboard[2] == 0 && released(s));
    assert(apply(p, "PowerKeyAction", "count-only"));
    p.update(1, 400, s); p.update(0, 500, s); assert(s.sent.size() == 4); // counted only
    // A change while the key is held applies from the next press: no native press
    // appears under a held lock shortcut, and the shortcut is released.
    assert(apply(p, "PowerKeyAction", "lock-screen"));
    p.update(1, 600, s); assert(apply(p, "PowerKeyAction", "native-power")); p.update(1, 610, s);
    assert(s.sent.size() == 5 && s.sent[4].keyboard[2] == lockKey);
    p.update(0, 700, s); assert(s.sent.size() == 6 && released(s) && p.active == PowerAction::NativePower);
    p.update(1, 800, s); assert(s.sent.back().power[1] == 1);
    assert(apply(p, "PowerKeyAction", "count-only")); p.update(1, 810, s); p.update(0, 900, s);
    assert(released(s) && p.active == PowerAction::CountOnly);
    assert(apply(p, "VolumeChordAction", "screenshot") && p.chordAction == ChordAction::Screenshot);
    // Power and volume at once: power keeps its own report while the chord runs.
    assert(apply(p, "PowerKeyAction", "native-power"));
    size_t n = s.sent.size();
    p.update(1, 1000, s); p.update(7, 1010, s); p.update(1, 1100, s); p.update(0, 1200, s);
    assert(s.sent[n].power[1] == 1 && shots(s) == 1 && released(s));
    for (size_t i = n; i + 1 < s.sent.size(); ++i) assert(s.sent[i].power[1] == 1 && s.sent[i].volume[1] == 0);
    // clear() (disconnect) drops a held-back press and the held power key.
    p.update(2, 2000, s); p.clear(); assert(!p.pending() && !p.powerHeld && p.sent == released());
}

// #436: native-power hibernates (System Power Down) only while hibernation is
// armed; not armed or unreadable, the press is today's lock shortcut.
static void hibernateGate() {
    using namespace BigSurfButtons;
    // The root domain's pmset values: mode 25 with sleep allowed is armed.
    assert(hibernateArm(true, 25, false) == HibernateArm::Armed);
    assert(hibernateArm(true, 25, true) == HibernateArm::NotArmed);   // disablesleep 1
    assert(hibernateArm(true, 0, false) == HibernateArm::NotArmed);   // everyday hibernatemode 0
    assert(hibernateArm(true, 3, false) == HibernateArm::NotArmed);   // not the block arm sets
    assert(hibernateArm(false, 25, false) == HibernateArm::Unreadable);
    const HibernateArm all[] = {HibernateArm::Armed, HibernateArm::NotArmed, HibernateArm::Unreadable};
    for (HibernateArm a : all) {
        assert(pressAction(PowerAction::LockScreen, a) == PowerAction::LockScreen);
        assert(pressAction(PowerAction::CountOnly, a) == PowerAction::CountOnly);
        assert(pressAction(PowerAction::NativePower, a)
               == (a == HibernateArm::Armed ? PowerAction::NativePower : PowerAction::LockScreen));
    }
    for (HibernateArm a : all) {
        ButtonPolicy p; Sink s; p.readArm = readArm; armReading = a; armReads = 0;
        assert(apply(p, "PowerKeyAction", "native-power"));
        p.update(1, 0, s); p.update(1, 10, s); p.update(0, 100, s);
        assert(armReads == 1 && p.pressArm == a && s.sent.size() == 2 && released(s));
        if (a == HibernateArm::Armed) assert(s.sent[0].power[1] == 1 && s.sent[0].keyboard[2] == 0);
        else assert(s.sent[0].power[1] == 0 && s.sent[0].keyboard[2] == lockKey);
        // The reading is taken when a press starts: disarming while held keeps
        // the press, the next press follows the new reading.
        armReading = a == HibernateArm::Armed ? HibernateArm::NotArmed : HibernateArm::Armed;
        p.update(1, 200, s); p.update(0, 300, s);
        assert(armReads == 2 && (s.sent[2].power[1] == 1) == (armReading == HibernateArm::Armed));
    }
    { ButtonPolicy p; Sink s; assert(apply(p, "PowerKeyAction", "native-power")); // no reader: unreadable
      p.update(1, 0, s); p.update(0, 10, s);
      assert(p.pressArm == HibernateArm::Unreadable && s.sent[0].keyboard[2] == lockKey && s.sent[0].power[1] == 0); }
    { ButtonPolicy p; Sink s; p.readArm = readArm; armReads = 0; armReading = HibernateArm::Armed;
      p.update(1, 0, s); p.update(0, 10, s); // lock-screen does not read the state
      assert(armReads == 0 && s.sent[0].keyboard[2] == lockKey && s.sent[0].power[1] == 0); }
}

int main(){
    powerKeyReports();
    wakePress();
    volumeChord();
    actionSwitch();
    hibernateGate();
    // Synthetic ACPI GPIO revision 1 with one pin and no vendor payload.
    // The table starts at byte 23 and the source string at byte 25.
    uint8_t power[35]{};
    power[0]=0x8c;
    power[1]=sizeof(power)-3;
    power[3]=1;
    power[5]=1;
    power[7]=0x1d;
    power[14]=23;
    power[17]=25;
    power[19]=sizeof(power);
    power[23]=28;
    constexpr char source[]="\\_SB.GPI5";
    static_assert(sizeof(source)+25==sizeof(power), "ACPI source includes the NUL terminator");
    memcpy(power+25,source,sizeof(source));
    std::vector<uint8_t> bytes;
    for(unsigned i=0;i<6;i++) {
        auto p=std::vector<uint8_t>(power,power+sizeof(power));p[4]=i%2;
        p[7]=i%2?9:(i==0?0x1d:0x0d);
        if(i>=2){p[23]=i<4?27:29;p[33]='1';}
        bytes.insert(bytes.end(),p.begin(),p.end());
    }
    bytes.push_back(0x79);bytes.push_back(0);
    Resource r[3]{};assert(resources(bytes.data(),bytes.size(),r));
    assert(r[0].pin==28&&r[1].pin==27&&r[2].pin==29);
    assert(!strcmp(r[0].source,"\\_SB.GPI5")&&!strcmp(r[1].source,"\\_SB.GPI1"));
    assert(SurfacePowerWake::matches(r[0].source, r[0].pin));
    assert(!SurfacePowerWake::matches(r[1].source, r[1].pin));
    assert(!SurfacePowerWake::matches(r[0].source, 40)); // SAM
    for(size_t n=0;n<bytes.size();n++)assert(!resources(bytes.data(),n,r));
    bytes[35+23]=99;assert(!resources(bytes.data(),bytes.size(),r));bytes[35+23]=28;
    bytes[17]=0xff;assert(!resources(bytes.data(),bytes.size(),r));bytes[17]=0x19;

    // Audit tests: trailing buffer padding after EndTag (0x79).
    auto padded = bytes; padded.insert(padded.end(), {0, 0, 0, 0});
    Resource rp[3]{}; assert(resources(padded.data(), padded.size(), rp));
    assert(rp[0].pin == 28 && rp[1].pin == 27 && rp[2].pin == 29);

    // Linux soc_button_MSHW0040 takes GpioInt indices 0/2/4 only: three lone
    // descriptors are not the MSHW0040 layout and are rejected.
    auto desc=[&](unsigned pin,bool gpi1,bool io){auto p=std::vector<uint8_t>(power,power+sizeof(power));p[4]=io?1:0;p[23]=uint8_t(pin);if(gpi1)p[33]='1';return p;};
    auto pairs=[&](std::vector<std::vector<uint8_t>> three){std::vector<uint8_t> out;
        for(auto &d:three){out.insert(out.end(),d.begin(),d.end());auto io=d;io[4]=1;out.insert(out.end(),io.begin(),io.end());}
        out.push_back(0x79);out.push_back(0);return out;};
    std::vector<uint8_t> bytes3;
    for (unsigned i = 0; i < 3; ++i) {auto p=desc(i==0?28:(i==1?27:29),i>=1,false);bytes3.insert(bytes3.end(),p.begin(),p.end());}
    bytes3.push_back(0x79); bytes3.push_back(0);
    Resource r3[3]{}; assert(!resources(bytes3.data(), bytes3.size(), r3));

    // Vendor data present in a GpioConnection descriptor, paired layout.
    std::vector<uint8_t> pVendor(power, power + sizeof(power));
    pVendor[1] = 0x24; // Length 36 (+4 vendor bytes)
    pVendor[19] = sizeof(power); // vendor data offset
    pVendor[21] = 4; // vendor data length
    pVendor.insert(pVendor.end(), {0xde, 0xad, 0xbe, 0xef});
    auto bytesVen = pairs({pVendor, desc(27,true,false), desc(29,true,false)});
    Resource rVen[3]{}; assert(resources(bytesVen.data(), bytesVen.size(), rVen));
    assert(rVen[0].pin == 28 && rVen[1].pin == 27 && rVen[2].pin == 29);

    // Interspersed non-GPIO small items are skipped.
    auto six = pairs({desc(28,false,false), desc(27,true,false), desc(29,true,false)});
    std::vector<uint8_t> bytesMixed = {0x11, 0x42}; // Small item name 0x02, length 1
    bytesMixed.insert(bytesMixed.end(), six.begin(), six.end());
    Resource rMix[3]{}; assert(resources(bytesMixed.data(), bytesMixed.size(), rMix));
    assert(rMix[0].pin == 28 && rMix[1].pin == 27 && rMix[2].pin == 29);

    // Non-adjacent source offset (sourceOffset > pinOffset + 2).
    std::vector<uint8_t> pGap(power, power + sizeof(power));
    pGap[1] += 2; // length + 2
    pGap[17] += 2; // source offset + 2
    pGap.insert(pGap.begin() + 25, 2, 0); // 2 padding bytes between pin and source
    auto bytesGap = pairs({pGap, desc(27,true,false), desc(29,true,false)});
    Resource rGap[3]{}; assert(resources(bytesGap.data(), bytesGap.size(), rGap));
    assert(rGap[0].pin == 28);

    // The pin table may not start inside the 23-byte fixed GPIO descriptor header.
    std::vector<uint8_t> pShort(power, power + sizeof(power)); pShort[14] = 22;
    auto bytesShort = pairs({pShort, desc(27,true,false), desc(29,true,false)});
    Resource rShort[3]{}; assert(!resources(bytesShort.data(), bytesShort.size(), rShort));

    Debounce d;bool pressed=false;d.observe(true,0);assert(!d.settle(49,pressed));
    assert(d.settle(50,pressed)&&pressed);d.observe(false,60);d.observe(true,70);
    assert(!d.settle(120,pressed));d.observe(false,130);assert(d.settle(180,pressed)&&!pressed);
    d.observe(true,200);d.clear();assert(!d.settle(300,pressed));

    // Unchanged backstop samples must not restart a settled debounce. Otherwise
    // every idle 1 s sample schedules another burst of 10 ms polls.
    Debounce idle;
    for(uint64_t now=0;now<=60000;now+=1000) {
        idle.observe(false,now);
        assert(!idle.pending&&!idle.settle(now,pressed));
    }
    idle.observe(true,60001);assert(idle.pending&&idle.deadline==60051);
    idle.observe(true,60011);assert(idle.deadline==60051);
    assert(!idle.settle(60050,pressed));
    assert(idle.settle(60051,pressed)&&pressed&&!idle.pending);
    idle.observe(true,60061);assert(!idle.pending); // held state is already settled
    idle.observe(false,60071);assert(idle.pending&&idle.deadline==60121);
    assert(idle.settle(60121,pressed)&&!pressed&&!idle.pending);
    idle.observe(false,61121);assert(!idle.pending);
}
