// Production coordinator stop body shared with actual-source host fixture.
bool BigSurfXe::bootStop() {
    IOLockLock(workLock_);
    if (bootThread_ == current_thread()) { IOLockUnlock(workLock_); return false; }
    __atomic_store_n(&bootStopping_, true, __ATOMIC_SEQ_CST);
    const bool cancelled = bootQueued_ && thread_call_cancel(bootTask_);
    if (cancelled) { bootQueued_ = false; OSDecrementAtomic(&bootInFlight_); }
    IOLockUnlock(workLock_);
    if (cancelled) release();
    locked([&] {
        if (bootOutcome_) {
            if (!BigSurfBoot::decide(bootOutcome_, BigSurfBoot::State::Pending, BigSurfBoot::State::Stopped))
                BigSurfBoot::decide(bootOutcome_, BigSurfBoot::State::Ready, BigSurfBoot::State::Stopped);
        }
    });
    if (bootMatch_) { bootMatch_->remove(); bootMatch_ = nullptr; }
    for (int i = 0; i < 500 && OSAddAtomic(0, &bootInFlight_) != 0; ++i) IOSleep(10);
    if (OSAddAtomic(0, &bootInFlight_) != 0) return false;
    if (bootInterest_) { bootInterest_->remove(); bootInterest_ = nullptr; }
    IOSleep(10);  // queued callback has returned from module text
    return true;
}
