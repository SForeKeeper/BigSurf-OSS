// Production boot task body, shared with actual-source host fixture.
void BigSurfXe::bootRun() {
    IOService *candidate = nullptr;
    IOLockLock(workLock_);
    candidate = bootCandidate_;
    bootCandidate_ = nullptr;
    const bool alreadyBound = __atomic_load_n(&bootBound_, __ATOMIC_SEQ_CST);
    IOLockUnlock(workLock_);
    if (candidate && alreadyBound) { candidate->release(); candidate = nullptr; }
    if (candidate) {
        IOPCIDevice *gfx = pciFindGfx0();
        BigSurfBoot::Outcome *outcome = nullptr;
        const bool same = gfx && candidate->getProvider() == gfx && !candidate->isInactive();
        if (gfx) gfx->release();
        if (same && candidate->callPlatformFunction(BigSurfBoot::getOutcome, false, &outcome, nullptr, nullptr,
                                                     nullptr) == kIOReturnSuccess && outcome &&
            outcome->version == BigSurfBoot::version && outcome->size == sizeof(*outcome) &&
            BigSurfBoot::load(outcome) == BigSurfBoot::State::Pending && mach_absolute_time() < outcome->deadline) {
            IONotifier *interest = candidate->registerInterest(gIOGeneralInterest, &BigSurfXe::bootChanged, this);
            if (interest) {
                bool accepted = false;
                locked([&] {
                    const StageMachine &machine = glue_->machine;
                    if (!__atomic_load_n(&bootStopping_, __ATOMIC_SEQ_CST) && !machine.quiescing() &&
                        machine.state() == State::ArmedIdle && machine.highest() == 0 &&
                        !machine.record(1).ran && !machine.uapiAttempted() &&
                        BigSurfBoot::load(outcome) == BigSurfBoot::State::Pending &&
                        mach_absolute_time() < outcome->deadline) {
                        bootFramebuffer_ = candidate;
                        bootInterest_ = interest;
                        bootOutcome_ = outcome;
                        __atomic_store_n(&bootBound_, true, __ATOMIC_SEQ_CST);
                        uapiBindBootOutcome(outcome);
                        accepted = true;
                    }
                });
                if (accepted) candidate = nullptr;
                else {
                    interest->remove();
                    candidate->callPlatformFunction(BigSurfBoot::failOutcome, false, nullptr, nullptr, nullptr, nullptr);
                }
            }
        }
        if (candidate) candidate->release();
    }
    if (!__atomic_load_n(&bootBound_, __ATOMIC_SEQ_CST)) return;

    State state = State::ArmedIdle;
    int highest = 0;
    bool providers = false;
    locked([&] { state = glue_->machine.state(); highest = glue_->machine.highest(); providers = bootProviderReady_; });
    const BigSurfBoot::State outcome = BigSurfBoot::load(bootOutcome_);
    if (outcome != BigSurfBoot::State::Pending) {
        if (outcome == BigSurfBoot::State::Fallback || outcome == BigSurfBoot::State::Stopped)
            bootFramebuffer_->callPlatformFunction(BigSurfBoot::failOutcome, false, nullptr, nullptr, nullptr, nullptr);
        if (outcome != BigSurfBoot::State::Ready && state == State::Failed) locked([&] {
            if (glue_->machine.record(kStageU).ran) uapiGateSet(UapiGateMode::Revoked);
        });
        // #108: while xe display owns the panel the U close is refused (G7); the 1 Hz monitor reruns this task, so
        // asking would only log a refusal every second.
        if (outcome != BigSurfBoot::State::Ready && state == State::Open && !BSXE_DISPLAY_OWNS())
            requestUapiInternal(0, true);
        return;
    }
    if (mach_absolute_time() >= bootOutcome_->deadline || state == State::Failed ||
        state == State::Quarantined || state == State::Guarded || state == State::Released) {
        if (state == State::Failed) locked([&] {
            if (glue_->machine.record(kStageU).ran) uapiGateSet(UapiGateMode::Revoked);
        });
        bootFramebuffer_->callPlatformFunction(BigSurfBoot::failOutcome, false, nullptr, nullptr, nullptr, nullptr);
        return;
    }
    if (state == State::Open) {
        // #108: with xe display owning the panel, slot 0's claim commit runs before Ready (display glue).
        if (providers) BSXE_DISPLAY_CLAIM_BEFORE_READY();
        bootFramebuffer_->callPlatformFunction(providers ? BigSurfBoot::finishOutcome : BigSurfBoot::failOutcome,
                                               false, nullptr, nullptr, nullptr, nullptr);
        if ((!providers || BigSurfBoot::load(bootOutcome_) != BigSurfBoot::State::Ready) && !BSXE_DISPLAY_OWNS())
            requestUapiInternal(0, true);
        return;
    }
    if (state != State::ArmedIdle && state != State::Gated) return;
    const int rc = highest < 5 ? requestStageInternal(highest + 1, true) : requestUapiInternal(1, true);
    if (rc != 0)
        bootFramebuffer_->callPlatformFunction(BigSurfBoot::failOutcome, false, nullptr, nullptr, nullptr, nullptr);
}

