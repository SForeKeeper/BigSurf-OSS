// Host tests for the daemon logic of #116 stage 1 (Rules.hpp): mode selection with the debounce and the
// owner override, the rules file, per-app matching and the PolicyInput the daemon publishes.
#include "../Rules.hpp"
#include "../Activation.hpp"
#include <cassert>
#include <cstdio>
#include <fstream>
#include <sstream>

static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while (0)

using namespace bss;

namespace {
void autoModes() {
    CHECK(autoMode({true, false, 80}, 20) == PolicyMode::Performance);
    CHECK(autoMode({false, false, 80}, 20) == PolicyMode::Balanced);
    CHECK(autoMode({false, false, 20}, 20) == PolicyMode::Saver);
    CHECK(autoMode({false, false, 21}, 20) == PolicyMode::Balanced);
    CHECK(autoMode({true, true, 80}, 20) == PolicyMode::Saver);      // Low Power Mode wins over the charger
    CHECK(autoMode({false, true, 90}, 20) == PolicyMode::Saver);
    CHECK(autoMode({true, false, 10}, 20) == PolicyMode::Performance);   // charging below the threshold
    CHECK(autoMode({true, false, -1}, 20) == PolicyMode::Performance);   // no battery
}

void debounce() {
    ModeSelector s(5000);
    CHECK(s.update(PolicyMode::Performance, 1000) && s.effective() == PolicyMode::Performance);   // first value at once
    // Unplugged at 2000: nothing before it has held 5 s.
    CHECK(!s.update(PolicyMode::Balanced, 2000));
    CHECK(!s.update(PolicyMode::Balanced, 6999) && s.effective() == PolicyMode::Performance);
    PolicyMode pending;
    uint64_t remaining = 0;
    CHECK(s.pending(pending, remaining, 6000) && pending == PolicyMode::Balanced && remaining == 1000);
    CHECK(s.update(PolicyMode::Balanced, 7000) && s.effective() == PolicyMode::Balanced);
    CHECK(!s.pending(pending, remaining, 7000));
    // A wobbling charger: back before 5 s, no change, and the timer restarts.
    CHECK(!s.update(PolicyMode::Performance, 8000));
    CHECK(!s.update(PolicyMode::Balanced, 9000));
    CHECK(!s.update(PolicyMode::Performance, 10000));
    CHECK(!s.update(PolicyMode::Performance, 14999));
    CHECK(s.update(PolicyMode::Performance, 15000) && s.effective() == PolicyMode::Performance);
    // A third value interrupting a pending one restarts the timer for the new value.
    CHECK(!s.update(PolicyMode::Balanced, 20000));
    CHECK(!s.update(PolicyMode::Saver, 22000));
    CHECK(!s.update(PolicyMode::Saver, 26999));
    CHECK(s.update(PolicyMode::Saver, 27000) && s.effective() == PolicyMode::Saver);
}

// #361 F2: the BigSurfPower engine's mode as the daemon writes it.
void powerMode() {
    const PolicyMode P = PolicyMode::Performance, B = PolicyMode::Balanced, S = PolicyMode::Saver;
    // Today's everyday boot has no bsp-mode: performance, as the engine's default.
    CHECK(bootPowerMode("") == P);
    CHECK(bootPowerMode("-v keepsyms=1 bsp-engine=1 -bsp-smc") == P);
    CHECK(bootPowerMode("bsp-engine=1 bsp-mode=balanced") == B);
    CHECK(bootPowerMode("bsp-mode=saver bsp-engine=1") == S);
    CHECK(bootPowerMode("bsp-mode=auto") == P && bootPowerMode("bsp-mode=") == P && bootPowerMode("bsp-mode=fast") == P);
    CHECK(bootPowerMode("xbsp-mode=saver") == P);                                  // whole tokens only
    CHECK(bootPowerMode("bsp-mode=balanced bsp-mode=saver") == B);                 // first occurrence, as the kext
    // On AC the boot mode stands, battery and Low Power Mode override it, the owner overrides all.
    ModeSelector s(5000);
    s.update(autoMode({true, false, 80}, 20), 0);
    CHECK(powerModeFor(s, P) == P && powerModeFor(s, B) == B);
    s.update(autoMode({false, false, 80}, 20), 1000);
    s.update(autoMode({false, false, 80}, 20), 6000);
    CHECK(powerModeFor(s, P) == B && powerModeFor(s, B) == B);
    s.update(autoMode({false, true, 80}, 20), 7000);
    s.update(autoMode({false, true, 80}, 20), 12000);
    CHECK(powerModeFor(s, P) == S);
    s.setOwner(true, P);
    CHECK(powerModeFor(s, B) == P);                    // owner's performance is performance, not the boot mode
    s.setOwner(true, B);
    CHECK(powerModeFor(s, P) == B);
    s.setOwner(false, B);
    s.update(autoMode({true, false, 80}, 20), 13000);
    s.update(autoMode({true, false, 80}, 20), 18000);
    CHECK(powerModeFor(s, B) == B);                    // back on AC: the boot's mode again
    // One write per change, also when refused; no retry of the same mode.
    PowerModeSync w;
    CHECK(w.due(P));
    w.record(P, 2 /* ENOENT: engine off */);
    CHECK(!w.due(P) && w.due(B) && w.error() == 2 && w.writes() == 1);
    w.record(B, 0);
    CHECK(!w.due(B) && w.due(P) && w.last() == B && w.error() == 0 && w.writes() == 2);
}

void owner() {
    ModeSelector s(5000);
    CHECK(!s.setOwner(true, PolicyMode::Saver));       // nothing applied yet: the first update decides
    CHECK(s.update(PolicyMode::Performance, 0) && s.effective() == PolicyMode::Saver && s.owned());
    CHECK(!s.setOwner(true, PolicyMode::Saver));
    // The automatic mode keeps being tracked underneath the owner's.
    CHECK(!s.update(PolicyMode::Balanced, 1000));
    CHECK(!s.update(PolicyMode::Balanced, 6000) && s.automatic() == PolicyMode::Balanced && s.effective() == PolicyMode::Saver);
    CHECK(s.setOwner(false, PolicyMode::Balanced) && s.effective() == PolicyMode::Balanced);
    CHECK(s.setOwner(true, PolicyMode::Performance) && s.effective() == PolicyMode::Performance);
    CHECK(!s.setOwner(true, PolicyMode::Performance));
}

std::string readDefault() {
    std::ifstream f(BSS_RULES_DEFAULT);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

bool sameTable(const ModeTable &a, const ModeTable &b) {
    if (a.parked != b.parked) return false;
    for (unsigned c = 0; c < RuleClasses; ++c)
        if (a.rule[c].prefer != b.rule[c].prefer || a.rule[c].spill != b.rule[c].spill ||
            a.rule[c].displace != b.rule[c].displace || a.rule[c].leave != b.rule[c].leave)
            return false;
    return true;
}

void rulesFile() {
    // The shipped file is the 3.2 table.
    Rules r;
    std::string error;
    CHECK(parseRules(readDefault(), r, error));
    for (unsigned m = 0; m < ModeCount; ++m) CHECK(sameTable(r.tables[m], DefaultTables[m]));
    CHECK(r.leaveMinUs == 2000 && r.ipiMinUs == 500 && r.unparkQueue == 2 && r.saverBatteryPercent == 20 &&
          r.debounceMs == 5000 && r.apps.empty());

    // Round trip through what `app set` writes.
    setAppRule(r, {MatchKind::Bundle, "com.example.Editor", Override::Perf});
    setAppRule(r, {MatchKind::Path, "/Applications/Some Tool.app", Override::Eco});
    setAppRule(r, {MatchKind::Team, "ABCDE12345", Override::Eco});
    setAppRule(r, {MatchKind::Bundle, "com.example.Editor", Override::Auto});   // replaces, does not append
    r.tables[1].rule[1] = {Prefer::E, Spill::Never, 0, 1};
    Rules back;
    CHECK(parseRules(serializeRules(r), back, error));
    CHECK(back.apps.size() == 3 && back.apps[0].value == Override::Auto && back.apps[1].match == "/Applications/Some Tool.app" &&
          back.apps[2].kind == MatchKind::Team);
    for (unsigned m = 0; m < ModeCount; ++m) CHECK(sameTable(back.tables[m], r.tables[m]));

    // A mode left out keeps 3.2; a partial mode is refused.
    CHECK(parseRules("{\"modes\": {\"saver\": {\"interactive\": \"P now\", \"default\": \"any\", \"utility\": \"any\", "
                     "\"background\": \"E never\"}}}", back, error));
    CHECK(back.tables[2].parked == 0 && back.tables[2].rule[0].displace == 0 && sameTable(back.tables[0], DefaultTables[0]));
    const char *bad[] = {
        "", "[]", "{\"version\": 2}", "{\"unknown\": 1}", "{\"modes\": {\"turbo\": {}}}",
        "{\"modes\": {\"saver\": {\"interactive\": \"P now\"}}}",
        "{\"modes\": {\"saver\": {\"interactive\": \"X now\", \"default\": \"any\", \"utility\": \"any\", \"background\": \"any\"}}}",
        "{\"modes\": {\"saver\": {\"interactive\": \"P leave displace\", \"default\": \"any\", \"utility\": \"any\", \"background\": \"any\"}}}",
        "{\"modes\": {\"saver\": {\"interactive\": \"any\", \"default\": \"any\", \"utility\": \"any\", \"background\": \"any\", \"parked\": [0, 1, 2, 3]}}}",
        "{\"modes\": {\"saver\": {\"interactive\": \"any\", \"default\": \"any\", \"utility\": \"any\", \"background\": \"any\", \"parked\": [8]}}}",
        "{\"thresholds\": {\"leave_min_us\": 2000000}}", "{\"thresholds\": {\"unpark_queue\": 0}}",
        "{\"thresholds\": {\"leave_min_us\": 1.5}}", "{\"apps\": [{\"bundle\": \"a\"}]}",
        "{\"apps\": [{\"bundle\": \"a\", \"class\": \"fast\"}]}", "{\"apps\": [{\"name\": \"a\", \"class\": \"eco\"}]}",
        "{\"apps\": [{\"bundle\": \"a\", \"path\": \"/b\", \"class\": \"eco\"}]}", "{\"apps\": []} x",
    };
    for (const char *text : bad) {
        error.clear();
        CHECK(!parseRules(text, back, error) && !error.empty());
    }
}

void matching() {
    std::vector<AppRule> rules = {
        {MatchKind::Path, "/Applications/Big Editor.app/Contents/Frameworks/Renderer.app/Contents/MacOS/Renderer", Override::Auto},
        {MatchKind::Bundle, "com.example.Editor", Override::Perf},
        {MatchKind::Team, "ABCDE12345", Override::Eco},
        {MatchKind::Path, "/usr/local/bin/indexer", Override::Eco},
    };
    const std::string mainPath = "/Applications/Big Editor.app/Contents/MacOS/Big Editor";
    const std::string helper = "/Applications/Big Editor.app/Contents/Frameworks/Helper.app/Contents/MacOS/Helper";
    CHECK(outermostApp(mainPath) == "/Applications/Big Editor.app" && outermostApp(helper) == "/Applications/Big Editor.app");
    CHECK(outermostApp("/usr/bin/true").empty());
    const AppRule *by = nullptr;
    // A helper follows its app's bundle rule.
    CHECK(matchProcess(rules, {helper, outermostApp(helper), "com.example.Editor", ""}, &by) == Override::Perf && by == &rules[1]);
    // The first rule in file order decides, `auto` included.
    const std::string renderer = rules[0].match;
    CHECK(matchProcess(rules, {renderer, outermostApp(renderer), "com.example.Editor", ""}, &by) == Override::Auto && by == &rules[0]);
    CHECK(matchProcess(rules, {"/opt/x/tool", "", "", "ABCDE12345"}, &by) == Override::Eco && by == &rules[2]);
    CHECK(matchProcess(rules, {"/usr/local/bin/indexer", "", "", ""}, &by) == Override::Eco && by == &rules[3]);
    CHECK(matchProcess(rules, {"/usr/local/bin/other", "", "", ""}, &by) == Override::Auto && by == nullptr);
    // A path rule may name the app bundle.
    std::vector<AppRule> app = {{MatchKind::Path, "/Applications/Big Editor.app", Override::Eco}};
    CHECK(matchProcess(app, {helper, outermostApp(helper), "", ""}, nullptr) == Override::Eco);
    CHECK(needsTeam(rules) && !needsTeam(app));
}

// A live helper shares its outer app's rule. The resolver doubles proc_find/proc_task
// for one process incarnation; a reused pid must return to the thread's own class.
void appPlacement() {
    Rules rules;
    ProcessIdentity helper {"/Apps/Editor.app/Contents/Helpers/render", "/Apps/Editor.app", "local.editor", ""};
    uint64_t liveId = 81;
    auto resolve = [&](int pid, uint64_t id, int32_t) -> uint64_t { return pid == 20 && id == liveId ? 0x1000 : 0; };
    WakeView cores {};
    cores.idle = 0xff;
    cores.hint = -1;
    auto placement = [&](Override setting) {
        setAppRule(rules, {MatchKind::Bundle, helper.bundle, setting});
        Override matched = matchProcess(rules.apps, helper, nullptr);
        PolicyInput input = makeInput(rules, PolicyMode::Balanced, 1, {{20, 81, 1, matched}}, nullptr);
        PolicySnapshot snapshot {};
        CHECK(buildSnapshot(snapshot, input, sizeof(input), DefaultTopology, uint8_t(Layout::B), 1, 1, resolve) == InputError::None);
        PClass cls = classify({20, 20, PerfUtility, 0}, lookup(snapshot, 0x1000));
        return decideWake(snapshot.topology, snapshot.knobs, snapshot.rules[row(cls)], cls, 20, cores).cpu;
    };
    CHECK(placement(Override::Perf) == 0);
    CHECK(placement(Override::Eco) == 4);
    CHECK(placement(Override::Auto) == 4);
    ++liveId;
    CHECK(placement(Override::Perf) == 4);
}

void input() {
    Rules r;
    std::vector<LiveOverride> live;
    for (int i = 0; i < int(MaxOverrides) + 3; ++i) live.push_back({100 + i, uint64_t(5000 + i), 1, i % 2 ? Override::Eco : Override::Perf});
    live.push_back({90, 4000, 1, Override::Auto});
    unsigned excess = 0;
    PolicyInput in = makeInput(r, PolicyMode::Saver, 9, live, &excess);
    CHECK(excess == 3 && in.overrideCount == MaxOverrides && in.generation == 9 && in.mode == PolicyMode::Saver);
    CHECK(in.parked == 0x0c && in.rules[1].prefer == Prefer::E && in.leaveMinUs == 2000 && in.unparkQueue == 2);
    // What the daemon builds passes the kext's validation, in every mode.
    for (unsigned m = 0; m < ModeCount; ++m) {
        in = makeInput(r, PolicyMode(m), 1, live, nullptr);
        CHECK(validateInput(in, sizeof(in), DefaultTopology) == InputError::None);
    }
}
// Runs the production activation controller and claim filesystem operations, with the real kernel
// transition decision compiled against sampled inputs (no IOKit or scheduler execution on the host).
struct ActivationIO {
    ActivationFacts facts;
    std::string directory, boot = "test-boot";
    std::vector<int> writes;
    unsigned samples = 0, claims = 0, logs = 0;
    int writeError = 0, claimError = 0;
    ActivationIO() {
        char path[] = "/tmp/bigsurf-116-activation-XXXXXX";
        const char *made = mkdtemp(path);
        CHECK(made != nullptr);
        directory = made;
        facts.accepted = facts.readable = facts.installed = facts.watchdog = true;
    }
    ~ActivationIO() {
        unlink((directory + "/bigsurf-sched-auto-" + boot).c_str());
        rmdir(directory.c_str());
    }
    ActivationFacts sample() { ++samples; return facts; }
    int claim() {
        ++claims;
        return claimError ? claimError : claimActivationBoot(directory, boot, geteuid());
    }
    int write(int value) {
        // Every attempted write, even one refused by the kernel, already owns the boot marker.
        CHECK(claimActivationBoot(directory, boot, geteuid()) == EEXIST);
        writes.push_back(value);
        if (writeError) return writeError;
        struct Armed { bool value; bool operator()() { return value; } } armed {facts.watchdog};
        Enable next = Enable::Off;
        const EnforceGate gate {facts.shadowDecisions, facts.shadowErrors, facts.violations};
        const EnableResult result = decideEnable(facts.enable, value, facts.installed, gate, armed, next);
        if (result == EnableResult::Ok || result == EnableResult::Unchanged) { facts.enable = next; return 0; }
        return result == EnableResult::WatchdogNotArmed ? EBUSY : result == EnableResult::NotInstalled ? ENODEV : EPERM;
    }
    void log(const char *, int) { ++logs; }
};

void activationBootArgs() {
    CHECK(activationBootEnabled(""));
    CHECK(activationBootEnabled("bigsurf-sched=1 bsp-mode=performance"));
    CHECK(!activationBootEnabled("bigsurf-sched-auto=0"));
    CHECK(!activationBootEnabled("foo=1 bigsurf-sched-auto=0 bar=1"));
    CHECK(activationBootEnabled("x-bigsurf-sched-auto=0 bigsurf-sched-auto=01"));
    CHECK(activationBootEnabled("bigsurf-sched-auto=1 bigsurf-sched-auto=0"));
    CHECK(!activationBootEnabled("bigsurf-sched-auto=0 bigsurf-sched-auto=1"));
    CHECK(!activationBootEnabled("bigsurf-sched=0"));
    CHECK(!activationBootEnabled("bigsurf-sched=observe"));
    CHECK(!activationBootEnabled("bigsurf-sched=invalid"));
    CHECK(!activationBootEnabled("bigsurf-sched="));
    CHECK(!activationBootEnabled("bigsurf-sched=observe bigsurf-sched=1"));
    CHECK(activationBootEnabled("other-bigsurf-sched=0 bigsurf-sched-auto=10"));
    ActivationIO io;
    BootActivation a;
    a.configure(activationBootEnabled("bigsurf-sched-auto=0"), 0);
    a.tick(1000, io);
    CHECK(a.done() && io.samples == 0 && io.claims == 0 && io.writes.empty());
}

void activationClaims() {
    ActivationIO io;
    CHECK(claimActivationBoot(io.directory, "", geteuid()) == EINVAL);
    CHECK(claimActivationBoot(io.directory, "../escape", geteuid()) == EINVAL);
    CHECK(claimActivationBoot(io.directory, io.boot, geteuid() + 1) == EPERM);
    struct stat dirStat {};
    CHECK(stat(io.directory.c_str(), &dirStat) == 0);
    const gid_t dirGroup = dirStat.st_gid; // Inherited from the parent directory, not the caller's group.
    CHECK(chmod(io.directory.c_str(), 0770) == 0);
    CHECK(claimActivationBoot(io.directory, io.boot, geteuid(), dirGroup + 1) == EPERM);
    CHECK(chmod(io.directory.c_str(), 0702) == 0);
    CHECK(claimActivationBoot(io.directory, io.boot, geteuid(), dirGroup) == EPERM);
    // Group write is accepted for the trusted group, as macOS ships /private/var/run (root:daemon 0775).
    CHECK(chmod(io.directory.c_str(), 0775) == 0);
    CHECK(claimActivationBoot(io.directory, "group-boot", geteuid(), dirGroup) == 0);
    CHECK(unlink((io.directory + "/bigsurf-sched-auto-group-boot").c_str()) == 0);
    CHECK(chmod(io.directory.c_str(), 0700) == 0);
    const std::string link = io.directory + "-link";
    CHECK(symlink(io.directory.c_str(), link.c_str()) == 0);
    CHECK(claimActivationBoot(link, io.boot, geteuid()) != 0);
    CHECK(unlink(link.c_str()) == 0);
    CHECK(io.claim() == 0);
    struct stat st {};
    CHECK(lstat((io.directory + "/bigsurf-sched-auto-" + io.boot).c_str(), &st) == 0);
    CHECK(st.st_uid == geteuid() && (st.st_mode & 0777) == 0600);
    CHECK(io.claim() == EEXIST);
    CHECK(claimActivationBoot(io.directory, "different-boot", geteuid()) == 0);
    CHECK(unlink((io.directory + "/bigsurf-sched-auto-different-boot").c_str()) == 0);
    // A crash after claim but before the first write must suppress a new daemon too.
    BootActivation restart;
    restart.configure(true, 0);
    restart.tick(0, io);
    CHECK(restart.done() && io.writes.empty());
}

void activationFlow() {
    ActivationIO io;
    BootActivation a;
    a.configure(true, 100);
    a.tick(100, io);
    CHECK(io.writes == std::vector<int>{1} && !a.done());
    io.facts.shadowDecisions = 10;
    a.tick(60099, io);
    CHECK(io.writes.size() == 1);
    a.tick(60100, io);
    CHECK(a.done() && io.writes == (std::vector<int>{1, 2}) && io.facts.enable == Enable::Enforce);
    // Owner off after success is never reconciled, including launchd KeepAlive restart.
    io.facts.enable = Enable::Off;
    a.tick(70000, io);
    CHECK(io.writes.size() == 2);
    BootActivation restart;
    restart.configure(true, 70000);
    restart.tick(70000, io);
    CHECK(restart.done() && io.writes.size() == 2);
}

void activationStops() {
    for (int reason = 0; reason < 6; ++reason) {
        ActivationIO io;
        BootActivation a;
        a.configure(true, 0);
        a.tick(0, io);
        io.facts.shadowDecisions = 1;
        if (reason == 0) io.facts.enable = Enable::Off;
        if (reason == 1) io.facts.enable = Enable::Enforce; // externally changed: do not take over
        if (reason == 2) io.facts.violations = 1;
        if (reason == 3) io.facts.shadowErrors = 1;
        if (reason == 4) io.facts.readable = false;
        if (reason == 5) io.writeError = EPERM;
        a.tick(60000, io);
        CHECK(a.done() && io.writes.size() == (reason == 5 ? 2u : 1u));
        io.facts.enable = Enable::Off;
        io.facts.violations = io.facts.shadowErrors = 0;
        io.facts.readable = true;
        io.writeError = 0;
        const size_t writes = io.writes.size();
        a.tick(70000, io);
        BootActivation restart;
        restart.configure(true, 70000);
        restart.tick(70000, io);
        CHECK(restart.done() && io.writes.size() == writes);
    }
    for (Enable external : {Enable::Shadow, Enable::Enforce}) {
        ActivationIO io;
        io.facts.enable = external;
        BootActivation a;
        a.configure(true, 0);
        a.tick(0, io);
        CHECK(a.done() && io.writes.empty() && io.claims == 1);
        io.facts.enable = Enable::Off;
        a.configure(true, 1);
        a.tick(1, io);
        CHECK(a.done() && io.writes.empty());
    }
    for (int reason = 0; reason < 2; ++reason) {
        ActivationIO io;
        io.facts.violations = reason == 0 ? 1 : 0;
        io.facts.priorCalls = reason == 1 ? 1 : 0;
        BootActivation a;
        a.configure(true, 0);
        a.tick(0, io);
        CHECK(a.done() && io.writes.empty());
    }
}

void activationBounds() {
    for (int reason = 0; reason < 4; ++reason) {
        ActivationIO io;
        if (reason == 0) io.facts.accepted = false;
        if (reason == 1) io.facts.installed = false; // observe/profile/layout/guard stock
        if (reason == 2) io.facts.watchdog = false;
        if (reason == 3) io.facts.readable = false;
        BootActivation a;
        a.configure(true, 0);
        a.tick(0, io);
        a.tick(119999, io);
        CHECK(!a.done() && io.writes.empty() && io.claims == 1);
        a.tick(120000, io);
        CHECK(a.done() && io.writes.empty());
        io.facts.accepted = io.facts.installed = io.facts.watchdog = io.facts.readable = true;
        BootActivation restart;
        restart.configure(true, 120001);
        restart.tick(120001, io);
        CHECK(restart.done() && io.writes.empty());
    }
    for (int reason = 0; reason < 2; ++reason) {
        ActivationIO io;
        BootActivation a;
        a.configure(true, 0);
        a.tick(0, io);
        io.facts.shadowDecisions = reason == 0 ? 0 : 1;
        io.facts.watchdog = false;
        for (uint64_t now = 60000; now < 180000; now += 5000) {
            a.tick(now, io);
            a.tick(now + 1, io); // no extra writes between the existing 5 s attempts
        }
        CHECK(!a.done() && io.writes.size() == (reason == 0 ? 1u : 25u));
        a.tick(180000, io);
        CHECK(a.done() && io.facts.enable == Enable::Shadow);
    }
    for (int reason = 0; reason < 2; ++reason) {
        ActivationIO io;
        if (reason == 0) io.claimError = EACCES;
        else io.writeError = EBUSY; // race: watchdog ceased being armed before first write
        BootActivation a;
        a.configure(true, 0);
        a.tick(0, io);
        CHECK(a.done() && io.writes.size() == (reason == 0 ? 0u : 1u));
        io.writeError = io.claimError = 0;
        a.tick(5000, io);
        CHECK(a.done() && io.claims == 1);
    }
}
}  // namespace

int main() {
    autoModes();
    debounce();
    powerMode();
    owner();
    rulesFile();
    matching();
    appPlacement();
    input();
    activationBootArgs();
    activationClaims();
    activationFlow();
    activationStops();
    activationBounds();
    printf("RulesTests: %u checks passed\n", checks);
    return 0;
}
