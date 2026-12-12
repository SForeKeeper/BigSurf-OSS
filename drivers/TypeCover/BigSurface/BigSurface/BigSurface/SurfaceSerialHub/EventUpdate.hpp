#ifndef BIGSURF_SAM_EVENT_UPDATE_HPP
#define BIGSURF_SAM_EVENT_UPDATE_HPP
namespace BigSurfSAM {
// Linux aggregator/controller.c:ssam_controller_event_notifier_register holds
// nf->lock over firmware activation and reference-count updates. A command gate
// alone is insufficient: commandSleep releases it while awaiting the reply.
// Callers already hold the gate; the lease serializes updates across that sleep.
template<class Gate> struct EventUpdate {
    Gate *gate; bool &busy; unsigned &callers; void *drain;
    EventUpdate(Gate *g,bool &b,unsigned &c,void *d,int mode):gate(g),busy(b),callers(c),drain(d) {
        ++callers;
        while(busy)gate->commandSleep(&busy,mode);
        busy=true;
    }
    ~EventUpdate(){busy=false;--callers;gate->commandWakeup(&busy);gate->commandWakeup(drain);}
    EventUpdate(const EventUpdate &)=delete;
    EventUpdate &operator=(const EventUpdate &)=delete;
};
}
#endif
