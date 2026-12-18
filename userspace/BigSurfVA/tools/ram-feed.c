/* #458: preload an exact raw clip before timing an encoder child.
 * Child stdin is a pipe fed from anonymous memory, never the source file.
 * The reported child wall time includes pipe transport, upload, encode and mux;
 * it is deliberately not called GPU time. The 90-second default bounds a case. */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec;
}
static double cpu_ms(struct timeval tv)
{
    return (double)tv.tv_sec * 1000 + (double)tv.tv_usec / 1000;
}
static void usage(const char *program)
{
    fprintf(stderr, "usage: %s [--timeout-seconds 1..600] INPUT -- COMMAND [ARGS...]\n", program);
}
int main(int argc, char **argv)
{
    int arg = 1, seconds = 90;
    if (argc > 2 && !strcmp(argv[arg], "--timeout-seconds")) {
        char *end;
        long value = strtol(argv[arg + 1], &end, 10);
        if (*end || value < 1 || value > 600) { usage(argv[0]); return 2; }
        seconds = (int)value;
        arg += 2;
    }
    if (argc < arg + 3 || strcmp(argv[arg + 1], "--")) { usage(argv[0]); return 2; }
    uint64_t preload_start = now_ns();
    int input = open(argv[arg], O_RDONLY);
    if (input < 0) { perror("ram-feed open input"); return 2; }
    struct stat st;
    if (fstat(input, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uintmax_t)st.st_size > SIZE_MAX) {
        fputs("ram-feed: input must be a nonempty regular file\n", stderr);
        close(input); return 2;
    }
    size_t length = (size_t)st.st_size, loaded = 0;
    unsigned char *data = malloc(length);
    if (!data) { perror("ram-feed allocate"); close(input); return 2; }
    while (loaded < length) {
        size_t count = length - loaded;
        if (count > 64u * 1024u * 1024u) count = 64u * 1024u * 1024u;
        ssize_t got = read(input, data + loaded, count);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) {
            fputs("ram-feed: input read failed or file shortened\n", stderr);
            close(input); free(data); return 2;
        }
        loaded += (size_t)got;
    }
    close(input);
    double preload_ms = (now_ns() - preload_start) / 1000000.0;
    int channel[2];
    if (pipe(channel)) { perror("ram-feed pipe"); free(data); return 2; }
    signal(SIGPIPE, SIG_IGN);
    uint64_t start = now_ns(), deadline = start + (uint64_t)seconds * 1000000000u;
    pid_t child = fork();
    if (child < 0) {
        perror("ram-feed fork"); close(channel[0]); close(channel[1]); free(data); return 2;
    }
    if (!child) {
        signal(SIGPIPE, SIG_DFL);
        if (dup2(channel[0], STDIN_FILENO) < 0) { perror("ram-feed dup stdin"); _exit(126); }
        close(channel[0]); close(channel[1]);
        execvp(argv[arg + 2], argv + arg + 2);
        perror("ram-feed exec"); _exit(127);
    }
    close(channel[0]);
    int flags = fcntl(channel[1], F_GETFL);
    int feed_error = flags < 0 || fcntl(channel[1], F_SETFL, flags | O_NONBLOCK) < 0;
    if (feed_error) {
        perror("ram-feed nonblocking pipe"); kill(child, SIGKILL);
    }
    size_t sent = 0;
    int timed_out = 0;
    while (!feed_error && sent < length) {
        uint64_t now = now_ns();
        if (now >= deadline) { timed_out = 1; break; }
        int delay = (int)((deadline - now) / 1000000);
        if (delay > 1000) delay = 1000;
        struct pollfd ready = { .fd = channel[1], .events = POLLOUT };
        int rc = poll(&ready, 1, delay);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) { perror("ram-feed poll"); feed_error = 1; break; }
        if (!rc) continue;
        size_t count = length - sent;
        if (count > 1024u * 1024u) count = 1024u * 1024u;
        ssize_t wrote = write(channel[1], data + sent, count);
        if (wrote < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (wrote <= 0) { feed_error = 1; break; }
        sent += (size_t)wrote;
    }
    close(channel[1]);
    int status;
    struct rusage usage;
    for (;;) {
        pid_t waited = wait4(child, &status, WNOHANG, &usage);
        if (waited == child) break;
        if (waited < 0 && errno == EINTR) continue;
        if (waited < 0) { perror("ram-feed wait"); free(data); return 2; }
        if (timed_out || now_ns() >= deadline) {
            timed_out = 1;
            kill(child, SIGKILL);
            do { waited = wait4(child, &status, 0, &usage); } while (waited < 0 && errno == EINTR);
            if (waited < 0) { perror("ram-feed wait after timeout"); free(data); return 2; }
            break;
        }
        poll(NULL, 0, 10);
    }
    double wall_ms = (now_ns() - start) / 1000000.0;
    int result = timed_out ? 124 : WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    if (!result && feed_error) result = 1;
    fprintf(stderr, "ram-feed: preload_bytes=%zu preload_ms=%.3f fed_bytes=%zu child_wall_ms=%.3f child_user_ms=%.3f child_sys_ms=%.3f child_rc=%d timeout=%d\n",
            length, preload_ms, sent, wall_ms, cpu_ms(usage.ru_utime), cpu_ms(usage.ru_stime), result, timed_out);
    free(data);
    return result;
}
