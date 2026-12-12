#ifndef TYPECOVER_CHILD_LIFECYCLE_HPP
#define TYPECOVER_CHILD_LIFECYCLE_HPP
namespace TypeCover {
// Recursive IOService termination already stops/detaches descendants. Parent
// cleanup owns its retained reference but must not stop those children again.
// Startup rollback still stops a successfully started, attached child and
// detaches an attached child whose start failed.
template<class Stop, class Detach>
void cleanupChild(bool &started, bool attached, Stop stop, Detach detach) {
    if (attached) {
        if (started) stop();
        detach();
    }
    started = false;
}
}
#endif
