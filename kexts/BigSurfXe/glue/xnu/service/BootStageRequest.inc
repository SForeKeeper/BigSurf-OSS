// Production stage request path shared with actual-source host fixture.
int BigSurfXe::requestStageInternal(int n, bool automatic) { BSXE_DISPLAY_REFUSE_STAGE(n)
#if !BSXE_UAPI
    (void)automatic;
#endif
    int rc = 0;
    locked([&] {
        Actions a;
        refreshCfg();
#if BSXE_UAPI
        if (!automatic && bootOutcome_ && BigSurfBoot::load(bootOutcome_) == BigSurfBoot::State::Pending) { rc = kEBUSY; return; }
        if (automatic && (__atomic_load_n(&bootStopping_, __ATOMIC_SEQ_CST) || !bootOutcome_ || BigSurfBoot::load(bootOutcome_) != BigSurfBoot::State::Pending ||
                          mach_absolute_time() >= bootOutcome_->deadline)) { rc = kEBUSY; return; }
        syncUapiQuiet();
#endif
        rc = glue_->machine.requestStage(n, logNowMs(), a);
        // F9: stage 1's worst case (every self-test timeout on its failure paths) exceeds the core's 10 s
        // default. When the queued request begins with stage 1 and the owner set no override, stage 1 gets
        // kStage1WatchdogSeconds (recorded honestly as wdog-s). The worker cannot begin before the gate drops.
        if (rc == 0 && n != kStageAbort && glue_->machine.highest() == 0 && !glue_->machine.record(1).ran &&
            !userWdogPending_)
            glue_->machine.setWatchdogOverride(static_cast<int32_t>(kStage1WatchdogSeconds));
        perform(a, false);
    });
    return rc;
}

