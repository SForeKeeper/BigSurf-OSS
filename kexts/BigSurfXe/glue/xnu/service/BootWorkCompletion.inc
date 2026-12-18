// Production worker completion paths shared with actual-source host fixture.
void BigSurfXe::completeCurrent(int32_t rc, EndKind kind, uint64_t replayEpoch) {
    WorkItem c;
    locked([&] { c = current_; });
    if (c.work == Work::None) return;
    if (c.stage == 6) {
        // E-FLR-3 count for the handback dictionary (A19); before the claim so it lands in the record.
        unsigned flr = bsxe_flr_suppressed_count();
        locked([&] {
            if (StageRecord *r = glue_->machine.activeRecord()) r->addNumber("flr-suppressed-count", flr);
        });
    }
    Claim claim = glue_->machine.arbiter().complete(c.epoch);
    locked([&] {
        Actions a;
        refreshCfg();
        if (claim == Claim::Won) {
#if defined(BSXE_BOOT_REPLAY_TEST) && BSXE_UAPI
            if (replayEpoch && replayEpoch == c.epoch && current_.epoch == c.epoch &&
                glue_->machine.state() == State::Running && glue_->machine.running() == 5) {
                if (StageRecord *r = glue_->machine.activeRecord()) {
                    r->addNumber("test-real-s5-rc", rc);
                    // replayEpoch is set only after all three observed values were zero.
                    r->addNumber("test-observed-parked", 0);
                    r->addNumber("test-observed-pending", 0);
                    r->addNumber("test-observed-wedged", 0);
                    r->addNumber("test-simulated-late-wedged", 1);
                }
                rc = kRcFenceTimeout;
            }
#else
            (void)replayEpoch;
#endif
            glue_->machine.end(c.epoch, rc, kind, logNowMs(), a);
        } else if (claim == Claim::LostToFire) {
#if defined(BSXE_BOOT_REPLAY_TEST) && BSXE_UAPI
            if (replayEpoch == c.epoch && replayEpoch)
                logV1(&glue_->seq, 5, Event::Step, 0, "what=boot-replay-refused reason=watchdog-won", nullptr);
#endif
            glue_->machine.late(c.epoch, rc, logNowMs(), a);
        }
        if (current_.epoch == c.epoch) current_ = WorkItem{};
        perform(a, false);
    });
#if BSXE_UAPI
    bootSchedule();
#endif
}

void BigSurfXe::runItem(const WorkItem &item) {
    WorkItem w = item;
    if (w.work == Work::AbortAtGate) {
        // No worker is parked at a gate here (a parked worker consumes AbortAtGate inside gate()), and since
        // A37 the core never leaves a parked gate after a protocol failure. Defensive only: xe is not parked,
        // so this is a handback of whatever is live.
        logV1(&glue_->seq, w.stage, Event::Step, 0, "what=abort-at-gate-not-parked as=abort-release", nullptr);
        w.work = Work::AbortRelease;
    }
    int32_t rc = w.work == Work::Stage1 ? runStage1(w) : stageRun(w);
    uint64_t replayEpoch = 0;
#if defined(BSXE_BOOT_REPLAY_TEST) && BSXE_UAPI
    if (w.work == Work::Stage5) {
        int replay = 0;
        const bool optedIn = PE_parse_boot_argn("bigsurf-boot-replay-s5", &replay, sizeof replay) && replay == 1;
        bool eligible = false;
        locked([&] {
            eligible = rc == 0 && __atomic_load_n(&bootBound_, __ATOMIC_SEQ_CST) &&
                       current_.epoch == w.epoch && glue_->machine.state() == State::Running &&
                       glue_->machine.running() == 5 && glue_->machine.guardSet() &&
                       !glue_->machine.uapiAttempted();
            for (int stage = 1; stage < 5; ++stage)
                eligible = eligible && glue_->machine.result(stage) == kRcPass;
        });
        if (optedIn && eligible) {
            bsxe_sx_late late[BSXE_SX_PARK_MAX]{};
            unsigned count = 0;
            int wedged = 0;
            const unsigned pending = bsxe_sx_late_wait(0, late, BSXE_SX_PARK_MAX, &count, &wedged);
            if (count == 0 && pending == 0 && wedged == 0) {
                replayEpoch = w.epoch;
            } else {
                char pairs[160];
                Text t(pairs, sizeof pairs);
                t.put("what=boot-replay-refused reason=observed parked="); t.putUnsigned(count);
                t.put(" pending="); t.putUnsigned(pending);
                t.put(" wedged="); t.putSigned(wedged);
                logV1(&glue_->seq, 5, Event::Step, 0, pairs, nullptr);
            }
        } else if (optedIn) {
            logV1(&glue_->seq, 5, Event::Step, 0, "what=boot-replay-refused reason=ineligible", nullptr);
        }
    }
#endif
    completeCurrent(rc, EndKind::Returned, replayEpoch);
}

