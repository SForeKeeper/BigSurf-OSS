// SPDX-License-Identifier: BSD-3-Clause
// Scheduling/ordering model only. RegisterTests executes the real register helper.
#include <cassert>
#include <cstdio>
#include <string>
struct PowerModel {
    bool parent=true, mapped=true, bus=true, irq=true;
    bool client=true, gpio=true, snapshot=false, enabled=true, wake=false;
    unsigned refs=1, restores=0, callbacks=0;
    std::string events;
    void sleep() {
        // Child quiescence precedes controller teardown; parent resumes first.
        events+="client-off ";client=false;
        events+="bus-irq-off bus-disable ";bus=false;irq=false;
        events+="parent-unmap ";mapped=false;parent=false;
        events+="gpio-capture gpio-mask ";snapshot=true;gpio=false;
    }
    void unregisterPin() {refs=0;enabled=false;snapshot=false;}
    void stopGPIO() {gpio=false;refs=0;snapshot=false;}
    void resume(bool mapOK=true,bool initOK=true,bool irqOK=true,bool ownership=true) {
        events+="gpio-restore ";
        if(snapshot&&refs&&ownership) ++restores;
        else if(snapshot&&!ownership)enabled=false;
        snapshot=false;gpio=true;
        events+="parent-map ";mapped=mapOK;parent=mapOK;
        if(!parent)return;
        events+="remap reset ready bus-init ";
        if(!initOK)return;
        events+="bus-irq-on ";irq=irqOK;if(!irq)return;
        bus=true;events+="client-on ";client=true;
    }
    void interrupt() {if(gpio&&enabled&&refs)++callbacks;}
};
int main() {
    PowerModel normal;normal.sleep();normal.interrupt();assert(normal.callbacks==0);
    normal.resume();assert(normal.restores==1&&normal.client&&normal.bus&&normal.mapped&&normal.irq);
    assert(normal.events=="client-off bus-irq-off bus-disable parent-unmap gpio-capture gpio-mask gpio-restore parent-map remap reset ready bus-init bus-irq-on client-on ");
    PowerModel gone;gone.sleep();gone.unregisterPin();gone.resume();gone.interrupt();
    assert(gone.refs==0&&gone.restores==0&&gone.callbacks==0);
    PowerModel stopped;stopped.sleep();stopped.stopGPIO();assert(!stopped.snapshot&&stopped.refs==0);
    PowerModel lost;lost.sleep();lost.resume(true,true,true,false);assert(lost.restores==0&&!lost.enabled);
    for(unsigned failure=0;failure<3;failure++) {
        PowerModel m;m.sleep();m.resume(failure!=0,failure!=1,failure!=2);
        assert(!m.client&&!m.bus&&!m.irq);
        // A later successful transition may recover; failed readiness never becomes awake.
        m.resume();assert(m.client&&m.bus&&m.irq&&m.parent);
    }
    puts("PASS PM ORDER MODEL: child quiesce before unmap, GPIO restore before dispatch, remap/reset before bus init, readiness/init/IRQ failures, retry, unregister/stop asleep, ownership loss");
}
