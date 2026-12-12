// TdrSpoolTests (#728): tdr_spool.h, bigsurf-heartbeat's job-timeout capture collection, against a sysctl double
// and a real temporary directory.
#include "tdr_spool.h"

#include <sys/time.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

struct fake {
    const char *text;  // NULL: the sysctl is absent
    int clearErr;
    unsigned reads, clears;
    const char *dir;
    char expectPath[1024];
    int fileAtClear;  // the written file existed with the full text when clear ran
};

static int fakeRead(void *ctx, char *buf, size_t size, size_t *len) {
    struct fake *f = ctx;
    ++f->reads;
    if (!f->text) return ENOENT;
    size_t n = strlen(f->text) + 1;  // the sysctl string carries its NUL
    if (n > size) return ENOMEM;
    memcpy(buf, f->text, n);
    *len = n;
    return 0;
}

static int readFile(const char *path, char *buf, size_t size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, size - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = '\0';
    return (int)n;
}

static int fakeClear(void *ctx) {
    struct fake *f = ctx;
    ++f->clears;
    char got[TDR_SPOOL_MAX_TEXT];
    f->fileAtClear = f->expectPath[0] && readFile(f->expectPath, got, sizeof got) >= 0 && strcmp(got, f->text) == 0;
    return f->clearErr;
}

static struct tdr_spool spool(struct fake *f, const char *dir, unsigned keep) {
    struct tdr_spool s = {.dir = dir, .boot = "B00T", .keep = keep, .read = fakeRead, .clear = fakeClear, .ctx = f};
    f->dir = dir;
    return s;
}

static void touch(const char *dir, const char *name, long sec) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) close(fd);
    struct timeval t[2] = {{sec, 0}, {sec, 0}};
    utimes(path, t);
}

static int exists(const char *dir, const char *name) {
    char path[1024];
    struct stat st;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    return stat(path, &st) == 0;
}

static unsigned entries(const char *dir) {
    unsigned n = 0;
    DIR *d = opendir(dir);
    struct dirent *e;
    while (d && (e = readdir(d)))
        if (e->d_name[0] != '.') ++n;
        else if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n += 100;  // a temporary file left behind
    if (d) closedir(d);
    return n;
}

static const char Capture[] = "tdr-capture seq=7 t-ms=1234 skipped=0 verdict=reset gt=0 engine=rcs0 guc-id=3 pid=9\n"
                              "queue class=0\nbatch-acthd 00000000 7a000004\n";

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const char *base = argv[1];
    char dir[1024], file[1024];
    struct tdr_spool_report r;

    // seq= of the first line only
    CHECK(tdr_spool_seq(Capture) == 7);
    CHECK(tdr_spool_seq("tdr-capture t-ms=1\nx seq=9\n") == 0);

    // absent sysctl and no capture: nothing written, nothing cleared
    snprintf(dir, sizeof dir, "%s/empty", base);
    mkdir(dir, 0755);
    struct fake f = {0};
    struct tdr_spool s = spool(&f, dir, 4);
    CHECK(tdr_spool_step(&s, &r) == TDR_SPOOL_ABSENT);
    f.text = "";
    CHECK(tdr_spool_step(&s, &r) == TDR_SPOOL_NONE);
    CHECK(f.clears == 0 && entries(dir) == 0);

    // a capture: written whole under <boot>-<seq>, on the disk before the clear, no temporary file left
    snprintf(dir, sizeof dir, "%s/one", base);
    mkdir(dir, 0755);
    f = (struct fake){.text = Capture};
    s = spool(&f, dir, 4);
    snprintf(f.expectPath, sizeof f.expectPath, "%s/tdr-capture-B00T-7.txt", dir);
    CHECK(tdr_spool_step(&s, &r) == TDR_SPOOL_WRITTEN);
    CHECK(f.clears == 1 && f.fileAtClear);
    CHECK(strcmp(r.path, f.expectPath) == 0 && r.seq == 7 && r.bytes == strlen(Capture));
    CHECK(entries(dir) == 1);

    // the clear fails: the file stays, the next round rewrites the same name and clears
    f = (struct fake){.text = Capture, .clearErr = EIO};
    s = spool(&f, dir, 4);
    snprintf(f.expectPath, sizeof f.expectPath, "%s/tdr-capture-B00T-7.txt", dir);
    CHECK(tdr_spool_step(&s, &r) == TDR_SPOOL_CLEAR_FAILED && r.err == EIO);
    f.clearErr = 0;
    CHECK(tdr_spool_step(&s, &r) == TDR_SPOOL_WRITTEN && f.clears == 2);
    CHECK(entries(dir) == 1);

    // a failed write leaves the capture in the kernel: dir is a file, then dir is missing
    snprintf(file, sizeof file, "%s/not-a-dir", base);
    touch(base, "not-a-dir", 1000);
    f = (struct fake){.text = Capture};
    s = spool(&f, file, 4);
    CHECK(tdr_spool_step(&s, &r) == TDR_SPOOL_WRITE_FAILED && r.err == ENOTDIR);
    snprintf(dir, sizeof dir, "%s/missing", base);
    s = spool(&f, dir, 4);
    CHECK(tdr_spool_step(&s, &r) == TDR_SPOOL_WRITE_FAILED && r.err == ENOENT);
    CHECK(f.clears == 0);

    // the bound: 5 old captures (and an unrelated file) with keep 3 leave the 2 newest and the new one
    snprintf(dir, sizeof dir, "%s/bound", base);
    mkdir(dir, 0755);
    const char *old[] = {"tdr-capture-A-1.txt", "tdr-capture-A-2.txt", "tdr-capture-A-3.txt", "tdr-capture-C-1.txt",
                         "tdr-capture-C-2.txt"};
    for (int i = 0; i < 5; ++i) touch(dir, old[i], 1000 + i);
    touch(dir, "notes.txt", 10);
    f = (struct fake){.text = Capture};
    s = spool(&f, dir, 3);
    CHECK(tdr_spool_step(&s, &r) == TDR_SPOOL_WRITTEN && r.removed == 3);
    CHECK(tdr_spool_count(dir) == 3 && exists(dir, "notes.txt"));
    CHECK(!exists(dir, old[0]) && !exists(dir, old[1]) && !exists(dir, old[2]));
    CHECK(exists(dir, old[3]) && exists(dir, old[4]) && exists(dir, "tdr-capture-B00T-7.txt"));
    // rewriting a name already there does not remove another file
    CHECK(tdr_spool_step(&s, &r) == TDR_SPOOL_WRITTEN && r.removed == 0 && tdr_spool_count(dir) == 3);

    if (failures) return 1;
    printf("TdrSpoolTests OK\n");
    return 0;
}
