// SPDX-License-Identifier: BSD-3-Clause
// Register semantics cross-checked against Linux pinctrl-intel.c (Intel, GPL-2.0).
#pragma once
#include <stdint.h>
#include "SurfaceTouchRoute.hpp"
namespace Lunar {
struct Group { uint32_t count, offset; };
struct Topology {
    uint32_t own, lock, host, status, enable, stride, count;
    Group groups[8];
    bool valid(uint32_t bytes, uint32_t revision, uint32_t padbar) const {
        if (!count || count > 8 || stride != 16 || revision == 0xffff || !revision ||
            !padbar || (padbar & 3)) return false;
        uint32_t regs[] = {own,lock,host,status,enable};
        for (unsigned i=0;i<5;i++) {
            uint32_t span = i==0 ? 1024 : (i==1 ? count*8 : count*4);
            if (!regs[i] || (regs[i]&3) || regs[i]>bytes || span>bytes-regs[i]) return false;
        }
        // Writable register banks must not alias one another or pad registers.
        uint32_t writable[]={host,status,enable};
        for(unsigned i=0;i<3;i++) for(unsigned j=0;j<i;j++)
            if(writable[i]<writable[j]+count*4 && writable[j]<writable[i]+count*4) return false;
        for (unsigned i=0;i<count;i++) {
            const Group &g=groups[i];
            if (!g.count || g.count>32 || (g.offset&3) || g.offset<padbar ||
                g.offset>bytes || g.count*stride>bytes-g.offset) return false;
            for(unsigned j=0;j<3;j++)
                if(g.offset<writable[j]+count*4 && writable[j]<g.offset+g.count*stride) return false;
            for(unsigned j=0;j<i;j++)
                if(g.offset<groups[j].offset+groups[j].count*stride &&
                   groups[j].offset<g.offset+g.count*stride) return false;
        }
        return true;
    }
    bool locate(int pin, unsigned &group, unsigned &bit) const {
        if(pin<0) return false;
        for(group=0;group<count;group++) {
            if(unsigned(pin)<groups[group].count) {bit=unsigned(pin); return true;}
            pin-=groups[group].count;
        }
        return false;
    }
    uint32_t ownership(unsigned group, unsigned bit, uint32_t revision, uint32_t &mask) const {
        if(revision>=0x110) {
            unsigned pad=bit; for(unsigned i=0;i<group;i++) pad+=groups[i].count;
            mask=7; return own+pad*4;
        }
        unsigned words=0; for(unsigned i=0;i<group;i++) words+=(groups[i].count+7)/8;
        mask=15u<<((bit%8)*4); return own+(words+bit/8)*4;
    }
    uint32_t validMask(unsigned g) const { return groups[g].count==32 ? ~0u : (1u<<groups[g].count)-1; }
};
struct SavedInterrupt {
    uint32_t pad[3]{}, rawPad0=0, rawHost=0, rawOwn=0, rawLock=0;
    bool host=false, enabled=false, valid=false;
};
// Kept independently of Client::saved (the working PM image), including after
// unregister while asleep. Pending originals block a new registration.
struct DirectInterrupt {
    SavedInterrupt original{}, installed{};
    bool pending=false, released=false;
};
enum class DirectResult { success, invalid, capture, mask, ownership, configuration };
template<class MMIO> class Registers {
public:
    Topology t; MMIO &io; uint32_t revision;
    Registers(const Topology &topology, MMIO &mmio, uint32_t rev):t(topology),io(mmio),revision(rev) {}
    bool accessible() {return revision&&revision!=0xffff&&(io.read(0)>>16)==revision;}
    bool usable(int pin) {
        unsigned g,b; if(!t.locate(pin,g,b)||!accessible()) return false;
        uint32_t mask; auto offset=t.ownership(g,b,revision,mask);
        return !(io.read(offset)&mask) && !(io.read(t.lock+g*8)&(1u<<b));
    }
    bool driverOwned(int pin) {
        unsigned g,b; if(!t.locate(pin,g,b)||!usable(pin)) return false;
        const uint32_t host=io.read(t.host+g*4);
        return host!=0xffffffffu && (host&(1u<<b));
    }
    bool input(int pin, bool &high) {
        unsigned g,b;
        if (!t.locate(pin,g,b) || !usable(pin)) return false;
        uint32_t value=io.read(t.groups[g].offset+b*t.stride);
        if (value & ((15u<<10)|(7u<<17)|(1u<<9))) return false;
        high=bool(value & (1u<<1)); return true;
    }
    bool wakePending(int pin, uint32_t &status) {
        unsigned group, bit;
        if (!t.locate(pin, group, bit)) return false;
        status = io.read(t.status + group * 4);
        return status != 0xffffffffu && (status & (1u << bit));
    }
    bool mask(int pin,bool enabled) {
        unsigned g,b; if(!t.locate(pin,g,b)||!usable(pin)) return false;
        auto offset=t.enable+g*4; uint32_t value=io.read(offset);
        if(value==0xffffffffu) return false;
        io.write(offset,enabled ? value|(1u<<b) : value&~(1u<<b));
        value=io.read(offset);
        return value!=0xffffffffu && bool(value&(1u<<b))==enabled;
    }
    bool configure(int pin,unsigned type) {
        unsigned g,b; if(!t.locate(pin,g,b)||!usable(pin)||!type||type>8||type==5||type==6||type==7) return false;
        // Ordinary GPIO configuration never takes a pad out of ACPI mode.
        // The separately authorized Surface direct-IRQ path below is the only
        // ownership transition; it folds the removed APIC polarity into GPIO.
        uint32_t offset=t.groups[g].offset+b*t.stride, value=io.read(offset);
        const uint32_t host=io.read(t.host+g*4);
        if(host==0xffffffffu || !(host&(1u<<b)) || value==0xffffffffu) return false;
        // Put pad into GPIO mode (clear PMODE bits 13:10), disable TX buffer (bit 8),
        // enable RX buffer (clear bit 9), and clear IOxAPIC/SCI/SMI/NMI routing (bits 20:17),
        // matching Linux intel_gpio_set_gpio_mode (drivers/pinctrl/intel/pinctrl-intel.c).
        value &= ~((3u<<25)|(1u<<23)|(15u<<17)|(15u<<10)|(1u<<9));
        value |= (1u<<8);
        if(type==3) value|=3u<<25;
        else if(type<3) value|=1u<<25;
        if(type==2||type==8) value|=1u<<23;
        io.write(offset,value);
        const uint32_t readback=io.read(offset);
        return readback!=0xffffffffu && !((readback^value)&~(1u<<1));
    }
    bool capture(int pin, SavedInterrupt &saved) {
        unsigned g,b; saved.valid=false;
        if(!t.locate(pin,g,b)||!usable(pin)) return false;
        uint32_t offset=t.groups[g].offset+b*t.stride;
        for(unsigned i=0;i<3;i++) {
            saved.pad[i]=io.read(offset+i*4);
            if(saved.pad[i]==0xffffffffu) return false;
        }
        saved.rawPad0=saved.pad[0];
        saved.pad[0]&=~(1u<<1); // RX state is read-only, not configuration.
        const uint32_t host=io.read(t.host+g*4), enable=io.read(t.enable+g*4);
        if(host==0xffffffffu||enable==0xffffffffu) return false;
        uint32_t ownershipMask; const uint32_t ownershipOffset=t.ownership(g,b,revision,ownershipMask);
        saved.rawHost=host; saved.rawOwn=io.read(ownershipOffset); saved.rawLock=io.read(t.lock+g*8);
        if((saved.rawOwn&ownershipMask)||(saved.rawLock&(1u<<b))) return false;
        saved.host=bool(host&(1u<<b)); saved.enabled=bool(enable&(1u<<b)); saved.valid=true;
        return true;
    }
    bool restore(int pin,const SavedInterrupt &saved) {
        unsigned g,b; SavedInterrupt current;
        if(!saved.valid||!saved.host||!t.locate(pin,g,b)||!capture(pin,current)||!current.host) return false;
        // PM restores only an already driver-owned pad. Ownership loss is not
        // permission for another implicit ACPI takeover.
        if(!mask(pin,false)) return false;
        uint32_t offset=t.groups[g].offset+b*t.stride;
        for(unsigned i=0;i<3;i++) {
            if(!driverOwned(pin)) return false;
            if(current.pad[i]!=saved.pad[i]) io.write(offset+i*4,saved.pad[i]);
            uint32_t value=io.read(offset+i*4);
            if(value==0xffffffffu || ((value^saved.pad[i])&(i?~0u:~(1u<<1)))) return false;
        }
        return true;
    }
    bool restoreDirect(int pin,DirectInterrupt &state) {
        if(!state.pending) return true;
        unsigned g,b; SavedInterrupt current;
        if(pin!=int(SurfaceTouchRoute::pin)||!state.original.valid||!t.locate(pin,g,b)||!capture(pin,current)) return false;
        bool original=current.host==state.original.host;
        for(unsigned i=0;i<3;i++) original=original&&current.pad[i]==state.original.pad[i];
        if(original) {
            // An ignored ownership write, or firmware already restored the pin.
            if(current.enabled!=state.original.enabled&&!mask(pin,state.original.enabled)) return false;
            state={}; return true;
        }
        if(!current.host) return false; // Never reacquire ownership to undo a takeover.
        // Stop our delivery even if firmware changed a pad field. Do not restore
        // that changed field, but do not leave an orphaned GPIO IRQ enabled.
        if(!mask(pin,false)) return false;
        for(unsigned i=0;i<3;i++)
            if(current.pad[i]!=state.original.pad[i]&&current.pad[i]!=state.installed.pad[i]) return false;
        uint32_t offset=t.groups[g].offset+b*t.stride;
        // Every field must still be one of our pre/post values. Rollback also
        // handles an ignored or partial setup write without clobbering firmware.
        for(unsigned i=0;i<3;i++) {
            if(!driverOwned(pin)) return false;
            uint32_t value=io.read(offset+i*4), normalized=value&(i?~0u:~(1u<<1));
            if(value==0xffffffffu || (normalized!=state.original.pad[i]&&normalized!=state.installed.pad[i])) return false;
            if(normalized!=state.original.pad[i]) io.write(offset+i*4,state.original.pad[i]);
            value=io.read(offset+i*4);
            if(value==0xffffffffu || ((value^state.original.pad[i])&(i?~0u:~(1u<<1)))) return false;
        }
        if(!usable(pin)) return false;
        acknowledge(g,1u<<b);
        offset=t.host+g*4; uint32_t host=io.read(offset);
        if(host==0xffffffffu||!(host&(1u<<b))) return false;
        io.write(offset,host&~(1u<<b));
        host=io.read(offset);
        if(host==0xffffffffu||(host&(1u<<b))) return false;
        if(!mask(pin,state.original.enabled)) return false;
        state={}; return true;
    }
    bool installedDirect(int pin,const DirectInterrupt &state) {
        SavedInterrupt current;
        if(!state.pending||state.released||!capture(pin,current)||!current.host) return false;
        for(unsigned i=0;i<3;i++) if(current.pad[i]!=state.installed.pad[i]) return false;
        return true;
    }
    // The takeover writes of takeDirect: mask, HOSTSW_OWN to the host, then the
    // installed PADCFG0, each read back. The pad must hold state.original.
    DirectResult install(int pin,const DirectInterrupt &state) {
        DirectResult result=DirectResult::mask;
        if(mask(pin,false)) {
            unsigned g,b; t.locate(pin,g,b);
            uint32_t offset=t.host+g*4, host=io.read(offset);
            result=DirectResult::ownership;
            if(usable(pin)&&host!=0xffffffffu&&!(host&(1u<<b))) {
                io.write(offset,host|(1u<<b)); host=io.read(offset);
                if(host!=0xffffffffu&&(host&(1u<<b))) {
                    result=DirectResult::configuration;
                    SavedInterrupt before;
                    if(capture(pin,before)&&before.host&&!before.enabled&&before.pad[0]==state.original.pad[0]&&
                        before.pad[1]==state.original.pad[1]&&before.pad[2]==state.original.pad[2]) {
                        io.write(t.groups[g].offset+b*t.stride,state.installed.pad[0]);
                        SavedInterrupt actual;
                        if(capture(pin,actual)&&actual.host&&!actual.enabled&&
                            actual.pad[0]==state.installed.pad[0]&&actual.pad[1]==state.installed.pad[1]&&actual.pad[2]==state.installed.pad[2])
                            return DirectResult::success;
                    }
                }
            }
        }
        return result;
    }
    // Linux intel_pinctrl_resume_noirq restores PADCFG and HOSTSW_OWN of every
    // requested pad. After hibernation the firmware has put the touch pad back
    // in its boot state (ACPI-owned direct IRQ); take it again exactly as at
    // registration so that restore() finds the installed pad. Only that exact
    // original state is taken: any other ACPI-owned state is left alone.
    // Returns true when the pad holds the installed configuration.
    bool resumeDirect(int pin,DirectInterrupt &state,bool &retaken) {
        SavedInterrupt current; retaken=false;
        if(!state.pending||state.released||pin!=int(SurfaceTouchRoute::pin)||!capture(pin,current)) return false;
        if(current.host) return true; // Kept over sleep; restore() checks the pad.
        for(unsigned i=0;i<3;i++) if(current.pad[i]!=state.original.pad[i]) return false;
        if(install(pin,state)==DirectResult::success) return retaken=true;
        // Hand the pad back as the firmware left it; the original stays pending.
        DirectInterrupt rollback=state; rollback.released=true; restoreDirect(pin,rollback);
        return false;
    }
    DirectResult takeDirect(int pin,uint32_t gsi,bool level,DirectInterrupt &state,unsigned &type,SavedInterrupt &observed) {
        if(state.pending||pin!=int(SurfaceTouchRoute::pin)||gsi!=SurfaceTouchRoute::gsi) return DirectResult::invalid;
        state={};
        const bool captured=capture(pin,state.original); observed=state.original;
        if(!captured) return DirectResult::capture;
        if(state.original.host||!SurfaceTouchRoute::decode(state.original.pad[0],state.original.pad[1],level,type)) return DirectResult::invalid;
        state.installed=state.original; state.installed.host=true; state.installed.enabled=false;
        state.installed.pad[0]=(state.installed.pad[0]&~(1u<<20))|(1u<<23);
        state.pending=true;
        const DirectResult result=install(pin,state);
        if(result==DirectResult::success) return result;
        state.released=true;
        restoreDirect(pin,state); // Pending remains set if safe rollback was impossible.
        return result;
    }
    uint32_t pending(unsigned g,uint32_t registered) {
        return io.read(t.status+g*4)&io.read(t.enable+g*4)&t.validMask(g)&registered;
    }
    void acknowledge(unsigned g,uint32_t bits) { io.write(t.status+g*4,bits&t.validMask(g)); }
    // Linux intel_gpio_irq_init: mask and clear every group before the parent
    // interrupt is enabled, so firmware-left enables cannot hold the line.
    void quiesce(unsigned g) { io.write(t.enable+g*4,0); io.write(t.status+g*4,t.validMask(g)); }
    // Enabled and pending pads with no registered client: mask and clear them.
    uint32_t stray(unsigned g,uint32_t registered) {
        uint32_t enable=io.read(t.enable+g*4), bits=io.read(t.status+g*4)&enable&t.validMask(g)&~registered;
        if(bits) {io.write(t.enable+g*4,enable&~bits); io.write(t.status+g*4,bits);}
        return bits;
    }
};

// Controller asleep: record a client's enable or disable for the resume
// restore, which unmasks only enabled clients that have a saved image (or a
// configured image when recovering from an awake MMIO fault). Linux restores
// pinctrl-intel in resume_noirq, before any client's resume can call
// enable_irq, so an enable there never meets a suspended controller.
template<class Client> bool recordWhileAsleep(Client &c,bool stopped,bool enable,bool fallbackImageValid=false) {
    bool known=!stopped&&c.target&&c.type&&(!enable||c.saved.valid||fallbackImageValid);
    if(known) c.enabled=enable;
    return known;
}

// Shared IO-APIC level interrupt filter and gated-dispatch state for one
// INTC105F community (GSI 14 is shared across GPI0, GPI1, GPI3, GPI4 and GPI5
// on Surface Lunar Lake, #1026). Follows Linux intel_gpio_irq,
// intel_gpio_irq_mask_unmask and intel_gpio_probe (pinctrl-intel.c:1149-1180,
// 1284-1318, 1409-1415) plus IRQCHIP_MASK_ON_SUSPEND (pinctrl-intel.c:1280):
// - Unowned interrupts ((GPI_IS & GPI_IE & validMask) == 0) read only GPI_IE
//   and GPI_IS (2 * group_count MMIO reads, no REVID read) and return false in
//   primary interrupt context without touching IOSharedInterruptController.
//   All-ones MMIO reads on a peer interrupt return false without faulting the
//   community or discarding its PM state.
// - Departing from Linux's inline generic_handle_domain_irq dispatch because
//   BigSurfGPIO client actions take IORecursiveLock and may allocate on the
//   workloop: owned edge pads are W1C-acknowledged in the filter while keeping
//   GPI_IE enabled (handle_edge_irq) and increment per-pin pending_count so
//   multiple edges before workloop service produce matching client dispatches;
//   owned level pads are masked in GPI_IE until their gated callback finishes
//   (handle_level_irq / intel_gpio_irq_unmask) so an asserted pad cannot storm
//   GSI 14 before the workloop runs.
// - Suspended communities track the exact pads left enabled in hardware GPI_IE
//   (sleep_hw_mask), including across software wake disarm/unregister deferred
//   to resume. Communities with sleep_hw_mask == 0 read no MMIO; when an
//   enabled wake pad latches GPI_IS while asleep, only the firing bit(s) are
//   cleared in GPI_IE so sibling wake sources stay armed and GPI_IS stays
//   latched for setPowerState(1) wakePending().
// All methods require the controller's IRQ-disabled spinlock (irqLock).
class SharedCommunityInterrupt {
    uint32_t enabled_mask[8]{};
    uint32_t level_mask[8]{};
    uint32_t pending_mask[8]{};
    uint32_t pending_count[8][32]{};
    uint32_t service_masked[8]{};
    uint32_t sleep_hw_mask[8]{};
    uint32_t stray_masked=0, filter_claims=0, wake_hits=0;
    bool awake=false, stopped=true;
    static unsigned popcount32(uint32_t v) { return static_cast<unsigned>(__builtin_popcount(v)); }
    void zeroPending() {
        for(unsigned g=0;g<8;++g) {
            pending_mask[g]=0;
            for(unsigned b=0;b<32;++b) pending_count[g][b]=0;
        }
    }
public:
    void start() {
        for(unsigned g=0;g<8;++g) enabled_mask[g]=level_mask[g]=service_masked[g]=sleep_hw_mask[g]=0;
        zeroPending();
        stray_masked=filter_claims=wake_hits=0;
        stopped=false;
        awake=true;
    }
    void stop() {
        for(unsigned g=0;g<8;++g) enabled_mask[g]=level_mask[g]=service_masked[g]=sleep_hw_mask[g]=0;
        zeroPending();
        awake=false;
        stopped=true;
    }
    // Transitions filter service from awake to asleep after hardware GPI_IE
    // masks and wake-pad enables are written under the same irqLock acquisition.
    // Preserves already captured pending_count/enabled_mask until the caller
    // drains pre-sleep callbacks and calls clearActiveState().
    void enterSleep(const uint32_t (&hwWakeMask)[8]) {
        for(unsigned g=0;g<8;++g) {
            service_masked[g]=0;
            sleep_hw_mask[g]=stopped ? 0u : hwWakeMask[g];
        }
        awake=false;
    }
    void clearActiveState() {
        for(unsigned g=0;g<8;++g) enabled_mask[g]=service_masked[g]=0;
        zeroPending();
    }
    void beginResume() {
        for(unsigned g=0;g<8;++g) enabled_mask[g]=level_mask[g]=service_masked[g]=sleep_hw_mask[g]=0;
        zeroPending();
    }
    void finishResume(bool accessibleNow) {
        awake=!stopped&&accessibleNow;
        if(!awake) clearActiveState();
    }
    void enterFault() {
        for(unsigned g=0;g<8;++g) sleep_hw_mask[g]=0;
        clearActiveState();
        awake=false;
    }
    void configurePin(const Topology &t, int pin, unsigned type) {
        unsigned g=0,b=0;
        if(!t.locate(pin,g,b)) return;
        const uint32_t bit=1u<<b;
        if(type && !(type&3u)) level_mask[g]|=bit;
        else level_mask[g]&=~bit;
    }
    void setPinEnabled(unsigned g, unsigned b, bool enabled) {
        if(g>=8||b>=32) return;
        const uint32_t bit=1u<<b;
        if(enabled) {
            enabled_mask[g]|=bit;
            service_masked[g]&=~bit;
        } else {
            enabled_mask[g]&=~bit;
            pending_mask[g]&=~bit;
            pending_count[g][b]=0;
            service_masked[g]&=~bit;
        }
    }
    void clearPin(const Topology &t, int pin) {
        unsigned g=0,b=0;
        if(!t.locate(pin,g,b)) return;
        const uint32_t bit=1u<<b;
        enabled_mask[g]&=~bit;
        level_mask[g]&=~bit;
        pending_mask[g]&=~bit;
        pending_count[g][b]=0;
        service_masked[g]&=~bit;
    }
    template<class MMIO> bool capture(Registers<MMIO> &regs) {
        if(stopped) return false;
        if(!awake) {
            bool any_hw_wake=false;
            for(unsigned g=0;g<regs.t.count;++g) if(sleep_hw_mask[g]) { any_hw_wake=true; break; }
            if(!any_hw_wake) return false;
            bool hit=false;
            unsigned hit_group=0;
            for(unsigned g=0;g<regs.t.count;++g) {
                if(!sleep_hw_mask[g]) continue;
                const uint32_t enable=regs.io.read(regs.t.enable+g*4);
                if(enable==0xffffffffu) return false;
                if(!enable) { sleep_hw_mask[g]=0; continue; }
                const uint32_t status=regs.io.read(regs.t.status+g*4);
                if(status==0xffffffffu) return false;
                const uint32_t active=status&enable&regs.t.validMask(g);
                if(!active) continue;
                const uint32_t next_enable=enable&~active;
                regs.io.write(regs.t.enable+g*4,next_enable);
                sleep_hw_mask[g]&=next_enable;
                hit_group=g;
                hit=true;
            }
            if(!hit) return false;
            regs.io.read(regs.t.enable+hit_group*4);
            ++wake_hits;
            ++filter_claims;
            return true;
        }
        bool claimed=false;
        unsigned claimed_group=0;
        for(unsigned g=0;g<regs.t.count;++g) {
            const uint32_t enable=regs.io.read(regs.t.enable+g*4);
            const uint32_t status=regs.io.read(regs.t.status+g*4);
            if(enable==0xffffffffu||status==0xffffffffu) return false;
            const uint32_t active=status&enable&regs.t.validMask(g);
            if(!active) continue;
            const uint32_t owned=active&enabled_mask[g];
            const uint32_t stray=active&~enabled_mask[g];
            const uint32_t level_owned=owned&level_mask[g];
            const uint32_t next_enable=enable&~(stray|level_owned);
            if(next_enable!=enable) regs.io.write(regs.t.enable+g*4,next_enable);
            regs.io.write(regs.t.status+g*4,active);
            if(stray) stray_masked+=popcount32(stray);
            if(level_owned) service_masked[g]|=level_owned;
            uint32_t bits=owned;
            while(bits) {
                const unsigned b=static_cast<unsigned>(__builtin_ctz(bits));
                bits&=bits-1u;
                if(level_mask[g]&(1u<<b)) pending_count[g][b]=1;
                else if(pending_count[g][b]!=~0u) ++pending_count[g][b];
            }
            if(owned) pending_mask[g]|=owned;
            claimed_group=g;
            claimed=true;
        }
        if(!claimed) return false;
        regs.io.read(regs.t.enable+claimed_group*4); // flush posted mask/W1C writes before EOI
        ++filter_claims;
        return true;
    }
    void drainCounters(uint32_t &claims, uint32_t &wake, uint32_t &stray) {
        claims=filter_claims; filter_claims=0;
        wake=wake_hits; wake_hits=0;
        stray=stray_masked; stray_masked=0;
    }
    bool hasPending(unsigned count) const {
        for(unsigned g=0;g<count&&g<8;++g)
            if(pending_mask[g]&enabled_mask[g]) return true;
        return false;
    }
    bool takePending(unsigned count, uint32_t (&out)[8]) {
        bool any=false;
        for(unsigned g=0;g<8;++g) {
            out[g]=0;
            if(g>=count) continue;
            const uint32_t dropped=pending_mask[g]&~enabled_mask[g];
            if(dropped) {
                uint32_t d=dropped;
                while(d) {
                    const unsigned b=static_cast<unsigned>(__builtin_ctz(d));
                    d&=d-1u;
                    pending_count[g][b]=0;
                }
                pending_mask[g]&=~dropped;
            }
            const uint32_t active_bits=pending_mask[g]&enabled_mask[g];
            if(!active_bits) continue;
            out[g]=active_bits;
            any=true;
            uint32_t bits=active_bits;
            while(bits) {
                const unsigned b=static_cast<unsigned>(__builtin_ctz(bits));
                bits&=bits-1u;
                if(pending_count[g][b]>1) --pending_count[g][b];
                else {
                    pending_count[g][b]=0;
                    pending_mask[g]&=~(1u<<b);
                }
            }
        }
        return any;
    }
    void clearServiceMask(unsigned g, unsigned b) {
        if(g<8&&b<32) service_masked[g]&=~(1u<<b);
    }
    // Re-arms a level pin masked by capture() once its gated callback completes,
    // matching intel_gpio_irq_unmask / intel_gpio_irq_mask_unmask
    // (pinctrl-intel.c:1170-1179): W1C clear GPI_IS first, then set the target
    // GPI_IE bit without re-reading REVID, PAD_OWN or PADCFGLOCK.
    template<class MMIO> void finishLevelPin(Registers<MMIO> &regs, unsigned g, unsigned b) {
        if(g>=8||b>=32) return;
        const uint32_t bit=1u<<b;
        if(!(service_masked[g]&bit)) return;
        service_masked[g]&=~bit;
        if(!awake||stopped||!(enabled_mask[g]&bit)) return;
        regs.acknowledge(g,bit);
        const uint32_t offset=regs.t.enable+g*4;
        const uint32_t value=regs.io.read(offset);
        if(value!=0xffffffffu) regs.io.write(offset,value|bit);
    }
};
}
