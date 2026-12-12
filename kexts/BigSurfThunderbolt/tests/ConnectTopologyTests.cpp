// #966: connectTopology() (ConnectTopology.hpp) against a model of the Lunar Lake NHI's vendor registers: the
// firmware reports ready some polls after force power, the LC mailbox reports done some polls after the valid
// bit and drops done after the valid bit is cleared, and a root port link comes up some polls after the firmware
// connected a device that tunnels PCIe. A controller in pass-through mode connects nothing until it is put in
// firmware connection manager mode: it either leaves connect topology unanswered (the Surface's dark boot, run
// 1121j) or completes it without connecting. Faults are the ones the hardware has: a controller in D3cold (all
// ones), firmware that does not come up, a mailbox that never answers, a connect topology that is not answered in
// either mode, nothing attached to tunnel, and a Type-C subsystem whose D3cold request was left set: its firmware
// does not come up until TCON withdraws it.
//
// #1041, #1057: standbyRelease() and standbyRestore() against the same model, with the IOM's Type-C port status
// words as read on the Surface (25G241, ioreg -rc BigSurfThunderbolt: 0x800000E8 with an iPad on the port, 0x28
// with nothing; the other ports 0x28, 0x68, 0). The PCI power steps the driver makes around them are recorded as
// events so that their place in each sequence is checked.
#include "../ConnectTopology.hpp"
#include <cassert>
#include <cstdio>
#include <vector>
static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while (0)
using namespace bstb;

struct Model {
    // Hardware state.
    bool present = true, attached = true, linked = false, passThrough = false;
    bool deaf = false;  // in pass-through mode connect topology is never answered
    int readyAfter = 4, doneAfter = 20, modeAfter = 3, linkAfter = 6;  // polls; negative: never
    uint32_t vsCap22 = 0, vsCap19 = 0, vsCap15 = 0;
    uint32_t vsCap16 = 0xabcd1003u;  // the largest LTR in bits 15:0; the upper half is other state
    int td3c = 0;                                       // the IOM's D3cold request; -1: no ACPI object to read
    unsigned tconCalls = 0, iomReads = 0;
    bool tconOk = true;
    bool done = false, connected = false;
    int readyPolls = 0, donePolls = 0, linkPolls = 0;
    // Trace.
    struct Event { char kind; uint8_t offset; uint32_t value; };
    std::vector<Event> events;
    unsigned operations = 0, linkReads = 0, sleptMs = 0;
    std::vector<unsigned> sleeps;

    uint32_t read(uint8_t offset) {
        ++operations;
        uint32_t value = 0;
        if (!present) value = 0xffffffffu;
        else if (offset == VendorDevice) value = 0xa8338086u;
        else if (offset == VsCap22) value = vsCap22;
        else if (offset == VsCap9) value = (vsCap22 & ForcePower) && td3c != 1 && readyAfter >= 0 && readyPolls++ >= readyAfter ? FwReady | 0x1234 : 0x1234;
        else if (offset == VsCap18) {
            const uint32_t command = vsCap19 >> CommandShift;
            const int after = command == FirmwareCmMode ? modeAfter
                            : deaf && passThrough ? -1 : doneAfter;
            if ((vsCap19 & Valid) && after >= 0 && donePolls++ >= after && !done) {
                done = true;
                if (command == FirmwareCmMode) passThrough = false;
                if (command == ConnectTopology && attached && !passThrough) connected = true;
            }
            value = done ? Done : 0;
        } else if (offset == VsCap19) value = vsCap19;
        else if (offset == VsCap16) value = vsCap16;
        else if (offset == VsCap15) value = vsCap15;
        events.push_back({'R', offset, value});
        return value;
    }
    void write(uint8_t offset, uint32_t value) {
        ++operations;
        events.push_back({'W', offset, value});
        if (!present) return;
        if (offset == VsCap22) vsCap22 = value;
        else if (offset == VsCap15) vsCap15 = value;
        else if (offset == VsCap19) {
            vsCap19 = value;
            if (!(value & Valid)) done = false;
            donePolls = 0;
        }
    }
    bool linkActive() {
        ++operations;
        ++linkReads;
        if (connected && linkAfter >= 0 && linkPolls++ >= linkAfter) linked = true;
        return linked;
    }
    int iomD3cold() {
        ++operations;
        ++iomReads;
        events.push_back({'A', 0, uint32_t(td3c)});
        return td3c;
    }
    bool exitIomD3cold() {
        ++operations;
        ++tconCalls;
        events.push_back({'T', 0, 0});
        if (tconOk) { td3c = 0; present = true; }
        return tconOk;
    }
    void sleepMs(unsigned ms) {
        sleeps.push_back(ms);
        sleptMs += ms;
    }
    NhiPciState pci;
    uint16_t pmcsr {}, command = 6, shadowCommand {};
    uint32_t barLow = 0x00800004, barHigh = 1, shadowLow {}, shadowHigh {};
    bool locked {}, coldOnSave {}, saveError {}, dropD3 {}, dropD0 {}, loseReplay {}, shadowValid {};
    bool nativeReplay = false;
    unsigned saves {}, restores {}, d0Writes {}, pciDelayMs {};
    bool lockForArbitration() { assert(!locked); locked = true; return true; }
    void unlockForArbitration() { assert(locked); locked = false; }
    uint16_t configRead16(unsigned offset) {
        assert(locked);
        return !present ? 0xffff : offset == NhiPciState::Pmcsr ? pmcsr : command;
    }
    uint32_t configRead32(unsigned offset) {
        assert(locked && (offset == 0x10 || offset == 0x14));
        return !present ? 0xffffffff : offset == 0x10 ? barLow : barHigh;
    }
    void configWrite16(unsigned offset, uint16_t value) {
        assert(locked && offset == NhiPciState::Pmcsr);
        const unsigned state = value & 3;
        events.push_back({'P', 0, state});
        if (!state) ++d0Writes;
        if (!present || (state ? dropD3 : dropD0)) return;
        pmcsr = (pmcsr & 0x8000 & ~value) | (value & 0x7fff);
        if (state == 3 && coldOnSave) { present = false; td3c = 1; }
    }
    int saveDeviceState(unsigned options) {
        assert(locked && options == bsp::StandbyPciShadowPermanent);
        ++saves;
        if (saveError) return -1;
        shadowLow = barLow;
        shadowHigh = barHigh;
        shadowCommand = command;
        shadowValid = true;
        return 0;
    }
    int restoreDeviceState(unsigned options) {
        assert(locked != nativeReplay && options == 0 && shadowValid);
        ++restores;
        if (!loseReplay) { barLow = shadowLow; barHigh = shadowHigh; command = shadowCommand; }
        return 0;  // IOPCIBridge reports success even when the internal replay failed.
    }
    void startInD3() {
        auto delay = [this](unsigned ms) { pciDelayMs += ms; };
        assert(pci.enter(*this, delay, [] { return true; }));
        events.clear();
        pciDelayMs = 0;
    }
    template<class Prepare> bool enterD3hot(Prepare prepare) {
        return pci.enter(*this, [this](unsigned ms) { pciDelayMs += ms; }, prepare);
    }
    bool enterD0() { return pci.restore(*this, [this](unsigned ms) { pciDelayMs += ms; }); }
    size_t first(char kind) const {
        for (size_t i = 0; i < events.size(); ++i) if (events[i].kind == kind) return i;
        return events.size();
    }
    std::vector<Event> writes() const {
        std::vector<Event> w;
        for (const auto &e : events) if (e.kind == 'W') w.push_back(e);
        return w;
    }
};

// The fixture uses platform port numbers. Production asks for the local pair
// lazily after checking the PCIe links.
static ReleaseReport releaseWithPorts(Model &m, const uint32_t *ports, unsigned function) {
    return standbyRelease(m, [=] { return ports ? ports + firstRouterPort(function) : nullptr; },
                          [&](auto prepare) { return m.enterD3hot(prepare); });
}

// The `count` accesses after the write that starts a wait are reads of `offset`.
static bool pollsOnly(const Model &m, size_t startWrite, uint8_t offset, size_t count) {
    size_t seen = 0, i = 0;
    for (; i < m.events.size(); ++i) if (m.events[i].kind == 'W' && seen++ == startWrite) break;
    if (i + count >= m.events.size()) return false;
    for (size_t k = 1; k <= count; ++k) if (m.events[i + k].kind != 'R' || m.events[i + k].offset != offset) return false;
    return true;
}

int main() {
    // Native resume verifies the saved aperture after the bridge returns.
    // Inject a bridge success with a lost BAR, then a successful replay.
    {
        Model m;
        m.startInD3();
        m.nativeReplay = true;
        m.barLow = 0;
        CHECK(m.pci.prepareNativeReplay(m, [&](unsigned ms) { m.sleepMs(ms); }) && !m.locked);
        m.loseReplay = true;
        CHECK(m.restoreDeviceState(0) == 0);
        m.pci.finishNativeReplay(m);
        CHECK(m.pci.restoreDue && !m.locked);
        m.loseReplay = false;
        CHECK(m.restoreDeviceState(0) == 0);
        m.pci.finishNativeReplay(m);
        CHECK(!m.pci.restoreDue && !m.locked);
    }
    // A failed preparation owes the original D3hot even if the first PMCSR
    // write is ignored. The PCI readback also preserves a pending PME.
    {
        Model m;
        m.pmcsr = 0x8100;
        m.dropD3 = true;
        const auto delay = [&](unsigned ms) { m.sleepMs(ms); };
        CHECK(!restorePreparationPower(m, 0x8103, delay) && !m.locked);
        m.dropD3 = false;
        CHECK(restorePreparationPower(m, 0x8103, delay) && m.pmcsr == 0x8103 && !m.locked);
    }
    // The firmware built the tunnel at boot (the lit boots: root port link 0x3041): nothing is written.
    {
        Model m;
        m.linked = true;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::TunnelPresent && r.linkBefore && r.linkAfter && !r.commands && !r.step);
        CHECK(m.writes().empty() && m.operations == 2 && m.sleeps.empty() && !m.iomReads);
    }
    // The controller is in D3cold: its configuration space reads all ones. One read, nothing written, and
    // the all-ones value is not taken for "ready" or "done".
    {
        Model m;
        m.present = false;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::ControllerAbsent && !r.commands && m.operations == 1 && m.writes().empty());
    }
    // No tunnel at start, the display attached: force power with the 0x22 DMA delay and the other bits of
    // VS_CAP_22 kept, connect topology (0x1F << 1 | valid = 0x3F) once the firmware is ready, the valid bit
    // cleared after done, the root port link read until it is up, force power released. No mode command.
    {
        Model m;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::Connected && r.step == 1 && r.commands == 1 && !r.linkBefore && r.linkAfter);
        const auto w = m.writes();
        CHECK(w.size() == 4);
        CHECK(w[0].offset == VsCap22 && w[0].value == 0x22000002u);
        CHECK(w[1].offset == VsCap19 && w[1].value == 0x3fu);
        CHECK(w[2].offset == VsCap19 && w[2].value == 0);
        CHECK(w[3].offset == VsCap22 && w[3].value == 0x22000000u);
        CHECK(r.vsCap22 == 0 && (r.vsCap9 & FwReady) && (r.vsCap18 & Done) && !r.modeDone);
        CHECK(r.iomD3cold == 0 && !r.iomExit && m.iomReads == 1 && !m.tconCalls);
        CHECK(r.readyMs == 4 * ReadyStepMs && r.connectMs[0] == 20 && r.linkMs == 6 * LinkStepMs);
        CHECK(r.connectDone[0] && !r.connectDone[1] && m.sleptMs == r.readyMs + r.connectMs[0] + r.linkMs);
        // Each wait reads the register that ends it and nothing else.
        CHECK(pollsOnly(m, 0, VsCap9, 5) && pollsOnly(m, 1, VsCap18, 21));
        // Budget: vendor, link, the IOM's request, VS_CAP_22 read and write; 5 ready polls; command; 21 done
        // polls; clear and its one read; 7 link reads; the release's read and write.
        CHECK(m.operations == 5 + 5 + 1 + 21 + 2 + 7 + 2 && m.linkReads == 8);
    }
    // Connected with UEFI-set force power: force power stays set, D3coldEnable stays clear, no reset prepare.
    {
        Model m;
        m.vsCap22 = 0x22000003u;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::Connected && r.step == 1);
        const auto w = m.writes();
        CHECK(w.size() == 3 && w[0].offset == VsCap22 && w[0].value == 0x22000002u && w[2].offset == VsCap19);
        CHECK((m.vsCap22 & ForcePower) && !(m.vsCap22 & D3coldEnable));
    }
    // The controller was left in pass-through mode: connect topology completes and no link follows, so the
    // firmware connection manager mode command (0x22 << 1 | valid = 0x45) and a second connect topology are sent.
    {
        Model m;
        m.passThrough = true;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::Connected && r.step == 2 && r.commands == 3 && r.modeDone && r.linkAfter);
        const auto w = m.writes();
        CHECK(w.size() == 8);
        CHECK(w[1].value == 0x3fu && w[2].value == 0 && w[3].offset == VsCap19 && w[3].value == 0x45u);
        CHECK(w[4].value == 0 && w[5].value == 0x3fu && w[6].value == 0 && w[7].offset == VsCap22);
        CHECK(r.modeMs == 3 && r.connectMs[1] == 20 && r.linkMs == 6 * LinkStepMs && !(m.vsCap22 & ForcePower));
        CHECK(r.connectDone[0] && r.connectDone[1]);
        CHECK(pollsOnly(m, 3, VsCap18, 4) && pollsOnly(m, 5, VsCap18, 21));
        CHECK(m.operations == 5 + 5 + (1 + 21 + 2) + (LinkMs / LinkStepMs + 1) + (1 + 4 + 2) + (1 + 21 + 2) + 7 + 2);
    }
    // The sleep path left the Type-C subsystem's D3cold request and the NHI's D3cold enable set: TCON is called
    // once before anything is written to the NHI, the enable bit is cleared with the force power write, and the
    // firmware then comes up and connects.
    {
        Model m;
        m.td3c = 1;
        m.vsCap22 = 0x00000001u;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::Connected && r.step == 1 && r.iomD3cold == 1 && r.iomExit && m.tconCalls == 1);
        size_t tcon = 0, firstWrite = 0;
        for (size_t i = 0; i < m.events.size(); ++i) {
            if (m.events[i].kind == 'T') tcon = i;
            if (m.events[i].kind == 'W' && !firstWrite) firstWrite = i;
        }
        CHECK(tcon && tcon < firstWrite && m.writes()[0].value == 0x22000002u && m.vsCap22 == 0x22000000u);
        CHECK(r.vsCap22 == 0x00000001u && m.operations == 6 + 5 + 1 + 21 + 2 + 7 + 2);
    }
    // The platform has no readable D3cold request (no ACPI object): TCON is not called and the operation goes on.
    {
        Model m;
        m.td3c = -1;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::Connected && r.iomD3cold == -1 && !r.iomExit && !m.tconCalls);
    }
    // The firmware never reports ready: 350 polls 3 ms apart as Linux, no command. Force power stays set and
    // D3coldEnable clear, as written before the wait.
    {
        Model m;
        m.vsCap22 = 0x22061003u;
        m.readyAfter = -1;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::FirmwareNotReady && !r.commands);
        CHECK(r.readyMs == ReadyRetries * ReadyStepMs);
        const auto w = m.writes();
        CHECK(w.size() == 1 && w[0].offset == VsCap22 && w[0].value == 0x22061002u && m.vsCap22 == 0x22061002u);
        CHECK(m.operations == 5 + ReadyRetries && pollsOnly(m, 0, VsCap9, ReadyRetries));
    }
    // Surface Lunar Lake dark boot with a display attached: force power already set with other bits of VS_CAP_22
    // (0x22061002), the firmware ready at the first poll, connect topology unanswered for its whole wait. The mode
    // command follows, is answered, and the second connect topology brings the link. VS_CAP_22 keeps force power
    // set and D3coldEnable clear while the tunnel is active; the root ports are not polled after the unanswered command.
    {
        Model m;
        m.vsCap22 = 0x22061002u;
        m.readyAfter = 0;
        m.passThrough = m.deaf = true;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::Connected && r.step == 2 && r.commands == 3 && r.linkAfter && !r.readyMs);
        CHECK(!r.connectDone[0] && r.connectMs[0] == DoneMs && r.modeDone && r.connectDone[1] && r.connectMs[1] == 20);
        const auto w = m.writes();
        CHECK(w.size() == 7 && w[0].offset == VsCap22 && w[0].value == 0x22061002u && m.vsCap22 == 0x22061002u);
        CHECK(w[1].value == 0x3fu && w[2].value == 0 && w[3].value == 0x45u && w[4].value == 0 && w[5].value == 0x3fu);
        CHECK(w[6].offset == VsCap19 && w[6].value == 0 && pollsOnly(m, 1, VsCap18, DoneMs + 1));
        // Budget: vendor, link, the IOM's request, VS_CAP_22 read and write; 1 ready poll; the unanswered command,
        // its polls and clear; the mode command, 4 polls, clear and its read; connect, 21 polls, clear and its
        // read; 7 link reads.
        CHECK(m.operations == 5 + 1 + (1 + DoneMs + 1 + 1) + (1 + 4 + 2) + (1 + 21 + 2) + 7 && m.linkReads == 8);
    }
    // The mailbox answers nothing (dark boot with UEFI pre-set VS_CAP_22 = 0x22061002 and no tunnel): connect
    // topology and the mode command each wait to their limit and nothing else is sent. VS_CAP_22 is left as the
    // firmware had it.
    {
        Model m;
        m.vsCap22 = 0x22061002u;
        m.readyAfter = 0;
        m.doneAfter = m.modeAfter = -1;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::MailboxTimeout && r.commands == 2 && !r.step && !r.modeDone && !r.connectDone[0]);
        CHECK(r.connectMs[0] == DoneMs && r.modeMs == ModeMs);
        const auto w = m.writes();
        CHECK(w.size() == 5 && w[2].value == 0 && w[3].value == 0x45u && w[4].value == 0 && m.vsCap22 == 0x22061002u);
        CHECK(m.linkReads == 1 && pollsOnly(m, 1, VsCap18, DoneMs + 1) && pollsOnly(m, 3, VsCap18, ModeMs + 1));
        CHECK(m.operations == 5 + 1 + (1 + DoneMs + 1 + 1) + (1 + ModeMs + 1 + 1));
    }
    // The mode command is answered and connect topology still is not, in either mode: "connect timeout". Force
    // power, which this operation set, stays set: no tunnel came up.
    {
        Model m;
        m.doneAfter = -1;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::ConnectTimeout && r.commands == 3 && r.modeDone && !r.connectDone[1] && !r.step);
        CHECK(r.connectMs[1] == DoneMs && m.linkReads == 1 && m.vsCap19 == 0);
        CHECK(m.vsCap22 == 0x22000002u);
    }
    // The controller answers connect topology only in firmware connection manager mode and nothing attached is in
    // Thunderbolt mode: the second connect topology completes and no link comes up.
    {
        Model m;
        m.passThrough = m.deaf = true;
        m.attached = false;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::TunnelAbsent && r.commands == 3 && r.connectDone[1] && r.linkMs == LinkMs);
        CHECK((m.vsCap22 & ForcePower) && !(m.vsCap22 & D3coldEnable));
        CHECK(m.linkReads == 1 + LinkMs / LinkStepMs + 1);
    }
    // Nothing attached is in Thunderbolt mode with UEFI pre-set ForcePower (VS_CAP_22 = 0x22061002): both connect
    // sequences complete, no link comes up, and VS_CAP_22 ends as the firmware had it, so the Type-C subsystem
    // stays powered for a device plugged in later (#1057).
    {
        Model m;
        m.vsCap22 = 0x22061002u;
        m.attached = false;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::TunnelAbsent && r.commands == 3 && r.modeDone && !r.step && !r.linkAfter);
        CHECK(r.linkMs == LinkMs && m.linkReads == 1 + 2 * (LinkMs / LinkStepMs + 1));
        const auto w = m.writes();
        CHECK(w.size() == 7 && w[0].offset == VsCap22 && w[6].offset == VsCap19 && w[6].value == 0);
        CHECK(m.vsCap22 == 0x22061002u && m.vsCap19 == 0);
        // Budget: vendor, link, the IOM's request, VS_CAP_22 read and write; 5 ready polls; three commands with
        // their clears; 21 done polls for each connect topology and 4 for the mode command; one read after each
        // clear; the two link waits.
        CHECK(m.operations == 5 + 5 + 3 * 2 + 2 * 21 + 4 + 3 + 2 * (LinkMs / LinkStepMs + 1));
    }
    // The firmware answers connect topology and does not answer the mode command: its 500 ms wait ends and
    // connect topology is not sent again.
    {
        Model m;
        m.attached = false;
        m.modeAfter = -1;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::TunnelAbsent && r.commands == 2 && !r.modeDone && r.modeMs == ModeMs);
        CHECK(r.connectDone[0]);
        const auto w = m.writes();
        CHECK(w.size() == 5 && w[3].value == 0x45u && w[4].value == 0 && m.vsCap22 == 0x22000002u);
    }
    // Done stays set after the valid bit is cleared: the clear wait ends at its limit and the link is still read.
    {
        struct Stuck : Model {
            void write(uint8_t offset, uint32_t value) {
                const bool was = done;
                Model::write(offset, value);
                done = was;
            }
        } m;
        const Report r = connectTopology(m);
        CHECK(r.result == Result::Connected && r.step == 1);
        CHECK(m.operations == 5 + 5 + 1 + 21 + 1 + (ClearMs + 1) + 7 + 2);
    }
    // Writes to debug.bigsurftb: 1 is the operation; the firmware's CMOS is written only by the two requests,
    // 0xF3 with 0 alone and 0xF4 with the byte given (set, and the value read before written back). Everything
    // else is refused, other bytes and other values for 0xF3 among them. connectTopology() itself cannot write
    // CMOS: the Model above, like the driver's Io, has no such access.
    {
        CHECK(request(1).kind == Request::Connect);
        const Request f3 = request(2), set = request(0xf401), back = request(0xf400), any = request(0xf4a5);
        CHECK(f3.kind == Request::Cmos && f3.index == 0xf3 && f3.value == 0);
        CHECK(set.kind == Request::Cmos && set.index == 0xf4 && set.value == 1);
        CHECK(back.kind == Request::Cmos && back.index == 0xf4 && back.value == 0);
        CHECK(any.kind == Request::Cmos && any.index == 0xf4 && any.value == 0xa5);
        for (int refused : {0, 3, -1, 0xf300, 0xf301, 0xf3ff, 0xf500, 0xf2ff, 0x1f401, 0xf4, 0xf3})
            CHECK(request(refused).kind == Request::Invalid);
    }
    // Root port Link Status as read on the Surface: 0x3041 with the firmware's tunnel, 0x1001 without; a port
    // in D3cold reads all ones and has no link.
    CHECK(linkUp(0x3041) && !linkUp(0x1001) && !linkUp(0xffff));

    // TcssSsdt assigns IOM words 0/1 to this NHI. Word 2 on an AC-powered Surface
    // reads 0x80000068 even when both external ports are empty (ioreg, 25G241).
    const PepdIomDpOff clearedDpOff {};
    const uint32_t idle[4] = {0x28, 0x28, 0x80000068u, 0};
    {
        Model m;
        m.vsCap22 = 0x22061002u;
        auto out = releaseWithPorts(m, idle, 2);
        CHECK(out.enteredD3 && out.kept == Kept::None && m.saves == 1);
        const auto writes = m.writes();
        CHECK(writes.size() == 1 && writes[0].offset == VsCap22 && writes[0].value == 0x22061001u);
        CHECK(m.operations == 4 && m.pciDelayMs == 10 && m.events.back().kind == 'P');
    }
    // ioreg -rc BigSurfThunderbolt and the IOUSB plane on 25G241: both the USB LAN
    // adapter and the iPad are on the PCH xHCI, with both PCIe tunnel links down.
    {
        const uint32_t usb[4] = {0x80000928u, 0x800000e8u, 0x80000068u, 0};
        Model m;
        StandbyState state;
        m.vsCap22 = 0x22061002u;
        auto release = [&] { return releaseWithPorts(m, usb, 2); };
        auto restore = [&] { return standbyRestore(m, clearedDpOff, [&] { return m.enterD0(); }).ready; };
        state.apply(1, release, restore);
        CHECK(state.held && state.releases == 1 && state.kept == 0 && m.pci.pmcsr == 3);
        CHECK(m.vsCap22 == 0x22061001u && m.operations == 4 && m.saves == 1);
        state.apply(2, release, restore);
        CHECK(!state.held && state.restores == 1 && m.restores == 1 && m.pci.pmcsr == 0);
        CHECK(m.vsCap22 == 0x22061002u && m.vsCap15 == 0x10031003u);
    }
    // Each NHI sees only its two ports. A downstream router with no PCIe tunnel
    // and a DP tunnel with Thunderbolt-sourced HPD each require the local NHI.
    for (unsigned port = 0; port < 4; ++port) {
        for (uint32_t word : {0x800001c0u, 0x80000340u, 0x80005140u, 0x80004140u, 0x80000068u, 0xffffffffu}) {
            Model m;
            uint32_t ports[4] = {};
            ports[port] = word;
            const auto hold = releaseWithPorts(m, ports, port < 2 ? 2 : 3);
            const Kept expected = word == 0xffffffffu ? Kept::PortsUnread :
                                  word == 0x80000068u ? Kept::UnknownMode :
                                  (word & (1u << 14)) ? Kept::Tunnel : Kept::ThunderboltDevice;
            CHECK(hold.kept == expected && !hold.forceCleared && !m.saves);
            CHECK(m.writes().empty() && m.operations == 1);
            const auto other = releaseWithPorts(m, ports, port < 2 ? 3 : 2);
            CHECK(other.kept == Kept::None && other.enteredD3 && m.saves == 1);
        }
    }
    // Plain USB Alt Mode, native DP/DP+USB with HPD high and stale activity on a disconnected port do not identify a tunnel.
    for (uint32_t word : {0x80000300u, 0x80001140u, 0x80001180u, 0x000051c0u}) {
        Model m;
        const uint32_t ports[4] = {word, 0, 0, 0};
        const auto r = releaseWithPorts(m, ports, 2);
        CHECK(r.kept == Kept::None && r.enteredD3 && m.operations == 4);
    }
    // A tunnel exists (a root port has a link): the power is kept whatever the port words say, and they are not
    // needed for it.
    {
        Model m;
        m.linked = true;
        m.vsCap22 = 0x22061002u;
        const ReleaseReport r = standbyRelease(m, []() -> const uint32_t * { assert(false); return nullptr; },
                                              [&](auto prepare) { return m.enterD3hot(prepare); });
        CHECK(!r.forceCleared && r.kept == Kept::Tunnel && m.writes().empty() && m.first('P') == m.events.size());
        CHECK(m.operations == 1);
    }
    // The IOM's port status could not be read (no \IOMB in the tables): whether something is attached is unknown,
    // so the power is kept.
    {
        Model m;
        m.vsCap22 = 0x22061002u;
        const ReleaseReport r = releaseWithPorts(m, nullptr, 2);
        CHECK(!r.forceCleared && r.kept == Kept::PortsUnread && m.writes().empty() && m.first('P') == m.events.size());
    }
    // The firmware may finish negotiating a dock while IOPCIFamily saves the
    // NHI. A Thunderbolt mode or DP HPD source on return vetoes both power writes.
    for (uint32_t negotiated : {0x800001c0u, 0x80000340u, 0x80004140u}) {
        Model m;
        const uint32_t usb[] = {0x80000928u, 0x800000e8u};
        const uint32_t dock[] = {negotiated, 0x800000e8u};
        const auto r = standbyRelease(m, [&] { return m.saves ? dock : usb; },
                                      [&](auto prepare) { return m.enterD3hot(prepare); });
        CHECK(r.kept != Kept::None && !r.forceCleared && !m.pci.restoreDue);
        CHECK(m.saves == 1 && m.writes().empty() && m.first('P') == m.events.size());
    }
    // A failed bridge snapshot leaves the NHI powered. A D3 write lost after
    // removing ForcePower still owes a firmware resume, even if PCI remained in D0.
    {
        Model m;
        StandbyState state;
        m.saveError = true;
        auto release = [&] { return releaseWithPorts(m, idle, 2); };
        auto restore = [&] { return standbyRestore(m, clearedDpOff, [&] { return m.enterD0(); }).ready; };
        state.apply(1, release, restore);
        CHECK(state.failedEntry && !state.held && !m.pci.restoreDue && m.writes().empty());
        state.apply(1, release, restore);
        CHECK(m.saves == 1);
        m.saveError = false;
        m.dropD3 = true;
        state.apply(3, release, restore);
        CHECK(!state.held && !m.pci.restoreDue && state.failedEntry && m.restores == 1);
        CHECK(!state.releases && !state.restores && (m.vsCap22 & ForcePower));
        m.dropD3 = false;
        state.apply(5, release, restore);
        state.apply(6, release, restore);
        CHECK(!state.held && state.releases == 1 && state.restores == 1);
    }
    // A wake must run the saved PCI restore from all three observed hardware states:
    // D0 after a bridge reset, D3hot, or D3cold until the shared rail returns.
    for (uint16_t wakePmcsr : {0, 3, 0xffff}) {
        Model m;
        StandbyState state;
        m.coldOnSave = wakePmcsr == 0xffff;
        auto release = [&] { return releaseWithPorts(m, idle, 2); };
        auto restore = [&] { return standbyRestore(m, clearedDpOff, [&] { return m.enterD0(); }).ready; };
        state.apply(1, release, restore);
        CHECK(state.held && state.releases == 1 && !m.restores && m.pci.restoreDue);
        CHECK(m.pci.pmcsr == (m.coldOnSave ? 0xffff : 3));
        if (!m.coldOnSave) m.pmcsr = wakePmcsr;
        CHECK(state.resume(restore) && m.restores == 1 && !m.pci.restoreDue);
        CHECK(!state.held && state.restores == 1 && m.vsCap15 == 0x10031003u);
        CHECK(m.tconCalls == unsigned(m.coldOnSave));
    }
    // An interval ends after a release: the IOM's D3cold request reads clear, the NHI is brought to D0 before any
    // of its registers is written, force power is set with the 0x22 DMA delay and D3coldEnable cleared, the
    // firmware is ready after 4 polls, and the LTR is the controller's largest value for snoop and no-snoop.
    {
        Model m;
        m.startInD3();
        m.vsCap22 = 0x22061001u;
        const RestoreReport r = standbyRestore(m, clearedDpOff, [&] {return m.enterD0();});
        CHECK(r.present && r.ready && r.readyMs == 4 * ReadyStepMs && r.vsCap22 == 0x22061001u);
        CHECK(r.iomD3cold == 0 && !r.iomExit && !m.tconCalls && (r.vsCap9 & FwReady));
        const auto w = m.writes();
        CHECK(w.size() == 2 && w[0].offset == VsCap22 && w[0].value == 0x22061002u);
        CHECK(w[1].offset == VsCap15 && w[1].value == 0x10031003u && r.ltr == 0x10031003u && m.vsCap15 == 0x10031003u);
        CHECK(m.first('A') < m.first('P') && m.first('P') < m.first('R') && m.events[m.first('P')].value == 0);
        // Budget: the IOM request, VS_CAP_22 read/write, five ready polls, and LTR read/write.
        CHECK(m.operations == 1 + 2 + 5 + 2 && pollsOnly(m, 0, VsCap9, 5) && m.sleptMs == r.readyMs);
    }
    // The interval left the Type-C subsystem's D3cold request set: TCON withdraws it before the NHI is brought to
    // D0, and the firmware, which stays down while the request stands, then comes up.
    {
        Model m;
        m.startInD3();
        m.vsCap22 = 0x22061001u;
        m.td3c = 1;
        const RestoreReport r = standbyRestore(m, clearedDpOff, [&] {return m.enterD0();});
        CHECK(r.present && r.ready && r.iomD3cold == 1 && r.iomExit && m.tconCalls == 1);
        CHECK(m.first('T') < m.first('P') && m.first('P') < m.first('W') && m.vsCap22 == 0x22061002u);
    }
    // ACPI failed to withdraw the shared rail's D3cold request. Do not touch PCI until its
    // upstream power resource has been restored.
    {
        Model m;
        m.startInD3();
        m.td3c = 1;
        m.tconOk = false;
        const RestoreReport refused = standbyRestore(m, clearedDpOff, [&] {return m.enterD0();});
        CHECK(!refused.iomExit && !refused.d0 && m.first('P') == m.events.size() && m.writes().empty());
    }
    // A PCI bridge can refuse D0 with the vendor ID still readable in D3hot. The resume
    // must stop before writing any firmware register and can complete on the next wake.
    {
        Model m;
        m.startInD3();
        m.dropD0 = true;
        const RestoreReport refused = standbyRestore(m, clearedDpOff, [&] {return m.enterD0();});
        CHECK(!refused.ready && !refused.d0 && m.operations == 1 && m.writes().empty());
        m.dropD0 = false;
        const RestoreReport retried = standbyRestore(m, clearedDpOff, [&] {return m.enterD0();});
        CHECK(retried.d0 && retried.ready && m.vsCap15 == retried.ltr);
        CHECK(m.d0Writes == 2 && m.restores == 1 && !m.pci.restoreDue);
    }
    // After rail loss, D0 succeeds but the bridge silently skips BAR replay.
    // A permanent snapshot must survive for another replay, even in physical D0.
    {
        Model m;
        m.pmcsr = 0x8108;
        m.startInD3();
        CHECK(m.pmcsr == 0x810b && m.pci.entryPmcsr == 0x810b);
        m.barHigh = 0;
        m.loseReplay = true;
        CHECK(!standbyRestore(m, clearedDpOff, [&] { return m.enterD0(); }).ready);
        CHECK(m.pci.restoreDue && m.pmcsr == 0x8108 && m.writes().empty());
        m.loseReplay = false;
        CHECK(standbyRestore(m, clearedDpOff, [&] { return m.enterD0(); }).ready);
        CHECK(m.barHigh == 1 && m.restores == 2 && m.d0Writes == 1 && !m.pci.restoreDue);
    }
    // The NHI is in D3cold when the interval ends (its configuration space reads all ones): nothing is written,
    // and all ones is not taken for "ready".
    {
        Model m;
        m.startInD3();
        m.present = false;
        const RestoreReport r = standbyRestore(m, clearedDpOff, [&] {return m.enterD0();});
        CHECK(!r.present && !r.ready && m.writes().empty() && m.operations == 1 && !r.d0 && m.pci.restoreDue);
    }
    // The firmware does not come up after the interval: 350 polls 3 ms apart, force power stays set, and the LTR
    // is not written.
    {
        Model m;
        m.startInD3();
        m.vsCap22 = 0x22061001u;
        m.readyAfter = -1;
        const RestoreReport r = standbyRestore(m, clearedDpOff, [&] {return m.enterD0();});
        CHECK(r.present && !r.ready && r.readyMs == ReadyRetries * ReadyStepMs && !r.ltr && !m.vsCap15);
        CHECK(m.writes().size() == 1 && m.vsCap22 == 0x22061002u && m.operations == 3 + ReadyRetries);
    }
    // Two intervals in a row with nothing attached: each release finds VS_CAP_22 as the return before it wrote
    // it, and each return finds it as the release wrote it.
    {
        Model m;
        m.vsCap22 = 0x22061002u;
        for (unsigned interval = 0; interval < 2; ++interval) {
            const ReleaseReport out = releaseWithPorts(m, idle, 2);
            CHECK(out.enteredD3 && out.vsCap22 == 0x22061002u && m.vsCap22 == 0x22061001u);
            m.readyPolls = 0;
            const RestoreReport back = standbyRestore(m, clearedDpOff, [&] {return m.enterD0();});
            CHECK(back.present && back.ready && back.vsCap22 == 0x22061001u && m.vsCap22 == 0x22061002u);
        }
    }
    // DSDT PEPD._DSM Intel functions 5 and 6 (#1052): PepdIomDpOff checks TXHC, TDM0._STA == 0x0f and SCME == 0
    // (with ElseIf TDM1 fallback), rejects all-ones IOM reads before writing and on readback, retains ownership if
    // readback fails after writing DPOF, and withdraws TD3C via TCON on exit before clearing DPOF when the IOM rail
    // is down.
    {
        CHECK(iomSwConfigDpOff(0x00018000u, true) == 0x00038000u);
        CHECK(iomSwConfigDpOff(0x00038000u, false) == 0x00018000u);
        struct FakeDpIo {
            bool txhc = true, tdm0 = true, tdm1 = true, failReadAfterWrite = false;
            bool railDown = false;
            uint64_t sta0 = 0x0f, scme0 = 0, sta1 = 0x0f, scme1 = 0;
            uint32_t reg = 0x00008004u;
            unsigned writes = 0;
            bool txhcPresent() const { return txhc; }
            bool tdmPresent(unsigned idx) const { return idx == 0 ? tdm0 : tdm1; }
            bool tdmSta(unsigned idx, uint64_t &out) const { out = idx == 0 ? sta0 : sta1; return true; }
            bool tdmScme(unsigned idx, uint64_t &out) const { out = idx == 0 ? scme0 : scme1; return true; }
            bool readSwConfig1(uint32_t &out) {
                if (railDown) { out = 0xffffffffu; return true; }
                out = reg;
                return true;
            }
            bool writeSwConfig1(uint32_t v) {
                if (railDown) return true;
                ++writes;
                reg = v;
                if (failReadAfterWrite) { failReadAfterWrite = false; railDown = true; }
                return true;
            }
        };
        // Normal SCME == 0 entry and exit, preserving TD3C/other bits.
        {
            FakeDpIo io;
            PepdIomDpOff dp;
            CHECK(dp.enter(io) && dp.held && dp.lastSet && (io.reg & IomDpOff) && (io.reg & 0x8004u) == 0x8004u);
            // TD3C is requested (bit 15), but the IOM answers. An early bridge wake
            // must wait for the clear. The peer resume then runs TCON before PCI D0.
            Model m;
            m.startInD3();
            m.td3c = 1;
            CHECK(!standbyRestore(m, dp, [&] { return m.enterD0(); }).ready);
            CHECK(m.events.empty() && m.pci.restoreDue);
            CHECK(dp.leave(io) && !dp.held && dp.lastCleared && io.reg == 0x00008004u);
            CHECK(standbyRestore(m, dp, [&] { return m.enterD0(); }).ready);
            CHECK(m.tconCalls == 1 && m.first('T') < m.first('P') && m.first('P') < m.first('W'));
        }
        // SCME == 1 or TDM0._STA != 0x0f skips setting DPOF without error (matching DSDT If predicates).
        {
            FakeDpIo io;
            PepdIomDpOff dp;
            io.scme0 = 1;
            CHECK(dp.enter(io) && !dp.held && !dp.lastSet && io.writes == 0);
            io.scme0 = 0;
            io.sta0 = 0;
            CHECK(dp.enter(io) && !dp.held && !dp.lastSet && io.writes == 0);
            // ElseIf TDM1 branch when TDM0 is absent.
            io.tdm0 = false;
            CHECK(dp.enter(io) && dp.held && dp.lastSet && (io.reg & IomDpOff));
        }
        // All-ones IOM read before entry write is rejected without asserting ownership or writing.
        {
            FakeDpIo io;
            PepdIomDpOff dp;
            io.railDown = true;
            CHECK(!dp.enter(io) && !dp.held && !dp.lastSet && io.writes == 0);
        }
        // Failed/all-ones readback after writing DPOF = 1 reports failure while keeping ownership (`held = true`),
        // and teardown must wait until the IOM independently becomes accessible again.
        {
            FakeDpIo io;
            PepdIomDpOff dp;
            io.failReadAfterWrite = true;
            CHECK(!dp.enter(io) && dp.held && !dp.lastSet && (io.reg & IomDpOff));
            CHECK(!dp.leave(io) && dp.held && !dp.lastCleared && (io.reg & IomDpOff));
            Model m;
            m.startInD3();
            StandbyState state;
            state.held = state.enteredD3 = true;
            const auto terminate = [&] {
                return finishTermination(state, dp, m.pci, [&] { return dp.leave(io); },
                    [&] { return standbyRestore(m, dp, [&] { return m.enterD0(); }).ready; },
                    [&] { return m.enterD0(); });
            };
            CHECK(!terminate() && dp.held && state.held && m.pci.restoreDue && m.events.empty());
            io.railDown = false;
            m.dropD0 = true;
            CHECK(!terminate() && !dp.held && dp.lastCleared && !(io.reg & IomDpOff));
            CHECK(state.held && m.pci.restoreDue && m.writes().empty());
            m.dropD0 = false;
            CHECK(terminate() && !state.held && !m.pci.restoreDue && state.restores == 1);
            CHECK(m.d0Writes == 2 && m.restores == 1 && m.vsCap15 == 0x10031003u);
        }
    }
    // System-sleep S0ix path (#1052): icl_nhi_suspend_noirq -> icl_nhi_suspend without driver-managed D3hot.
    {
        // Idle (empty or USB-only ports): clears ForcePower, sets D3coldEnable, resumes via standbyRestore.
        Model m;
        m.vsCap22 = 0x22061002u;  // ForcePower set
        const uint32_t usbOnly[2] = {0x800000e8u, 0x28u};
        SystemSleepState sys;
        ReleaseReport rel {};
        CHECK(sys.suspend([&] {
            rel = systemSleepSuspend(m, [&]() -> const uint32_t * { return usbOnly; });
            return rel;
        }));
        CHECK(sys.suspended && sys.forceCleared && sys.suspends == 1 && sys.kept == 0);
        CHECK(rel.kept == Kept::None && rel.forceCleared && !rel.enteredD3);
        CHECK((m.vsCap22 & ForcePower) == 0 && (m.vsCap22 & D3coldEnable) != 0);
        CHECK(!m.pci.restoreDue && m.first('P') == m.events.size());
        // Duplicate suspend while suspended is a no-op.
        CHECK(!sys.suspend([&] { return systemSleepSuspend(m, [&]() -> const uint32_t * { return usbOnly; }); }));
        // Resume restores ForcePower and LTR (assuming IOPCIDevice returned PMCSR to D0).
        PepdIomDpOff dp;
        RestoreReport res {};
        CHECK(sys.resume([&] {
            res = standbyRestore(m, dp, [&] { return true; });
            return res.ready;
        }));
        CHECK(!sys.suspended && !sys.forceCleared && sys.resumes == 1);
        CHECK(res.ready && (m.vsCap22 & ForcePower) != 0 && (m.vsCap22 & D3coldEnable) == 0);
        CHECK(m.vsCap15 == 0x10031003u);

        // Active tunnel: keeps ForcePower and skips firmware restore on wake.
        Model active;
        active.vsCap22 = 0x22061002u;
        active.linked = true;
        SystemSleepState sysActive;
        ReleaseReport activeRel {};
        CHECK(!sysActive.suspend([&] {
            activeRel = systemSleepSuspend(active, [&]() -> const uint32_t * { return usbOnly; });
            return activeRel;
        }));
        CHECK(sysActive.suspended && !sysActive.forceCleared && sysActive.suspends == 0 && sysActive.kept == 1);
        CHECK(activeRel.kept == Kept::Tunnel && (active.vsCap22 & ForcePower) != 0);
        bool restoreCalled = false;
        CHECK(sysActive.resume([&] { restoreCalled = true; return true; }));
        CHECK(!restoreCalled && !sysActive.suspended && sysActive.resumes == 0);
    }
    std::printf("ConnectTopologyTests: %u checks\n", checks);
    return 0;
}
