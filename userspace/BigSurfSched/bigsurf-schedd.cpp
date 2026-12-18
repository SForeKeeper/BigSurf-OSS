// bigsurf-schedd: the BigSurfSched daemon.
// Root LaunchDaemon (org.bigsurf.schedd.plist) on the Surface; runs unprivileged on another Mac with
// --rules/--state-dir/--socket pointing at a scratch directory.
//
// It selects the mode (auto from the power source, the battery level and Low Power Mode, applied once the
// new value has held for the debounce time; or the owner's `bigsurf-sched mode ...`), resolves the rules
// file's per-app overrides to live processes (1 Hz diff of the pid list; a helper follows the outermost .app
// in its path), and publishes one PolicyInput per change through the kext's user client (IOService
// BigSurfSched, selector 0), which it keeps open for its lifetime: when the daemon exits or dies the kext
// sees the client close and goes back to its built-in balanced table. Every publication is logged with the
// kext's answer. Without the kext it logs `kext=absent` and keeps its own state.
//
// #116: after an accepted policy, ordinary boot claims one activation attempt, observes the existing 60 s
// shadow probation, then requests enforce through the kernel gates. bigsurf-sched-auto=0 disables this.
// Owner off/step-down, self-off, errors and daemon restarts never rearm a claimed boot (Activation.hpp).
// The boot guard remains entirely in the kext; `bigsurf-sched enable` remains the manual control.
// Rules change only on the owner's command: `rules apply` and `app set` persist the file, `rules try` holds
// until the daemon restarts.
//
// #361 F2: the daemon also sets the BigSurfPower engine's mode (root sysctl kern.bigsurf_power.mode) to the
// selected mode, once per change; on external power without an owner mode the boot's bsp-mode= stands
// (Rules.hpp powerModeFor). `status` shows what it wrote and the engine's answer.
//
// Control: a Unix socket (mode 0600) taking one request per connection, "<command line>\n<payload>" with the
// command's fields separated by tabs (paths may hold spaces), answering with text; a reply starting with
// "error:" is a failure. Peers other than root or this daemon's own user are refused.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <Security/Security.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <map>
#include "KextState.hpp"
#include "Rules.hpp"
#include "Activation.hpp"

using namespace bss;

namespace {
struct Options {
    std::string rules = "/Library/Application Support/BigSurf/sched/rules.json";
    std::string state = "/private/var/db/bigsurf-sched";
    std::string socket = "/var/run/bigsurf-schedd.sock";
} opt;

volatile sig_atomic_t stopping;

uint64_t nowMs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000; }

void logf(const char *format, ...) __attribute__((format(printf, 1, 2)));
void logf(const char *format, ...) {
    char stamp[32];
    const time_t t = time(nullptr);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    printf("%s.%03ld ", stamp, ts.tv_nsec / 1000000);
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
}

bool readFile(const std::string &path, std::string &out, std::string &error) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) { error = path + ": " + strerror(errno); return false; }
    char buffer[4096];
    size_t n;
    out.clear();
    while ((n = fread(buffer, 1, sizeof(buffer), f)) > 0 && out.size() < (1u << 20)) out.append(buffer, n);
    fclose(f);
    return true;
}

bool mkdirs(const std::string &dir) {
    for (size_t i = 1; i <= dir.size(); ++i)
        if (i == dir.size() || dir[i] == '/') {
            const std::string part = dir.substr(0, i);
            if (mkdir(part.c_str(), 0755) && errno != EEXIST) return false;
        }
    return true;
}

// Write to a temporary file in the same directory, fsync, rename.
bool writeAtomic(const std::string &path, const std::string &content, std::string &error) {
    const size_t slash = path.rfind('/');
    if (slash != std::string::npos && !mkdirs(path.substr(0, slash))) { error = "mkdir: " + std::string(strerror(errno)); return false; }
    const std::string tmp = path + ".tmp";
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { error = tmp + ": " + strerror(errno); return false; }
    const bool ok = write(fd, content.data(), content.size()) == ssize_t(content.size()) && fsync(fd) == 0;
    close(fd);
    if (!ok || rename(tmp.c_str(), path.c_str())) { error = path + ": " + strerror(errno); unlink(tmp.c_str()); return false; }
    return true;
}

// ---- Rules ----
Rules persisted, active;
std::string rulesState;      // how `persisted` was obtained
std::string trying;          // non-empty while `rules try` is in force

void loadRules() {
    std::string text, error;
    persisted = Rules();
    if (!readFile(opt.rules, text, error)) {
        rulesState = errno == ENOENT ? opt.rules + " absent: built-in defaults (3.2)" : "unreadable (" + error + "): built-in defaults";
    } else if (!parseRules(text, persisted, error)) {
        persisted = Rules();
        rulesState = opt.rules + " invalid (" + error + "): built-in defaults";
    } else {
        rulesState = opt.rules + " (" + std::to_string(persisted.apps.size()) + " app rules)";
    }
    active = persisted;
    trying.clear();
}

// ---- Power ----
PowerState power {true, false, -1};

bool lowPowerMode() {
    Class cls = objc_getClass("NSProcessInfo");
    if (!cls) return false;
    id info = reinterpret_cast<id (*)(Class, SEL)>(objc_msgSend)(cls, sel_registerName("processInfo"));
    SEL query = sel_registerName("isLowPowerModeEnabled");
    if (!info || !class_respondsToSelector(object_getClass(info), query)) return false;
    return reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(info, query);
}

PowerState readPower() {
    PowerState p {true, lowPowerMode(), -1};
    CFTypeRef blob = IOPSCopyPowerSourcesInfo();
    if (!blob) return p;
    if (CFStringRef type = IOPSGetProvidingPowerSourceType(blob))
        p.external = CFStringCompare(type, CFSTR(kIOPSBatteryPowerValue), 0) != kCFCompareEqualTo;
    if (CFArrayRef list = IOPSCopyPowerSourcesList(blob)) {
        for (CFIndex i = 0; i < CFArrayGetCount(list); ++i) {
            CFDictionaryRef d = IOPSGetPowerSourceDescription(blob, CFArrayGetValueAtIndex(list, i));
            if (!d) continue;
            CFStringRef type = static_cast<CFStringRef>(CFDictionaryGetValue(d, CFSTR(kIOPSTypeKey)));
            if (!type || CFStringCompare(type, CFSTR(kIOPSInternalBatteryType), 0) != kCFCompareEqualTo) continue;
            int current = -1, max = -1;
            if (auto n = static_cast<CFNumberRef>(CFDictionaryGetValue(d, CFSTR(kIOPSCurrentCapacityKey))))
                CFNumberGetValue(n, kCFNumberIntType, &current);
            if (auto n = static_cast<CFNumberRef>(CFDictionaryGetValue(d, CFSTR(kIOPSMaxCapacityKey))))
                CFNumberGetValue(n, kCFNumberIntType, &max);
            if (current >= 0 && max > 0) p.batteryPercent = current * 100 / max;
            break;
        }
        CFRelease(list);
    }
    CFRelease(blob);
    return p;
}

std::string powerText(const PowerState &p) {
    char text[96];
    snprintf(text, sizeof(text), "power=%s battery=%s%d%% low_power=%d", p.external ? "external" : "battery",
             p.batteryPercent < 0 ? "none:" : "", p.batteryPercent < 0 ? 0 : p.batteryPercent, p.lowPower);
    return text;
}

// ---- Processes ----
// proc_pidinfo(PROC_PIDUNIQIDENTIFIERINFO): marked API in XNU's bsd/sys/proc_info_private.h, absent from the
// public SDK. p_uniqueid is what the kext compares with proc_uniqueid() to refuse a reused pid.
struct UniqueIdInfo {
    uint8_t uuid[16];
    uint64_t uniqueId, parentUniqueId;
    int32_t idVersion, origParentIdVersion;
    uint64_t reserved[2];
};
static_assert(sizeof(UniqueIdInfo) == 56, "proc_uniqidentifierinfo layout");
constexpr int PidUniqueIdInfo = 17;
struct Known { uint64_t uniqueId; int32_t idVersion; Override value; std::string by, path; };
std::map<int32_t, Known> known;
std::map<std::string, std::string> bundleIds;   // app path -> CFBundleIdentifier

std::string bundleIdOf(const std::string &app) {
    auto it = bundleIds.find(app);
    if (it != bundleIds.end()) return it->second;
    std::string id;
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, reinterpret_cast<const UInt8 *>(app.data()),
                                                           CFIndex(app.size()), true);
    if (url) {
        if (CFBundleRef b = CFBundleCreate(nullptr, url)) {
            if (CFStringRef s = CFBundleGetIdentifier(b)) {
                char buffer[256];
                if (CFStringGetCString(s, buffer, sizeof(buffer), kCFStringEncodingUTF8)) id = buffer;
            }
            CFRelease(b);
        }
        CFRelease(url);
    }
    if (bundleIds.size() > 4096) bundleIds.clear();
    bundleIds[app] = id;
    return id;
}

std::string teamOf(int32_t pid) {
    std::string team;
    CFNumberRef n = CFNumberCreate(nullptr, kCFNumberSInt32Type, &pid);
    const void *keys[] = {kSecGuestAttributePid}, *values[] = {n};
    CFDictionaryRef attributes = CFDictionaryCreate(nullptr, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                                    &kCFTypeDictionaryValueCallBacks);
    SecCodeRef code = nullptr;
    if (attributes && SecCodeCopyGuestWithAttributes(nullptr, attributes, kSecCSDefaultFlags, &code) == errSecSuccess) {
        CFDictionaryRef info = nullptr;
        if (SecCodeCopySigningInformation(reinterpret_cast<SecStaticCodeRef>(code), kSecCSSigningInformation, &info) ==
                errSecSuccess && info) {
            if (auto s = static_cast<CFStringRef>(CFDictionaryGetValue(info, kSecCodeInfoTeamIdentifier))) {
                char buffer[64];
                if (CFStringGetCString(s, buffer, sizeof(buffer), kCFStringEncodingUTF8)) team = buffer;
            }
            CFRelease(info);
        }
        CFRelease(code);
    }
    if (attributes) CFRelease(attributes);
    CFRelease(n);
    return team;
}

const char *kindName(MatchKind k) { return KindKeys[unsigned(k)]; }

// One pass over the pid list. Returns true when the set of overrides changed.
bool scanProcesses() {
    static std::vector<pid_t> pids(4096);
    int count = proc_listallpids(pids.data(), int(pids.size() * sizeof(pid_t)));
    if (count <= 0) return false;
    if (size_t(count) >= pids.size()) { pids.resize(size_t(count) * 2); return false; }
    const bool team = needsTeam(active.apps);
    bool changed = false;
    std::map<int32_t, Known> next;
    for (int i = 0; i < count; ++i) {
        const pid_t pid = pids[size_t(i)];
        if (pid <= 0) continue;
        UniqueIdInfo u {};
        if (proc_pidinfo(pid, PidUniqueIdInfo, 0, &u, sizeof(u)) != int(sizeof(u))) continue;
        auto it = known.find(pid);
        // XNU exec_handle_sugid advances the pid version on exec. A process can keep its
        // unique id while its executable, signing team and task key change.
        if (it != known.end() && it->second.uniqueId == u.uniqueId && it->second.idVersion == u.idVersion) {
            next.emplace(pid, std::move(it->second));
            continue;
        }
        char path[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (proc_pidpath(pid, path, sizeof(path)) <= 0) continue;
        ProcessIdentity id {path, outermostApp(path), "", ""};
        if (!id.app.empty()) id.bundle = bundleIdOf(id.app);
        if (team) id.team = teamOf(pid);
        const AppRule *by = nullptr;
        const Override value = matchProcess(active.apps, id, &by);
        Known k {u.uniqueId, u.idVersion, value, by ? std::string(kindName(by->kind)) + ":" + by->match : "", path};
        if (value != Override::Auto) {
            logf("match pid=%d unique=%llu class=%s by=%s path=%s", pid, (unsigned long long)u.uniqueId, overrideName(value),
                 k.by.c_str(), path);
            changed = true;
        }
        next.emplace(pid, std::move(k));
    }
    for (auto &k : known)
        if (k.second.value != Override::Auto) {
            auto it = next.find(k.first);
            if (it == next.end() || it->second.uniqueId != k.second.uniqueId || it->second.idVersion != k.second.idVersion) {
                logf("gone pid=%d class=%s path=%s", k.first, overrideName(k.second.value), k.second.path.c_str());
                changed = true;
            }
        }
    known.swap(next);
    return changed;
}

std::vector<LiveOverride> liveOverrides() {
    std::vector<LiveOverride> live;
    for (auto &k : known)
        if (k.second.value != Override::Auto) live.push_back({k.first, k.second.uniqueId, k.second.idVersion, k.second.value});
    return live;
}

// ---- Mode ----
ModeSelector selector(5000);

// #361 F2: the BigSurfPower engine follows the selected mode (Rules.hpp powerModeFor). Its AC mode is the
// boot's bsp-mode=, read once at start.
PolicyMode bootPower = PolicyMode::Performance;
PowerModeSync powerSync;
void syncPowerMode() {
    const PolicyMode want = powerModeFor(selector, bootPower);
    if (!powerSync.due(want)) return;
    const char *name = modeName(want);
    const int error = sysctlbyname("kern.bigsurf_power.mode", nullptr, nullptr, const_cast<char *>(name), strlen(name)) ? errno : 0;
    powerSync.record(want, error);
    logf("power engine mode %s: %s", name, error ? strerror(error) : "accepted");
}
std::string powerModeText() {
    if (!powerSync.have()) return "power engine: not written yet (boot mode " + std::string(modeName(bootPower)) + ")";
    return std::string("power engine: wrote ") + modeName(powerSync.last()) + " (" +
           (powerSync.error() ? strerror(powerSync.error()) : "accepted") + "; boot mode " + modeName(bootPower) + ")";
}

// ---- Kext ----
enum class Kext { Unknown, Absent, Accepted, Rejected, Error };
Kext kext = Kext::Unknown;
std::string kextText = "not contacted";
PolicyReport lastReport {};
PolicyInput lastInput {};
bool haveInput;
uint32_t generation;
uint64_t lastPublishMs, lastRetryMs;
unsigned lastExcess;

// The kext's user client, opened once and kept: its close is the kext's "daemon gone" signal.
io_connect_t connection = IO_OBJECT_NULL;

kern_return_t openKext() {
    if (connection) return KERN_SUCCESS;
    io_service_t service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("BigSurfSched"));
    if (!service) return kIOReturnNotFound;
    const kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &connection);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) connection = IO_OBJECT_NULL;
    return kr;
}

Kext send(const PolicyInput &in, std::string &text) {
    PolicyReport r {};
    size_t size = sizeof(r);
    kern_return_t kr = openKext();
    if (kr == KERN_SUCCESS) kr = IOConnectCallStructMethod(connection, 0, &in, sizeof(in), &r, &size);
    if (kr != KERN_SUCCESS) {
        char buffer[96];
        snprintf(buffer, sizeof(buffer), "error: user client %#x", kr);
        text = kr == kIOReturnNotFound ? "absent" : kr == kIOReturnNotReady ? "error: profile mismatch (not ready)"
             : kr == kIOReturnExclusiveAccess ? "error: another client holds the kext" : buffer;
        if (kr == MACH_SEND_INVALID_DEST || kr == kIOReturnNotAttached) {   // the service went away
            IOServiceClose(connection);
            connection = IO_OBJECT_NULL;
        }
        return kr == kIOReturnNotFound ? Kext::Absent : Kext::Error;
    }
    if (size != sizeof(r) || r.version != PolicyReportVersion) { text = "error: report version"; return Kext::Error; }
    lastReport = r;
    char buffer[160];
    if (r.lastError != InputError::None) {
        snprintf(buffer, sizeof(buffer), "rejected: %s", inputErrorName(r.lastError));
        text = buffer;
        return Kext::Rejected;
    }
    snprintf(buffer, sizeof(buffer), "accepted gen=%u layout=%u p=%#x e=%#x overrides=%u stale=%u dropped=%u acting=%s",
             r.generation, r.layout, r.topology.p, r.topology.e, r.overrides, r.stale, r.dropped, r.acting ? "yes" : "no");
    text = buffer;
    return Kext::Accepted;
}

bool sameInput(PolicyInput a, PolicyInput b) {
    a.generation = b.generation = 0;
    return memcmp(&a, &b, sizeof(a)) == 0;
}

void publish(const char *reason) {
    unsigned excess = 0;
    PolicyInput in = makeInput(active, selector.effective(), generation + 1, liveOverrides(), &excess);
    const Topology topology = kext == Kext::Accepted ? lastReport.topology : DefaultTopology;
    const InputError e = validateInput(in, sizeof(in), topology);
    if (e != InputError::None) { logf("publish refused: input fails validation (%s)", inputErrorName(e)); return; }
    lastExcess = excess;
    if (haveInput && sameInput(in, lastInput)) return;
    ++generation;
    lastInput = in;
    haveInput = true;
    lastPublishMs = lastRetryMs = nowMs();
    kext = send(in, kextText);
    std::string list;
    for (unsigned i = 0; i < in.overrideCount && i < 16; ++i)
        list += (i ? " " : "") + std::to_string(in.overrides[i].pid) + ":" + overrideName(in.overrides[i].value);
    if (in.overrideCount > 16) list += " ...";
    logf("publish gen=%u reason=%s mode=%s%s parked=%#x overrides=%u [%s]%s kext=%s", in.generation, reason,
         modeName(in.mode), selector.owned() ? "(owner)" : "(auto)", in.parked, in.overrideCount, list.c_str(),
         excess ? (" excess=" + std::to_string(excess)).c_str() : "", kextText.c_str());
}

// While the kext is absent or failing, the last input is offered again every 10 s; only a change is logged.
void retry(uint64_t now) {
    if (!haveInput || kext == Kext::Accepted || kext == Kext::Rejected || now - lastRetryMs < 10000) return;
    lastRetryMs = now;
    std::string text;
    const Kext k = send(lastInput, text);
    if (k != kext || text != kextText) logf("kext now %s (gen=%u)", text.c_str(), lastInput.generation);
    kext = k;
    kextText = text;
}

// ---- Kext state (route, enable, guard and hook statistics live in the kext) ----
std::string kextString(const char *name) {
    char text[1536] = {};
    size_t size = sizeof(text) - 1;
    if (sysctlbyname(name, text, &size, nullptr, 0)) return std::string("unavailable (") + strerror(errno) + ")";
    return text;
}

int enableNow() {
    int value = -1;
    size_t size = sizeof(value);
    return sysctlbyname("kern.bigsurf_sched.enable", &value, &size, nullptr, 0) ? -1 : value;
}

int lastEnable = -2;
void watchEnable() {
    const int e = enableNow();
    if (e == lastEnable) return;
    if (lastEnable != -2 || e > 0)
        logf("kext enable %s", e < 0 ? "unavailable" : enableName(Enable(e)));
    lastEnable = e;
}

BootActivation activation;
std::string activationBoot;
struct ActivationIO {
    ActivationFacts sample() {
        ActivationFacts f;
        f.accepted = kext == Kext::Accepted;
        HookStats st {};
        size_t size = sizeof(st);
        if (sysctlbyname("kern.bigsurf_sched.stats", &st, &size, nullptr, 0) || size != sizeof(st) ||
            st.version != HookStatsVersion) return f;
        f.readable = true;
        f.installed = st.installed;
        f.enable = Enable(st.enable);
        f.shadowDecisions = st.decisions[InShadow];
        f.shadowErrors = st.shadowErrors;
        f.violations = st.violations;
        f.priorCalls = st.phaseCalls[InShadow] + st.phaseCalls[InEnforce];
        const std::string watchdog = kextString("kern.bigsurf_watchdog.status");
        f.watchdog = watchdogArmed(watchdog.c_str(), watchdog.size());
        return f;
    }
    int claim() { return claimActivationBoot("/private/var/run", activationBoot); }
    int write(int value) {
        return sysctlbyname("kern.bigsurf_sched.enable", nullptr, nullptr, &value, sizeof(value)) ? errno : 0;
    }
    void log(const char *message, int error) {
        logf("boot activation: %s%s%s", message, error ? ": " : "", error ? strerror(error) : "");
    }
} activationIO;

// ---- Control ----
std::string statusText() {
    std::string s = "bigsurf-schedd\n";
    s += "rules: " + rulesState + (trying.empty() ? "" : "; trying " + trying + " until restart") + "\n";
    char line[256];
    PolicyMode pm;
    uint64_t remaining = 0;
    snprintf(line, sizeof(line), "mode: %s (%s; auto %s)", modeName(selector.effective()), selector.owned() ? "owner" : "auto",
             modeName(selector.automatic()));
    s += line;
    if (selector.pending(pm, remaining, nowMs())) {
        snprintf(line, sizeof(line), "; auto -> %s in %llu ms", modeName(pm), (unsigned long long)remaining);
        s += line;
    }
    s += "\n" + powerText(power) + "\n";
    s += powerModeText() + "\n";
    s += "power engine status: " + kextString("kern.bigsurf_power.status").substr(0, 200) + "\n";
    snprintf(line, sizeof(line), "kext: %s\npublished: gen=%u %llu s ago overrides=%u excess=%u\n", kextText.c_str(),
             lastInput.generation, (unsigned long long)(haveInput ? (nowMs() - lastPublishMs) / 1000 : 0),
             lastInput.overrideCount, lastExcess);
    s += line;
    s += "kext guard: " + kextString("kern.bigsurf_sched.guard") + "\n";
    s += hookStatsText();
    unsigned n = 0;
    for (auto &k : known) n += k.second.value != Override::Auto;
    s += "overrides: " + std::to_string(n) + " live processes\n";
    return s;
}

std::string appList() {
    std::string s = "rules (" + std::string(trying.empty() ? opt.rules : trying) + "):\n";
    for (auto &r : active.apps) s += "  " + std::string(kindName(r.kind)) + " " + r.match + " " + overrideName(r.value) + "\n";
    if (active.apps.empty()) s += "  (none)\n";
    s += "live:\n";
    for (auto &k : known)
        if (k.second.value != Override::Auto)
            s += "  pid " + std::to_string(k.first) + " " + overrideName(k.second.value) + " by " + k.second.by + " " + k.second.path + "\n";
    return s;
}

std::vector<std::string> words(const std::string &line) {
    std::vector<std::string> out;
    std::string w;
    for (char c : line + "\t") {
        if (c == '\t') { if (!w.empty()) out.push_back(w); w.clear(); }
        else w += c;
    }
    return out;
}

void rulesChanged(const char *reason) {
    selector.setDebounce(active.debounceMs);
    known.clear();
    scanProcesses();
    publish(reason);
}

std::string command(const std::string &line, const std::string &payload) {
    const std::vector<std::string> w = words(line);
    std::string error;
    if (w.size() == 1 && w[0] == "status") return statusText();
    if (w.size() == 2 && w[0] == "mode") {
        if (w[1] == "auto") selector.setOwner(false, PolicyMode::Balanced);
        else {
            unsigned m = 0;
            while (m < ModeCount && w[1] != modeName(PolicyMode(m))) ++m;
            if (m == ModeCount) return "error: mode auto|performance|balanced|saver\n";
            selector.setOwner(true, PolicyMode(m));
        }
        logf("owner: mode %s", w[1].c_str());
        publish("owner-mode");
        syncPowerMode();
        return std::string("mode ") + modeName(selector.effective()) + (selector.owned() ? " (owner)\n" : " (auto)\n");
    }
    if (w.size() == 2 && w[0] == "app" && w[1] == "list") return appList();
    if (w.size() == 4 && w[0] == "app" && w[1] == "set") {
        AppRule rule {MatchKind::Bundle, w[2], Override::Auto};
        if (!parseOverride(w[3], rule.value)) return "error: class perf|eco|auto\n";
        if (w[2][0] == '/') rule.kind = MatchKind::Path;
        else if (w[2].compare(0, 5, "team:") == 0) { rule.kind = MatchKind::Team; rule.match = w[2].substr(5); }
        if (rule.match.empty()) return "error: empty match\n";
        // Edits the owner's file (the persisted rules), not a rules-try set; ends any try.
        Rules r = persisted;
        setAppRule(r, rule);
        if (!writeAtomic(opt.rules, serializeRules(r), error)) return "error: " + error + "\n";
        loadRules();
        logf("owner: app set %s %s %s; %s written", kindName(rule.kind), rule.match.c_str(), overrideName(rule.value),
             opt.rules.c_str());
        rulesChanged("app-set");
        return "app " + std::string(kindName(rule.kind)) + " " + rule.match + " " + overrideName(rule.value) + " saved to " + opt.rules + "\n";
    }
    if (w.size() == 2 && w[0] == "rules" && w[1] == "show") return serializeRules(active);
    if (w.size() == 3 && w[0] == "rules" && (w[1] == "apply" || w[1] == "try")) {
        Rules r;
        if (!parseRules(payload, r, error)) return "error: " + w[2] + ": " + error + "\n";
        if (w[1] == "apply") {
            if (!writeAtomic(opt.rules, payload, error)) return "error: " + error + "\n";   // the owner's text as given
            loadRules();
            logf("owner: rules apply %s; %s written", w[2].c_str(), opt.rules.c_str());
            rulesChanged("rules-apply");
            return "rules from " + w[2] + " saved to " + opt.rules + " and in force\n";
        }
        active = r;
        trying = w[2];
        logf("owner: rules try %s (until daemon restart)", w[2].c_str());
        rulesChanged("rules-try");
        return "rules from " + w[2] + " in force until the daemon restarts; " + opt.rules + " unchanged\n";
    }
    return "error: unknown command: " + line + "\n";
}

void serve(int listener) {
    const int fd = accept(listener, nullptr, nullptr);
    if (fd < 0) return;
    uid_t uid = 0;
    gid_t gid = 0;
    std::string request, reply;
    if (getpeereid(fd, &uid, &gid) || (uid != 0 && uid != geteuid())) {
        reply = "error: not allowed\n";
    } else {
        struct timeval tv {2, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char buffer[4096];
        ssize_t n;
        while ((n = read(fd, buffer, sizeof(buffer))) > 0 && request.size() < (1u << 20)) request.append(buffer, size_t(n));
        const size_t nl = request.find('\n');
        const std::string line = request.substr(0, nl);
        reply = command(line, nl == std::string::npos ? "" : request.substr(nl + 1));
    }
    for (size_t at = 0; at < reply.size();) {
        const ssize_t n = write(fd, reply.data() + at, reply.size() - at);
        if (n <= 0) break;
        at += size_t(n);
    }
    close(fd);
}

int listenOn(const std::string &path) {
    sockaddr_un a {};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof(a.sun_path)) return -1;
    memcpy(a.sun_path, path.c_str(), path.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    unlink(path.c_str());
    const mode_t old = umask(077);
    const bool ok = bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) == 0 && listen(fd, 8) == 0;
    umask(old);
    if (!ok) { close(fd); return -1; }
    return fd;
}

void onSignal(int) { stopping = 1; }

int usage() {
    fputs("usage: bigsurf-schedd [--rules <rules.json>] [--state-dir <dir>] [--socket <path>]\n", stderr);
    return 2;
}
}  // namespace

int main(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (i + 1 >= argc) return usage();
        if (a == "--rules") opt.rules = argv[++i];
        else if (a == "--state-dir") opt.state = argv[++i];
        else if (a == "--socket") opt.socket = argv[++i];
        else return usage();
    }
    setvbuf(stdout, nullptr, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa {};
    sa.sa_handler = onSignal;
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
    if (!mkdirs(opt.state)) { fprintf(stderr, "state dir %s: %s\n", opt.state.c_str(), strerror(errno)); return 1; }
    const int listener = listenOn(opt.socket);
    if (listener < 0) { fprintf(stderr, "socket %s: %s\n", opt.socket.c_str(), strerror(errno)); return 1; }
    int notifyFd = -1, token = 0;
    if (notify_register_file_descriptor(kIOPSNotifyPowerSource, &notifyFd, 0, &token) != NOTIFY_STATUS_OK) notifyFd = -1;

    logf("bigsurf-schedd stage 2 start pid=%d rules=%s state=%s socket=%s", getpid(), opt.rules.c_str(), opt.state.c_str(),
         opt.socket.c_str());
    loadRules();
    logf("rules: %s", rulesState.c_str());
    selector.setDebounce(active.debounceMs);
    {
        char args[1024] = {};
        size_t size = sizeof(args) - 1;
        bool autoEnable = false;
        if (!sysctlbyname("kern.bootargs", args, &size, nullptr, 0)) {
            bootPower = bootPowerMode(args);
            autoEnable = activationBootEnabled(args);
        } else logf("boot activation disabled: cannot read kern.bootargs: %s", strerror(errno));
        if (autoEnable) {
            char boot[128] = {};
            size = sizeof(boot) - 1;
            if (!sysctlbyname("kern.bootsessionuuid", boot, &size, nullptr, 0)) activationBoot = boot;
            else {
                autoEnable = false;
                logf("boot activation disabled: cannot read kern.bootsessionuuid: %s", strerror(errno));
            }
        }
        activation.configure(autoEnable, nowMs());
        logf("boot activation: %s", autoEnable ? "waiting for accepted policy, route and watchdog" : "disabled by boot arguments or unavailable boot identity");
        logf("power engine boot mode %s", modeName(bootPower));
    }

    uint64_t nextTick = 0;
    PowerState shown {};
    bool shownSet = false, started = false;
    while (!stopping) {
        pollfd fds[2] = {{listener, POLLIN, 0}, {notifyFd, POLLIN, 0}};
        const int ready = poll(fds, notifyFd >= 0 ? 2 : 1, 250);
        const uint64_t now = nowMs();
        bool readPowerNow = false;
        if (ready > 0 && (fds[1].revents & POLLIN)) {
            int t;
            if (read(notifyFd, &t, sizeof(t)) != sizeof(t)) notifyFd = -1;   // one token per notification
            readPowerNow = true;
        }
        bool overridesChanged = false, activationTick = false;
        if (now >= nextTick) {
            nextTick = now + 1000;
            activationTick = true;
            readPowerNow = true;
            overridesChanged = scanProcesses();
            watchEnable();
        }
        if (readPowerNow) {
            power = readPower();
            if (!shownSet || power.external != shown.external || power.lowPower != shown.lowPower ||
                (power.batteryPercent <= active.saverBatteryPercent) != (shown.batteryPercent <= active.saverBatteryPercent)) {
                logf("%s -> auto %s", powerText(power).c_str(), modeName(autoMode(power, active.saverBatteryPercent)));
                shown = power;
                shownSet = true;
            }
        }
        const PolicyMode before = selector.effective();
        if (selector.update(autoMode(power, active.saverBatteryPercent), now)) {
            if (started) logf("mode %s -> %s (auto, %s)", modeName(before), modeName(selector.effective()), powerText(power).c_str());
            publish(started ? "mode" : "start");
            started = true;
        } else if (overridesChanged) {
            publish("processes");
        }
        if (started) syncPowerMode();
        retry(now);
        if (activationTick) activation.tick(now, activationIO);
        if (ready > 0 && (fds[0].revents & POLLIN)) serve(listener);
    }
    logf("stop (signal); closing the kext connection: the kext returns to its built-in table");
    if (connection) IOServiceClose(connection);
    close(listener);
    unlink(opt.socket.c_str());
    return 0;
}
