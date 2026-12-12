#ifndef BIGSURF_SAM_EVENT_ACTIVATION_HPP
#define BIGSURF_SAM_EVENT_ACTIVATION_HPP
namespace BigSurfSAM {
// Linux controller.c:ssam_controller_event_notifier_register publishes the
// callback before enabling firmware events. Enable may deliver input before its
// response, so failure rollback must revoke any input admitted in that window.
template<class Status,class Install,class Enable,class Rollback>
Status activateEvent(Status success,Install install,Enable enable,Rollback rollback) {
    install();
    Status result=enable();
    if(result!=success)rollback();
    return result;
}
}
#endif
