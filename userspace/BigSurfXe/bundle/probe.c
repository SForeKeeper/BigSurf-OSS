/*
 * BigSurfXeProbe: the App Sandbox wrapper of the BigSurfXe tests.
 *
 *   BigSurfXeProbe vk ARGS...      exec Contents/MacOS/bsxe-vk ARGS (ICD: Contents/Resources/intel_icd.x86_64.json)
 *   BigSurfXeProbe xe ARGS...      exec Contents/MacOS/bsxe-xe ARGS (pass --iokit: the sandbox denies /dev/dri)
 *   BigSurfXeProbe whoami          report only
 *
 * Only this executable carries an entitlement (com.apple.security.app-sandbox, nothing else, no hardened
 * runtime). libsystem_secinit puts the process into App Sandbox before main; the sandbox belongs to the process
 * and survives execve, so the tools, signed ad hoc without entitlements, run under it. Before the exec the wrapper
 * writes one line to stderr, `bsxe-probe: {json}` with "sandboxed" (sandbox_check on itself) and "home" (App
 * Sandbox points HOME into ~/Library/Containers/<bundle id>/Data); stdout stays the tool's. It refuses to run a
 * tool outside a sandbox, so a result from it is always a sandboxed result.
 *
 * Environment (runtime policy): ANV_XE2_COMPRESS, INTEL_DEBUG, BSXE_VK_MOCK and DYLD_* are removed,
 * MESA_SHADER_CACHE_DISABLE=true, BSXE_VK_ICD = the bundle's manifest. Libraries resolve through bsxe-vk's
 * LC_RPATH @executable_path/../Frameworks (see bundle/build.py), never through DYLD_LIBRARY_PATH.
 *
 * Exit: the tool's own code after the exec; 2 usage; 7 not sandboxed; 8 the exec failed.
 */
#include <errno.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define EXIT_USAGE 2
#define EXIT_NOT_SANDBOXED 7
#define EXIT_EXEC 8
#define MAX_ARGS 64

extern char **environ;
int bsxe_headless_probe(void);
/* libsystem_sandbox (part of libSystem); operation NULL asks whether the process is sandboxed at all. */
int sandbox_check(pid_t pid, const char *operation, int type, ...);

static void json_string(const char *s)
{
    fputc('"', stderr);
    for (; s && *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\')
            fprintf(stderr, "\\%c", ch);
        else if (ch < 0x20)
            fprintf(stderr, "\\u%04x", ch);
        else
            fputc(ch, stderr);
    }
    fputc('"', stderr);
}

static int usage(const char *why)
{
    fprintf(stderr, "BigSurfXeProbe: %s\nusage: BigSurfXeProbe vk|xe ARGS... | whoami\n", why);
    return EXIT_USAGE;
}

/* Removes every DYLD_* variable (unsetenv while walking environ would skip entries, so collect names first). */
static void drop_dyld(void)
{
    char names[32][128];
    unsigned n = 0;
    for (char **e = environ; *e && n < 32; e++) {
        const char *eq = strchr(*e, '=');
        size_t len = eq ? (size_t)(eq - *e) : strlen(*e);
        if (strncmp(*e, "DYLD_", 5) == 0 && len < sizeof(names[0])) {
            memcpy(names[n], *e, len);
            names[n++][len] = '\0';
        }
    }
    for (unsigned i = 0; i < n; i++)
        unsetenv(names[i]);
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return usage("no tool");
    const char *tool = NULL;
    int headless = strcmp(argv[1], "headless") == 0;
    if (strcmp(argv[1], "vk") == 0)
        tool = "bsxe-vk";
    else if (strcmp(argv[1], "xe") == 0)
        tool = "bsxe-xe";
    else if (!headless && strcmp(argv[1], "whoami") != 0)
        return usage("unknown tool");
    if (argc - 2 > MAX_ARGS)
        return usage("too many arguments");

    char raw[PATH_MAX], self[PATH_MAX];
    uint32_t size = sizeof(raw);
    if (_NSGetExecutablePath(raw, &size) != 0 || !realpath(raw, self)) {
        fprintf(stderr, "BigSurfXeProbe: cannot resolve its own path\n");
        return EXIT_EXEC;
    }
    char *slash = strrchr(self, '/');           /* .../Contents/MacOS/BigSurfXeProbe */
    if (!slash)
        return EXIT_EXEC;
    *slash = '\0';
    char contents[PATH_MAX];
    snprintf(contents, sizeof(contents), "%s/..", self);

    int sandboxed = sandbox_check(getpid(), NULL, 0) != 0;
    fprintf(stderr, "bsxe-probe: {\"probe\":\"BigSurfXeProbe\",\"tool\":");
    json_string(tool ? tool : "whoami");
    fprintf(stderr, ",\"sandboxed\":%s,\"home\":", sandboxed ? "true" : "false");
    json_string(getenv("HOME"));
    fprintf(stderr, ",\"pid\":%d}\n", (int)getpid());
    if (!sandboxed) {
        fprintf(stderr, "BigSurfXeProbe: not sandboxed (signature or entitlement missing); refusing\n");
        return EXIT_NOT_SANDBOXED;
    }
    if (headless) return bsxe_headless_probe();
    if (!tool)
        return 0;

    unsetenv("ANV_XE2_COMPRESS");
    unsetenv("INTEL_DEBUG");
    unsetenv("BSXE_VK_MOCK");
    drop_dyld();
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    char icd[PATH_MAX], exe[PATH_MAX];
    snprintf(icd, sizeof(icd), "%s/Resources/intel_icd.x86_64.json", contents);
    setenv("BSXE_VK_ICD", icd, 1);
    snprintf(exe, sizeof(exe), "%s/%s", self, tool);

    char *args[MAX_ARGS + 2];
    args[0] = exe;
    for (int i = 2; i < argc; i++)
        args[i - 1] = argv[i];
    args[argc - 1] = NULL;
    fflush(stderr);
    execv(exe, args);
    fprintf(stderr, "BigSurfXeProbe: exec %s: %s\n", exe, strerror(errno));
    return EXIT_EXEC;
}
