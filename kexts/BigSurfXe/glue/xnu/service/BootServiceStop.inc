// Production stop body shared with actual-source host fixture.
void BigSurfXe::stop(IOService *provider) {
    bool canStop = true;
#if BSXE_UAPI
    IOService *heldFramebuffer = nullptr;
#endif
    locked([&] {
        // A standby display call in flight, or a head the standby holds dark, keeps the service: after an unload
        // nothing could relight that head.
        canStop = glue_->machine.canStop() && !standbyInFlight_ && !standbyHeld_;
        if (canStop) glue_->machine.setQuiescing(true);
#if BSXE_UAPI
        if (bootOutcome_) {
            if (!BigSurfBoot::decide(bootOutcome_, BigSurfBoot::State::Pending, BigSurfBoot::State::Stopped))
                BigSurfBoot::decide(bootOutcome_, BigSurfBoot::State::Ready, BigSurfBoot::State::Stopped);
            heldFramebuffer = bootFramebuffer_;
            if (heldFramebuffer) heldFramebuffer->retain();
        }
#endif
    });
#if BSXE_UAPI
    if (heldFramebuffer) {
        heldFramebuffer->callPlatformFunction(BigSurfBoot::failOutcome, false, nullptr, nullptr, nullptr, nullptr);
        heldFramebuffer->release();
    }
#endif
    if (!canStop) {
#if BSXE_UAPI
        bootSchedule();
#endif
        // A stage ran on the device and was not handed back, or the session is quarantined: keep every
        // resource (the sysctls stay registered, the object stays alive) and refuse the kmod stop.
        logV1(&glue_->seq, 0, Event::Refused, -kEBUSY, "what=stop device-held=1", nullptr);
        serviceRefuseUnload();
        retain();
        IOService::stop(provider);
        return;
    }

#if BSXE_UAPI
    if (!bootStop()) {
        serviceRefuseUnload();
        retain();
        IOService::stop(provider);
        return;
    }
#endif
    // Ordering (C10, bsxe_service.hpp): the worker is woken and must have left every gate and returned from
    // xe (it holds the shim's exclusive bus topology lock while parked) before nmx_port_stop or any other shim
    // bus call below. canStop() is false while a gate is parked, so a parked worker never reaches this point.
    if (sysctlsRegistered_) { sysctlUnregister(); sysctlsRegistered_ = false; }
    if (powerNotifier_) { powerNotifier_->remove(); powerNotifier_ = nullptr; }
    pmLeave();

    IOLockLock(workLock_);
    exiting_ = true;
    IOLockWakeup(workLock_, const_cast<bool *>(&workPending_), false);
    IOLockUnlock(workLock_);
    for (int i = 0; i < 500 && workerAlive_; ++i) IOSleep(10);
    // workerAlive_ is cleared immediately before the worker calls thread_terminate (kernel text); the grace
    // covers the call instruction that is still in kext text (F10).
    if (!workerAlive_) IOSleep(10);
    if (timer_) cancelTimer();
    for (int i = 0; i < 500 && OSAddAtomic(0, &timerInFlight_) != 0; ++i) IOSleep(10);
    bool monitorBusy = false;
#if BSXE_UAPI
    locked([&] { monitorArmed_ = false; if (monitor_) cancelMonitor(); });
    for (int i = 0; i < 500 && OSAddAtomic(0, &monitorInFlight_) != 0; ++i) IOSleep(10);
    monitorBusy = OSAddAtomic(0, &monitorInFlight_) != 0;
#endif
    if (workerAlive_ || OSAddAtomic(0, &timerInFlight_) != 0 || monitorBusy) {
        logV1(&glue_->seq, 0, Event::Refused, -kEBUSY, "what=stop worker-or-timer-busy=1", nullptr);
        serviceRefuseUnload();
        retain();
        IOService::stop(provider);
        return;
    }

    if (portStarted_) {
        if (nmx_port_busy() > 0) {
            logV1(&glue_->seq, 0, Event::Refused, -kEBUSY, "what=stop port-busy=1", nullptr);
            serviceRefuseUnload();
            retain();
            IOService::stop(provider);
            return;
        }
        __atomic_store_n(&gPortReady, 0, __ATOMIC_RELEASE);
        nmx_port_stop();
        portStarted_ = false;
    }
#if BSXE_UAPI
    uapiBindBootOutcome(nullptr);
    if (bootCandidate_) { bootCandidate_->release(); bootCandidate_ = nullptr; }
    if (bootFramebuffer_) { bootFramebuffer_->release(); bootFramebuffer_ = nullptr; }
    bootOutcome_ = nullptr;
#endif
    if (hooksAttached_) { hooksDetach(); hooksAttached_ = false; }
    platformFini();
    release_resources();
    envFini();
    logFini();
    IOService::stop(provider);
}

