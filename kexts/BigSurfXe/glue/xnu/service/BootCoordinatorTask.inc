// Production matching and task paths shared with actual-source host fixture.
bool BigSurfXe::bootMatched(void *target, void *, IOService *service, IONotifier *) {
    auto self = static_cast<BigSurfXe *>(target);
    IOLockLock(self->workLock_);
    if (!__atomic_load_n(&self->bootStopping_, __ATOMIC_SEQ_CST) && !__atomic_load_n(&self->bootBound_, __ATOMIC_SEQ_CST) && !self->bootCandidate_) {
        service->retain();
        self->bootCandidate_ = service;
    }
    IOLockUnlock(self->workLock_);
    self->bootSchedule();
    return true;
}

IOReturn BigSurfXe::bootChanged(void *target, void *, UInt32, IOService *, void *, vm_size_t) {
    static_cast<BigSurfXe *>(target)->bootSchedule();
    return kIOReturnSuccess;
}

void BigSurfXe::bootSchedule() {
    IOLockLock(workLock_);
    if (!__atomic_load_n(&bootStopping_, __ATOMIC_SEQ_CST) && bootTask_) {
        bootPending_ = true;
        if (!bootQueued_) {
            bootQueued_ = true;
            retain();
            OSIncrementAtomic(&bootInFlight_);
            thread_call_enter(bootTask_);
        }
    }
    IOLockUnlock(workLock_);
}

void BigSurfXe::bootCall(thread_call_param_t arg, thread_call_param_t) {
    auto self = static_cast<BigSurfXe *>(arg);
    IOLockLock(self->workLock_);
    self->bootThread_ = current_thread();
    for (;;) {
        if (__atomic_load_n(&self->bootStopping_, __ATOMIC_SEQ_CST) || !self->bootPending_) break;
        self->bootPending_ = false;
        IOLockUnlock(self->workLock_);
        self->bootRun();
        IOLockLock(self->workLock_);
    }
    self->bootThread_ = THREAD_NULL;
    self->bootQueued_ = false;
    IOLockUnlock(self->workLock_);
    OSDecrementAtomic(&self->bootInFlight_);
    self->release();
}

