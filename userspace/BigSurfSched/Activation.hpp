// #116 ordinary-boot activation. The kernel still owns every route/watchdog/shadow/self-off gate.
#pragma once
#include <cerrno>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include "Control.hpp"

namespace bss {
// Like bootPowerMode: whole space-delimited tokens, first occurrence wins.
inline std::string activationBootArg(const std::string &args, const std::string &key, const std::string &fallback = "") {
    size_t i = 0;
    while (i < args.size()) {
        while (i < args.size() && args[i] == ' ') ++i;
        size_t end = args.find(' ', i);
        if (end == std::string::npos) end = args.size();
        const std::string token = args.substr(i, end - i);
        if (token.compare(0, key.size() + 1, key + "=") == 0) return token.substr(key.size() + 1);
        i = end;
    }
    return fallback;
}
inline bool activationBootEnabled(const std::string &args) {
    const std::string mode = activationBootArg(args, "bigsurf-sched", "1");
    return activationBootArg(args, "bigsurf-sched-auto") != "0" && mode == "1";
}

// An empty, exclusive marker is enough: its existence, not a later content write, claims this boot.
// macOS ships /private/var/run as root:daemon 0775. Permit group write only for daemon (gid 1).
inline int claimActivationBoot(const std::string &directory, const std::string &boot,
                               uid_t owner = 0, gid_t trustedGroup = 1) {
    if (boot.empty() || boot.size() > 64) return EINVAL;
    for (char c : boot)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) return EINVAL;
    const int dir = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (dir < 0) return errno;
    struct stat st {};
    int error = 0;
    if (fstat(dir, &st)) {
        error = errno;
    } else if (st.st_uid != owner || (st.st_mode & S_IWOTH) ||
               ((st.st_mode & S_IWGRP) && st.st_gid != trustedGroup)) {
        error = EPERM;
    } else {
        const std::string name = "bigsurf-sched-auto-" + boot;
        const int fd = openat(dir, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd < 0) error = errno;
        else if (close(fd)) error = errno;
    }
    close(dir);
    return error;
}

struct ActivationFacts {
    bool accepted = false, readable = false, installed = false, watchdog = false;
    Enable enable = Enable::Off;
    uint64_t shadowDecisions = 0, shadowErrors = 0, violations = 0, priorCalls = 0;
};

class BootActivation {
public:
    // Existing F3 protocol: 60 s shadow, then 24 attempts spaced 5 s apart (120 s).
    static constexpr uint64_t ShadowMs = 60000, RetryMs = 5000, AttemptMs = 24 * RetryMs;
    void configure(bool enabled, uint64_t now) {
        phase_ = enabled ? Waiting : Done;
        claimed_ = false;
        deadline_ = now + AttemptMs;
    }
    bool done() const { return phase_ == Done; }
    // IO provides sample(), claim(), write(enable), log(message, errno). Tests drive this exact sequence.
    template <class IO> void tick(uint64_t now, IO &io) {
        if (phase_ == Done) return;
        if (!claimed_) {
            const int error = io.claim();
            if (error) { finish(io, error == EEXIST ? "boot already claimed; leaving enable unchanged" : "cannot claim boot; leaving enable unchanged", error); return; }
            claimed_ = true; // Also preserves readiness timeout/external ownership across daemon restarts.
        }
        const ActivationFacts f = io.sample();
        if (phase_ == Waiting) {
            if (f.readable && (f.enable != Enable::Off || f.violations || f.priorCalls)) {
                finish(io, "not taking over a previously active or self-off boot");
                return;
            }
            if (now >= deadline_) { finish(io, "readiness timed out: need accepted policy, installed route and armed watchdog"); return; }
            if (!f.accepted || !f.readable || !f.installed || !f.watchdog) return;
            // The claim precedes the first write, including writes refused by the kernel.
            const int error = io.write(1);
            if (error) { finish(io, "shadow refused; see kern.bigsurf_sched.status last request", error); return; }
            phase_ = Shadow;
            next_ = now + ShadowMs;
            deadline_ = next_ + AttemptMs;
            io.log("shadow started; observing existing 60 s probation", 0);
            return;
        }
        if (!f.readable || f.enable != Enable::Shadow || f.violations || f.shadowErrors) {
            finish(io, "activation stopped: enable changed, stats unavailable, shadow error or self-off");
            return;
        }
        if (now >= deadline_) { finish(io, "enforce timed out; leaving shadow unchanged (see last request/watchdog)"); return; }
        if (now < next_) return;
        next_ = now + RetryMs;
        if (!f.shadowDecisions) return;  // kernel would refuse NoShadow; never bypass probation.
        const int error = io.write(2);
        if (!error) finish(io, "enforce accepted; automatic activation finished");
        else if (error == EBUSY) io.log("enforce waiting for armed watchdog; bounded retry", error);
        else finish(io, "enforce refused; see kern.bigsurf_sched.status last request", error);
    }
private:
    enum Phase { Waiting, Shadow, Done } phase_ = Done;
    bool claimed_ = false;
    uint64_t deadline_ = 0, next_ = 0;
    template <class IO> void finish(IO &io, const char *message, int error = 0) {
        phase_ = Done;
        io.log(message, error);
    }
};
} // namespace bss
