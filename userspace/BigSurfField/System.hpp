// System.hpp (Field F2a, #881): the Sources and Sink of the running system (sysctl, IOKit, files, libproc, Mach,
// child processes). Only bigsurf-field.cpp includes it; the tests run Snapshot.hpp against doubles instead.
#pragma once

#include "Detectors.hpp"
#include "Sampler.hpp"
#include "Snapshot.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <notify.h>
#include <IOKit/IOKitLib.h>
#include <dirent.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <pthread/spawn.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <map>
#include <string>
#include <thread>
#include <vector>

extern char **environ;

namespace bsf {

inline std::string cf_string(CFStringRef s)
{
    if (!s) return "";
    CFIndex n = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    std::string out(size_t(n), '\0');
    if (!CFStringGetCString(s, &out[0], n, kCFStringEncodingUTF8)) return "";
    out.resize(strlen(out.c_str()));
    return out;
}

inline std::string cf_json(CFTypeRef v, int depth = 0)
{
    if (!v || depth > 12) return "null";
    CFTypeID t = CFGetTypeID(v);
    if (t == CFStringGetTypeID()) return jstr(cf_string(CFStringRef(v)));
    if (t == CFBooleanGetTypeID()) return CFBooleanGetValue(CFBooleanRef(v)) ? "true" : "false";
    if (t == CFNumberGetTypeID()) {
        if (CFNumberIsFloatType(CFNumberRef(v))) {
            double d = 0;
            CFNumberGetValue(CFNumberRef(v), kCFNumberDoubleType, &d);
            return jnum(d);
        }
        long long x = 0;
        CFNumberGetValue(CFNumberRef(v), kCFNumberLongLongType, &x);
        return std::to_string(x);
    }
    if (t == CFDataGetTypeID()) {
        CFIndex n = CFDataGetLength(CFDataRef(v));
        const uint8_t *p = CFDataGetBytePtr(CFDataRef(v));
        std::string hex = "\"<";
        for (CFIndex i = 0; i < std::min<CFIndex>(n, 1024); i++) {
            char b[4];
            snprintf(b, sizeof b, "%02x", p[i]);
            hex += b;
        }
        return hex + (n > 1024 ? "...>\"" : ">\"");
    }
    if (t == CFArrayGetTypeID()) {
        std::string out = "[";
        for (CFIndex i = 0; i < CFArrayGetCount(CFArrayRef(v)); i++)
            out += (i ? "," : "") + cf_json(CFArrayGetValueAtIndex(CFArrayRef(v), i), depth + 1);
        return out + "]";
    }
    if (t == CFDictionaryGetTypeID()) {
        CFIndex n = CFDictionaryGetCount(CFDictionaryRef(v));
        std::vector<const void *> keys{}, vals{}; keys.resize(size_t(n)); vals.resize(size_t(n));
        CFDictionaryGetKeysAndValues(CFDictionaryRef(v), keys.data(), vals.data());
        std::map<std::string, std::string> sorted;
        for (CFIndex i = 0; i < n; i++)
            if (CFGetTypeID(keys[size_t(i)]) == CFStringGetTypeID())
                sorted[cf_string(CFStringRef(keys[size_t(i)]))] = cf_json(vals[size_t(i)], depth + 1);
        std::string out = "{";
        for (const auto &kv : sorted) out += (out.size() > 1 ? "," : "") + jstr(kv.first) + ":" + kv.second;
        return out + "}";
    }
    if (t == CFDateGetTypeID()) return jnum(CFDateGetAbsoluteTime(CFDateRef(v)) + kCFAbsoluteTimeIntervalSince1970);
    return "null";
}

// An entry's properties wanted by keys, as a JSON object ("{}" when none).
inline std::string entry_props(io_registry_entry_t e, const std::string &keys)
{
    CFMutableDictionaryRef props = nullptr;
    if (IORegistryEntryCreateCFProperties(e, &props, kCFAllocatorDefault, 0) != KERN_SUCCESS || !props) return "{}";
    CFIndex n = CFDictionaryGetCount(props);
    std::vector<const void *> k{}, v{}; k.resize(size_t(n)); v.resize(size_t(n));
    CFDictionaryGetKeysAndValues(props, k.data(), v.data());
    std::map<std::string, std::string> sorted;
    for (CFIndex i = 0; i < n; i++) {
        if (CFGetTypeID(k[size_t(i)]) != CFStringGetTypeID()) continue;
        std::string name = cf_string(CFStringRef(k[size_t(i)]));
        if (key_wanted(keys, name)) sorted[name] = cf_json(v[size_t(i)]);
    }
    CFRelease(props);
    std::string out = "{";
    for (const auto &kv : sorted) out += (out.size() > 1 ? "," : "") + jstr(kv.first) + ":" + kv.second;
    return out + "}";
}

inline uint64_t ns_to_ticks(uint64_t ns)
{
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return ns * tb.denom / tb.numer;
}

inline double ticks_to_s(uint64_t t)
{
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return double(t) * tb.numer / tb.denom / 1e9;
}

inline uid_t console_uid()
{
    struct stat st;
    return stat("/dev/console", &st) ? 0 : st.st_uid;
}

// stdout of a short child (at most `timeout_s`), "" on failure
inline std::string run_capture(const std::vector<std::string> &argv, int timeout_s);

class SystemSources final : public Sources {
public:
    explicit SystemSources(uint64_t mark_tick) : mark(mark_tick) {}

    int sysctl(const std::string &name, std::string &out) override
    {
        size_t len = 0;
        if (sysctlbyname(name.c_str(), nullptr, &len, nullptr, 0)) return errno;
        for (int tries = 0; tries < 3; tries++) {
            len = len + len / 4 + 4096;
            out.assign(len, '\0');
            if (!sysctlbyname(name.c_str(), &out[0], &len, nullptr, 0)) {
                out.resize(len);
                return 0;
            }
            if (errno != ENOMEM) return errno;
        }
        return ENOMEM;
    }

    int registry(const std::string &cls, const std::string &keys, bool root, std::string &json) override
    {
        if (root) {
            io_registry_entry_t r = IORegistryGetRootEntry(kIOMainPortDefault);
            if (!r) return ENOENT;
            json = entry_props(r, keys);
            IOObjectRelease(r);
            json += "\n";
            return json.size() > 3 ? 0 : ENOATTR;
        }
        io_iterator_t it = 0;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(cls.c_str()), &it) != KERN_SUCCESS)
            return ENOENT;
        std::string out = "[";
        int n = 0;
        bool any = false;
        for (io_object_t o; (o = IOIteratorNext(it)); IOObjectRelease(o)) {
            io_name_t c = "", nm = "";
            IOObjectGetClass(o, c);
            IORegistryEntryGetName(o, nm);
            std::string p = entry_props(o, keys);
            any = any || p.size() > 2;
            out += std::string(n++ ? "," : "") + JObj().str("class", c).str("name", nm).raw("properties", p).done();
        }
        IOObjectRelease(it);
        if (!n) return ENOENT;
        json = out + "]\n";
        return any ? 0 : ENOATTR;
    }

    int file_tail(const std::string &path, size_t max, std::string &out) override
    {
        int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return errno;
        struct stat st;
        if (fstat(fd, &st)) { int e = errno; close(fd); return e; }
        off_t from = st.st_size > off_t(max) ? st.st_size - off_t(max) : 0;
        out.assign(size_t(st.st_size - from), '\0');
        ssize_t got = pread(fd, &out[0], out.size(), from);
        int e = got < 0 ? errno : 0;
        close(fd);
        if (got >= 0) out.resize(size_t(got));
        return e;
    }

    int listing(const std::string &dir, const std::string &prefix, size_t max, std::string &out) override
    {
        DIR *d = opendir(dir.c_str());
        if (!d) return errno;
        struct Row { long mtime; long long size; std::string name; };
        std::vector<Row> rows;
        while (dirent *e = readdir(d)) {
            std::string n = e->d_name;
            if (n == "." || n == ".." || n.compare(0, prefix.size(), prefix) != 0) continue;
            struct stat st;
            if (lstat((dir + "/" + n).c_str(), &st)) continue;
            rows.push_back({long(st.st_mtime), (long long)st.st_size, n});
        }
        closedir(d);
        std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.mtime > b.mtime; });
        out = "# mtime size name (" + std::to_string(rows.size()) + " entries, newest first)\n";
        for (size_t i = 0; i < rows.size() && i < max; i++)
            out += std::to_string(rows[i].mtime) + " " + std::to_string(rows[i].size) + " " + rows[i].name + "\n";
        return 0;
    }

    int mach(const std::string &what, std::string &out) override
    {
        if (what == "console") {
            out = "uid=" + std::to_string(console_uid()) + "\n";
            return 0;
        }
        if (what == "cpu-ticks") {
            natural_t n = 0;
            processor_info_array_t info = nullptr;
            mach_msg_type_number_t cnt = 0;
            if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &n, &info, &cnt) != KERN_SUCCESS)
                return EIO;
            out = "{\"order\":[\"user\",\"system\",\"idle\",\"nice\"],\"cpus\":[";
            auto *load = reinterpret_cast<processor_cpu_load_info_t>(info);
            for (natural_t i = 0; i < n; i++)
                out += std::string(i ? "," : "") + "[" + std::to_string(load[i].cpu_ticks[CPU_STATE_USER]) + "," +
                       std::to_string(load[i].cpu_ticks[CPU_STATE_SYSTEM]) + "," +
                       std::to_string(load[i].cpu_ticks[CPU_STATE_IDLE]) + "," +
                       std::to_string(load[i].cpu_ticks[CPU_STATE_NICE]) + "]";
            out += "]}\n";
            vm_deallocate(mach_task_self(), vm_address_t(info), vm_size_t(cnt) * sizeof(integer_t));
            return 0;
        }
        if (what == "vm") {
            vm_statistics64_data_t s;
            mach_msg_type_number_t cnt = HOST_VM_INFO64_COUNT;
            if (host_statistics64(mach_host_self(), HOST_VM_INFO64, host_info64_t(&s), &cnt) != KERN_SUCCESS) return EIO;
            vm_size_t page = 0;
            host_page_size(mach_host_self(), &page);
            out = JObj().u64("page_size", page).u64("free", s.free_count).u64("active", s.active_count)
                      .u64("inactive", s.inactive_count).u64("wired", s.wire_count)
                      .u64("compressor", s.compressor_page_count).u64("pageins", s.pageins).u64("pageouts", s.pageouts)
                      .u64("swapins", s.swapins).u64("swapouts", s.swapouts).done() + "\n";
            return 0;
        }
        if (what == "processes") return processes(out);
        if (what.compare(0, 11, "macho-uuid:") == 0) return macho_uuid(what.substr(11), out);
        return EINVAL;
    }

    int pid_of(const std::string &name) override
    {
        if (name == "front") return front_pid();
        int n = proc_listallpids(nullptr, 0);
        if (n <= 0) return -EIO;
        std::vector<pid_t> pids(size_t(n) + 64);
        n = proc_listallpids(pids.data(), int(pids.size() * sizeof(pid_t)));
        for (int i = 0; i < n; i++) {
            char nm[2 * MAXCOMLEN + 1] = "";
            if (proc_name(pids[size_t(i)], nm, sizeof nm) > 0 && name == nm) return pids[size_t(i)];
            char path[PROC_PIDPATHINFO_MAXSIZE] = "";   // proc_name needs root for another user's process
            if (!nm[0] && proc_pidpath(pids[size_t(i)], path, sizeof path) > 0) {
                const char *base = strrchr(path, '/');
                if (name == (base ? base + 1 : path)) return pids[size_t(i)];
            }
        }
        return -ESRCH;
    }

    std::string console_home() override
    {
        uid_t uid = console_uid();
        if (!uid) return "";
        struct passwd *pw = getpwuid(uid);
        return pw && pw->pw_dir ? pw->pw_dir : "";
    }

    int spawn(const std::vector<std::string> &argv, const std::string &out_path, bool to_stdout, long &h) override
    {
        std::vector<char *> a;
        for (const auto &s : argv) a.push_back(const_cast<char *>(s.c_str()));
        a.push_back(nullptr);
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_addopen(&fa, 1, to_stdout ? out_path.c_str() : "/dev/null",
                                         O_WRONLY | O_CREAT | O_TRUNC, 0644);
        posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
        posix_spawnattr_t at;
        posix_spawnattr_init(&at);
        posix_spawnattr_set_qos_class_np(&at, QOS_CLASS_BACKGROUND);
        pid_t pid = 0;
        int err = posix_spawn(&pid, a[0], &fa, &at, a.data(), environ);
        posix_spawnattr_destroy(&at);
        posix_spawn_file_actions_destroy(&fa);
        h = pid;
        return err;
    }

    int wait(long h, int timeout_s) override
    {
        const uint64_t until = mach_absolute_time() + ns_to_ticks(uint64_t(timeout_s) * 1000000000ull);
        while (true) {
            int st = 0;
            pid_t r = waitpid(pid_t(h), &st, WNOHANG);
            // the stall loop reaps children too (waitpid(-1) every poll): a child gone that way counts as finished
            if (r < 0) return errno == ECHILD ? 0 : errno;
            if (r > 0) return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : 1000 + (WIFEXITED(st) ? WEXITSTATUS(st) : 128);
            if (mach_absolute_time() > until) {
                kill(pid_t(h), SIGKILL);
                waitpid(pid_t(h), &st, 0);
                return ETIMEDOUT;
            }
            usleep(50000);
        }
    }

    int socket_request(const std::string &path, const std::string &request, std::string &out) override
    {
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        if (path.size() >= sizeof a.sun_path) return ENAMETOOLONG;
        memcpy(a.sun_path, path.c_str(), path.size() + 1);
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return errno;
        struct timeval tv{5, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        if (connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof a)) {
            int e = errno == ENOENT ? ECONNREFUSED : errno;
            close(fd);
            return e;
        }
        std::string req = request + "\n";
        if (write(fd, req.data(), req.size()) != ssize_t(req.size())) { close(fd); return EIO; }
        shutdown(fd, SHUT_WR);
        char b[4096];
        ssize_t n;
        out.clear();
        while ((n = read(fd, b, sizeof b)) > 0) out.append(b, size_t(n));
        close(fd);
        return out.empty() ? ENODATA : 0;
    }

    int touch(const std::string &path) override
    {
        int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) return errno;
        int e = futimes(fd, nullptr) ? errno : 0;
        close(fd);
        return e;
    }

    void sleep_until(double s) override { mach_wait_until(mark + ns_to_ticks(uint64_t(s * 1e9))); }

private:
    uint64_t mark;

    int front_pid()
    {
        uid_t uid = console_uid();
        if (!uid) return -ESRCH;
        std::string u = std::to_string(uid);
        // root asks in the console user's bootstrap; the user's own process asks directly
        auto ask = [&](std::vector<std::string> argv) {
            if (getuid() == 0) argv.insert(argv.begin(), {"/bin/launchctl", "asuser", u});
            return run_capture(argv, 5);
        };
        std::string asn = ask({"/usr/bin/lsappinfo", "front"});
        while (!asn.empty() && (asn.back() == '\n' || asn.back() == ' ')) asn.pop_back();
        if (asn.empty()) return -ESRCH;
        std::string info = ask({"/usr/bin/lsappinfo", "info", "-only", "pid", asn});
        // `"pid"=409`, or `pid = 409` when lsappinfo prints the whole record
        size_t at = info.find("pid");
        at = at == std::string::npos ? at : info.find('=', at);
        int pid = at == std::string::npos ? 0 : atoi(info.c_str() + at + 1);
        return pid > 0 ? pid : -ESRCH;
    }

    int processes(std::string &out)
    {
        auto pass = [](std::map<pid_t, uint64_t> &cpu) {
            int n = proc_listallpids(nullptr, 0);
            std::vector<pid_t> pids(size_t(std::max(n, 0)) + 64);
            n = proc_listallpids(pids.data(), int(pids.size() * sizeof(pid_t)));
            for (int i = 0; i < n; i++) {
                rusage_info_v2 ri;
                if (!proc_pid_rusage(pids[size_t(i)], RUSAGE_INFO_V2, reinterpret_cast<rusage_info_t *>(&ri)))
                    cpu[pids[size_t(i)]] = ri.ri_user_time + ri.ri_system_time;
            }
        };
        std::map<pid_t, uint64_t> a, b;
        pass(a);
        usleep(1000000);
        pass(b);
        std::vector<std::pair<uint64_t, pid_t>> d;
        for (const auto &kv : b) {
            auto it = a.find(kv.first);
            if (it != a.end() && kv.second >= it->second) d.push_back({kv.second - it->second, kv.first});
        }
        std::sort(d.rbegin(), d.rend());
        static mach_timebase_info_data_t tb;
        if (!tb.denom) mach_timebase_info(&tb);
        out = "{\"window_s\":1,\"top\":[";
        for (size_t i = 0; i < d.size() && i < 15; i++) {
            char nm[2 * MAXCOMLEN + 1] = "";
            if (proc_name(d[i].second, nm, sizeof nm) <= 0) {   // another user's process without root
                char path[PROC_PIDPATHINFO_MAXSIZE] = "";
                if (proc_pidpath(d[i].second, path, sizeof path) > 0) {
                    const char *base = strrchr(path, '/');
                    snprintf(nm, sizeof nm, "%s", base ? base + 1 : path);
                }
            }
            // rusage times are mach ticks on arm64 and ns on x86_64; the timebase covers both
            double ms = double(d[i].first) * tb.numer / tb.denom / 1e6;
            out += std::string(i ? "," : "") + JObj().str("name", nm).num("cpu_ms", double(long(ms * 10)) / 10).done();
        }
        out += "]}\n";
        return 0;
    }

    static int macho_uuid(const std::string &path, std::string &out)
    {
        int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return errno;
        std::string b(65536, '\0');
        ssize_t n = pread(fd, &b[0], b.size(), 0);
        if (n < 0) { int e = errno; close(fd); return e; }
        b.resize(size_t(n));
        size_t base = 0;
        if (b.size() >= 8 && *reinterpret_cast<const uint32_t *>(b.data()) == FAT_CIGAM) {
            uint32_t count = OSSwapBigToHostInt32(*reinterpret_cast<const uint32_t *>(b.data() + 4));
            for (uint32_t i = 0; i < count && 8 + (i + 1) * sizeof(fat_arch) <= b.size(); i++) {
                const fat_arch *fa = reinterpret_cast<const fat_arch *>(b.data() + 8 + i * sizeof(fat_arch));
                if (OSSwapBigToHostInt32(uint32_t(fa->cputype)) == uint32_t(CPU_TYPE_X86_64) || !base) {
                    base = OSSwapBigToHostInt32(fa->offset);
                    if (OSSwapBigToHostInt32(uint32_t(fa->cputype)) == uint32_t(CPU_TYPE_X86_64)) break;
                }
            }
            b.assign(65536, '\0');
            n = pread(fd, &b[0], b.size(), off_t(base));
            b.resize(size_t(std::max<ssize_t>(n, 0)));
        }
        close(fd);
        if (b.size() < sizeof(mach_header_64) || *reinterpret_cast<const uint32_t *>(b.data()) != MH_MAGIC_64)
            return EINVAL;
        const auto *h = reinterpret_cast<const mach_header_64 *>(b.data());
        size_t at = sizeof(mach_header_64);
        for (uint32_t i = 0; i < h->ncmds && at + sizeof(load_command) <= b.size(); i++) {
            const auto *lc = reinterpret_cast<const load_command *>(b.data() + at);
            if (lc->cmd == LC_UUID && at + sizeof(uuid_command) <= b.size()) {
                const uint8_t *u = reinterpret_cast<const uuid_command *>(lc)->uuid;
                char s[40];
                snprintf(s, sizeof s, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", u[0], u[1],
                         u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
                out = std::string("uuid=") + s + " path=" + path + "\n";
                return 0;
            }
            if (!lc->cmdsize) break;
            at += lc->cmdsize;
        }
        return ENOATTR;
    }
};

inline std::string run_capture(const std::vector<std::string> &argv, int timeout_s)
{
    int p[2];
    if (pipe(p)) return "";
    std::vector<char *> a;
    for (const auto &s : argv) a.push_back(const_cast<char *>(s.c_str()));
    a.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, p[1], 1);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclose(&fa, p[0]);
    pid_t pid = 0;
    int err = posix_spawn(&pid, a[0], &fa, nullptr, a.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    close(p[1]);
    std::string out;
    if (!err) {
        const uint64_t until = mach_absolute_time() + ns_to_ticks(uint64_t(timeout_s) * 1000000000ull);
        char b[4096];
        while (true) {
            pollfd pf{p[0], POLLIN, 0};
            if (poll(&pf, 1, 100) > 0) {
                ssize_t n = read(p[0], b, sizeof b);
                if (n <= 0) break;
                out.append(b, size_t(n));
            }
            if (mach_absolute_time() > until) { kill(pid, SIGKILL); break; }
        }
        int st;
        waitpid(pid, &st, 0);
    }
    close(p[0]);
    return out;
}

// Files of one run directory, owned by the runs directory's owner so the device agent can add packet.json.
class DirSink final : public Sink {
public:
    DirSink(std::string root, uid_t uid, gid_t gid) : dir(std::move(root)), u(uid), g(gid) {}
    std::string path(const std::string &rel) override { return dir + "/" + rel; }
    int write(const std::string &rel, const std::string &data) override
    {
        std::string p = path(rel);
        std::string tmp = p + ".tmp";
        int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) return errno;
        ssize_t w = ::write(fd, data.data(), data.size());
        close(fd);
        if (w != ssize_t(data.size())) return EIO;
        if (u) chown(tmp.c_str(), u, g);
        return rename(tmp.c_str(), p.c_str()) ? errno : 0;
    }
    int read(const std::string &rel, std::string &data) override
    {
        struct stat st;
        std::string p = path(rel);
        if (stat(p.c_str(), &st)) return errno;
        if (u) chown(p.c_str(), u, g);
        int fd = open(p.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return errno;
        data.assign(size_t(st.st_size), '\0');
        ssize_t n = ::read(fd, &data[0], data.size());
        close(fd);
        data.resize(size_t(std::max<ssize_t>(n, 0)));
        return 0;
    }

private:
    std::string dir;
    uid_t u;
    gid_t g;
};

// F1/F6 (#872, #877): the Meter of the running system. A service is looked up once and kept; an absent class is
// looked up again after a minute, and a kept entry is checked to still be in the service plane once a minute, so a
// steady sample costs one IPC per property and no matching.
inline void cf_flatten(const std::string &key, CFTypeRef v, Props &into, int depth = 0)
{
    if (!v || depth > 4) return;
    CFTypeID t = CFGetTypeID(v);
    Value x;
    if (t == CFNumberGetTypeID()) {
        x.is_num = true;
        if (CFNumberIsFloatType(CFNumberRef(v))) CFNumberGetValue(CFNumberRef(v), kCFNumberDoubleType, &x.num);
        else {
            long long n = 0;
            CFNumberGetValue(CFNumberRef(v), kCFNumberLongLongType, &n);
            x.num = double(n);
        }
        into[key] = x;
    } else if (t == CFBooleanGetTypeID()) {
        x.is_num = true;
        x.num = CFBooleanGetValue(CFBooleanRef(v)) ? 1 : 0;
        into[key] = x;
    } else if (t == CFStringGetTypeID()) {
        x.str = cf_string(CFStringRef(v));
        into[key] = x;
    } else if (t == CFArrayGetTypeID()) {
        for (CFIndex i = 0; i < CFArrayGetCount(CFArrayRef(v)) && i < 64; i++)
            cf_flatten(key + "[" + std::to_string(i) + "]", CFArrayGetValueAtIndex(CFArrayRef(v), i), into, depth + 1);
    } else if (t == CFDictionaryGetTypeID()) {
        CFIndex n = CFDictionaryGetCount(CFDictionaryRef(v));
        std::vector<const void *> k(static_cast<size_t>(n)), vals(static_cast<size_t>(n));
        CFDictionaryGetKeysAndValues(CFDictionaryRef(v), k.data(), vals.data());
        for (CFIndex i = 0; i < n; i++)
            if (CFGetTypeID(k[size_t(i)]) == CFStringGetTypeID())
                cf_flatten(key + "." + cf_string(CFStringRef(k[size_t(i)])), vals[size_t(i)], into, depth + 1);
    }
}

inline void watched_pids(const char *const *names, size_t count, std::map<std::string, int> &out);

class SystemMeter final : public Meter {
public:
    ~SystemMeter() override
    {
        for (auto &kv : entries)
            if (kv.second.e) IOObjectRelease(kv.second.e);
    }

    int sysctl(const std::string &name, std::string &out) override
    {
        char b[4096];
        size_t n = sizeof b;
        if (!sysctlbyname(name.c_str(), b, &n, nullptr, 0)) {
            out.assign(b, n);
            return 0;
        }
        if (errno != ENOMEM) return errno;
        return SystemSources(0).sysctl(name, out);
    }

    int property(const std::string &cls, const std::string &key, Props &into) override
    {
        io_registry_entry_t e = entry(cls);
        if (!e) return ENOENT;
        CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key.c_str(), kCFStringEncodingUTF8);
        CFTypeRef v = IORegistryEntryCreateCFProperty(e, k, kCFAllocatorDefault, 0);
        CFRelease(k);
        if (!v) return ENOATTR;
        cf_flatten(key, v, into);
        CFRelease(v);
        return 0;
    }

    int cpu_ticks(std::vector<Ticks> &out) override
    {
        natural_t n = 0;
        processor_info_array_t info = nullptr;
        mach_msg_type_number_t cnt = 0;
        if (host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &n, &info, &cnt) != KERN_SUCCESS) return EIO;
        auto *load = reinterpret_cast<processor_cpu_load_info_t>(info);
        out.resize(n);
        for (natural_t i = 0; i < n; i++)
            out[i] = {load[i].cpu_ticks[CPU_STATE_USER], load[i].cpu_ticks[CPU_STATE_SYSTEM],
                      load[i].cpu_ticks[CPU_STATE_IDLE], load[i].cpu_ticks[CPU_STATE_NICE]};
        vm_deallocate(mach_task_self(), vm_address_t(info), vm_size_t(cnt) * sizeof(integer_t));
        return 0;
    }

    int notify_state(const std::string &name, uint64_t &v) override
    {
        auto it = tokens.find(name);
        if (it == tokens.end()) {
            int tok = -1;
            if (notify_register_check(name.c_str(), &tok) != NOTIFY_STATUS_OK) tok = -1;
            it = tokens.emplace(name, tok).first;
        }
        if (it->second < 0) return ENOENT;
        return notify_get_state(it->second, &v) == NOTIFY_STATUS_OK ? 0 : EIO;
    }

    int proc_memory(const std::string &name, ProcMemory &out) override
    {
        // The pid found last time is the same process while its start time matches: a pid freed by a restart and
        // reused by another process starts later, and the walk below runs again.
        Found &f = procs[name];
        rusage_info_v4 ri{};
        auto read = [&](int pid) { return proc_pid_rusage(pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t *>(&ri)); };
        if (f.pid <= 0 || read(f.pid) || ri.ri_proc_start_abstime != f.start) {
            f = {};
            const char *const names[] = {name.c_str()};
            std::map<std::string, int> found;
            watched_pids(names, 1, found);
            auto it = found.find(name);
            if (it == found.end() || it->second <= 0) return ESRCH;
            if (read(it->second)) return errno ? errno : ESRCH;
            f = {it->second, ri.ri_proc_start_abstime};
        }
        out.pid = f.pid;
        out.footprint = ri.ri_phys_footprint;
        out.max_footprint = ri.ri_lifetime_max_phys_footprint;
        return 0;
    }

private:
    struct Found {
        int pid = 0;
        uint64_t start = 0;   // ri_proc_start_abstime of that pid when it was found
    };
    std::map<std::string, Found> procs;
    struct Kept {
        io_registry_entry_t e = 0;
        double checked = -1e9;   // uptime of the lookup or the last in-plane check
    };
    io_registry_entry_t entry(const std::string &cls)
    {
        const double now = ticks_to_s(mach_absolute_time());
        Kept &k = entries[cls];
        if (k.e && now - k.checked >= 60) {
            k.checked = now;
            if (!cls.empty() && !IORegistryEntryInPlane(k.e, kIOServicePlane)) { IOObjectRelease(k.e); k.e = 0; k.checked = -1e9; }
        }
        if (!k.e && now - k.checked >= 60) {
            k.checked = now;
            k.e = cls.empty() ? IORegistryGetRootEntry(kIOMainPortDefault)
                              : IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(cls.c_str()));
        }
        return k.e;
    }
    mach_port_t host = mach_host_self();
    std::map<std::string, Kept> entries;
    std::map<std::string, int> tokens;
};

inline std::string console_home_for(uid_t uid)
{
    if (!uid) return "";
    struct passwd *pw = getpwuid(uid);
    return pw && pw->pw_dir ? pw->pw_dir : "";
}

// Resolves all watched process names in one proc_listallpids pass so calm 5 s lit polling never repeats
// process-table walks (#874). Falls back to proc_pidpath basename when proc_name truncates or is empty.
inline void watched_pids(const char *const *names, size_t count, std::map<std::string, int> &out)
{
    out.clear();
    int n = proc_listallpids(nullptr, 0);
    if (n <= 0) return;
    std::vector<pid_t> pids(size_t(n) + 64);
    n = proc_listallpids(pids.data(), int(pids.size() * sizeof(pid_t)));
    for (int i = 0; i < n; i++) {
        const pid_t pid = pids[size_t(i)];
        if (pid <= 0) continue;
        char nm[2 * MAXCOMLEN + 1] = "";
        const bool have_nm = proc_name(pid, nm, sizeof nm) > 0;
        std::string path_base;
        for (size_t k = 0; k < count; k++) {
            const char *want = names[k];
            if (have_nm && strcmp(nm, want) == 0) {
                if (!out.count(want) || pid < out[want]) out[want] = pid;
                continue;
            }
            if (path_base.empty()) {
                char path[PROC_PIDPATHINFO_MAXSIZE] = "";
                if (proc_pidpath(pid, path, sizeof path) > 0) {
                    const char *base = strrchr(path, '/');
                    path_base = base ? base + 1 : path;
                } else {
                    path_base = "-";
                }
            }
            if (path_base != "-" && path_base == want) {
                if (!out.count(want) || pid < out[want]) out[want] = pid;
            }
        }
    }
}

// Lists regular files in `dir` with mtime without reading file contents (#874).
inline std::vector<ReportFile> list_report_files(const std::string &dir)
{
    std::vector<ReportFile> out;
    if (dir.empty()) return out;
    DIR *d = opendir(dir.c_str());
    if (!d) return out;
    while (dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        struct stat st{};
        if (lstat((dir + "/" + n).c_str(), &st) || !S_ISREG(st.st_mode)) continue;
        out.push_back({std::move(n), double(st.st_mtime)});
    }
    closedir(d);
    return out;
}

}  // namespace bsf
