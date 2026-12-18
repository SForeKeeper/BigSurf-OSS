// Exercise the daemon's app and trial commands against one simulated libproc process.
// An exec can replace its task without changing the pid or the matched rule.
#include <cassert>
#define main schedulerDaemonMain
#include "../bigsurf-schedd.cpp"
#undef main

namespace {
constexpr int Process = 170;
constexpr uint64_t Unique = 81;
int imageVersion = 1;
const char *executable = "/usr/sbin/notifyd";
uint64_t task = 0x1000;
PolicySnapshot installed {};
unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while (0)
}

int proc_listallpids(void *buffer, int size) {
    assert(size >= int(sizeof(pid_t)));
    *static_cast<pid_t *>(buffer) = Process;
    return 1;
}

int proc_pidinfo(int pid, int flavor, uint64_t, void *buffer, int size) {
    assert(pid == Process && flavor == PidUniqueIdInfo && size == sizeof(UniqueIdInfo));
    UniqueIdInfo id {};
    id.uniqueId = Unique;
    id.idVersion = imageVersion;
    memcpy(buffer, &id, sizeof(id));
    return size;
}

int proc_pidpath(int pid, void *buffer, uint32_t size) {
    assert(pid == Process);
    return int(strlcpy(static_cast<char *>(buffer), executable, size));
}

// Only the transport and proc-to-task resolution are doubled. The published input
// goes through the same validation, hash construction and lookup as a live snapshot.
kern_return_t IOConnectCallStructMethod(mach_port_t, uint32_t method, const void *input, size_t size,
                                         void *output, size_t *outputSize) {
    assert(method == 0 && *outputSize == sizeof(PolicyReport));
    auto resolve = [](int pid, uint64_t id, int32_t version) -> uint64_t {
        return pid == Process && id == Unique && version == imageVersion ? task : 0;
    };
    CHECK(buildSnapshot(installed, *static_cast<const PolicyInput *>(input), size, DefaultTopology,
                        uint8_t(Layout::B), 1, 1, resolve) == InputError::None);
    report(*static_cast<PolicyReport *>(output), installed);
    return KERN_SUCCESS;
}

int main() {
    char directory[] = "./process-rules-XXXXXX";
    CHECK(mkdtemp(directory));
    opt.rules = std::string(directory) + "/rules.json";
    connection = 1;
    command("app\tset\t/usr/sbin/notifyd\tperf", "");
    CHECK(lookup(installed, task) == Override::Perf);
    std::string owner, trial, error;
    CHECK(readFile(opt.rules, owner, error));

    Rules proposed = persisted;
    setAppRule(proposed, {MatchKind::Path, executable, Override::Eco});
    command("rules\ttry\tnotifyd-eco.json", serializeRules(proposed));
    CHECK(lookup(installed, task) == Override::Eco);
    CHECK(readFile(opt.rules, trial, error) && trial == owner);
    CHECK(!scanProcesses());

    uint64_t oldTask = task;
    task += 0x100;
    ++imageVersion;
    CHECK(scanProcesses());
    publish("processes");
    CHECK(lookup(installed, oldTask) == Override::Auto && lookup(installed, task) == Override::Eco);

    // XNU can exec an unmatched image after the daemon scans but before the kext resolves it.
    ++imageVersion;
    CHECK(scanProcesses());
    executable = "/bin/sleep";
    ++imageVersion;
    task += 0x100;
    publish("processes");
    CHECK(installed.stale == 1 && lookup(installed, task) == Override::Auto);
    CHECK(scanProcesses());
    publish("processes");
    CHECK(installed.overrides == 0);
    auto unchanged = generation;
    rulesChanged("unmatched reload");
    CHECK(generation == unchanged);
    executable = "/usr/sbin/notifyd";
    ++imageVersion;
    loadRules();
    rulesChanged("restart");
    CHECK(lookup(installed, task) == Override::Perf);
    command("app\tset\t/usr/sbin/notifyd\tauto", "");
    CHECK(lookup(installed, task) == Override::Auto);
    CHECK(unlink(opt.rules.c_str()) == 0 && rmdir(directory) == 0);
    printf("ProcessTests: %u checks passed\n", checks);
}
