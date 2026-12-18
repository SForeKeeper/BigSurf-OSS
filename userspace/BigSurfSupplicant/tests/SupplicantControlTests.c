/* SPDX-License-Identifier: BSD-3-Clause */
/* Exercises SupplicantControl against the staged upstream wpa_ctrl client and
 * a bounded local Unix-datagram fake server. Never contacts a real supplicant
 * or radio and needs no privileges. BS_CONTROL_FIXTURE_BASE must name a fresh,
 * short, owner-private (0700) directory. */
#include "../SupplicantControl.h"
#include <sys/acl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <membership.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static unsigned checks;
#define CHECK(condition) do { ++checks; if (!(condition)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); exit(1); } } while (0)

#define SUN_CAP sizeof(((struct sockaddr_un *)0)->sun_path)
static const char *base;
static unsigned fixtureCounter;

/* ------------------------------------------------------------------ */
/* Fake supplicant control socket                                      */

#define LOG_MAX 128
#define SCRIPT_MAX 16
struct Script {
    char command[64];
    char reply[4200];
    size_t length;
    int duplicate;   /* send the reply twice */
    unsigned delayMs; /* reply late */
    int used;
};
struct Fake {
    int fd;
    char path[SUN_CAP];
    pthread_t thread;
    pthread_mutex_t lock;
    volatile int stop;
    unsigned count, violations;
    char commands[LOG_MAX][96];
    char peers[LOG_MAX][SUN_CAP];
    struct sockaddr_un monitor;
    socklen_t monitorLength;
    int attached;
    struct Script script[SCRIPT_MAX];
    unsigned scripts;
    int lateErrno, lateSent;
};

static const char *const allowed[] = {"STATUS", "LIST_NETWORKS", "ENABLE_NETWORK all", "DISCONNECT",
    "RECONFIGURE", "SCAN TYPE=ONLY", "SET radio_disabled 1", "SET radio_disabled 0", "BSS FIRST MASK=1c87",
    "ATTACH", "DETACH"};
static int allowlisted(const char *c) {
    for (unsigned i = 0; i < sizeof(allowed) / sizeof(allowed[0]); ++i) if (!strcmp(c, allowed[i])) return 1;
    unsigned id; char tail[16]; int n = 0;
    if (sscanf(c, "SELECT_NETWORK %u%n", &id, &n) == 1 && !c[n]) return 1;
    if (sscanf(c, "BSS NEXT-%u MASK=1c87%n", &id, &n) == 1 && !c[n]) return 1;
    if (sscanf(c, "GET_NETWORK %u %15s%n", &id, tail, &n) == 2 && !c[n] && !strcmp(tail, "id_str")) return 1;
    return 0;
}

static const char statusDisconnected[] =
    "wpa_state=DISCONNECTED\np2p_device_address=02:00:00:00:00:01\naddress=02:00:00:00:00:01\n"
    "uuid=00000000-0000-0000-0000-000000000000\n";
static const char listReply[] = "network id / ssid / bssid / flags\n"
    "0\tHome\tany\t[CURRENT]\n1\tCaf\\xc3\\xa9 \\\"q\\\"\t02:11:22:33:44:55\t[DISABLED][TEMP-DISABLED]\n";
static const char bssFirst[] = "id=3\nbssid=02:aa:bb:cc:dd:ee\nfreq=5180\nbeacon_int=100\n"
    "capabilities=0x1411\nqual=0\nnoise=-92\nlevel=-48\ntsf=0000000000001000\nage=2\n"
    "ie=0004486f6d65\nflags=[WPA2-PSK-CCMP][ESS]\nssid=Home\n";
static const char bssSecond[] = "id=4\nbssid=02:aa:bb:cc:dd:ef\nfreq=2412\nlevel=-70\nflags=[ESS]\nssid=\n";

static void defaultReply(struct Fake *f, const char *c, const struct sockaddr_un *peer, socklen_t peerLength,
                         const char **reply, size_t *length) {
    *reply = "UNKNOWN COMMAND\n";
    if (!strcmp(c, "STATUS")) *reply = statusDisconnected;
    else if (!strcmp(c, "LIST_NETWORKS")) *reply = listReply;
    else if (!strcmp(c, "GET_NETWORK 0 id_str")) *reply = "\"home-1\"";
    else if (!strcmp(c, "GET_NETWORK 1 id_str")) *reply = "\"cafe_2\"";
    else if (!strncmp(c, "GET_NETWORK ", 12)) *reply = "FAIL\n";
    else if (!strcmp(c, "SELECT_NETWORK 0")) *reply = "OK\n";
    else if (!strncmp(c, "SELECT_NETWORK ", 15)) *reply = "FAIL\n";
    else if (!strcmp(c, "ENABLE_NETWORK all") || !strcmp(c, "DISCONNECT") || !strcmp(c, "RECONFIGURE"))
        *reply = "OK\n";
    else if (!strcmp(c, "SCAN TYPE=ONLY")) *reply = "FAIL-BUSY\n";
    else if (!strcmp(c, "SET radio_disabled 1")) *reply = "OK\n";
    else if (!strcmp(c, "SET radio_disabled 0")) *reply = "FAIL\n";
    else if (!strcmp(c, "BSS FIRST MASK=1c87")) *reply = bssFirst;
    else if (!strcmp(c, "BSS NEXT-3 MASK=1c87")) *reply = bssSecond;
    else if (!strncmp(c, "BSS NEXT-", 9)) *reply = "";
    else if (!strcmp(c, "ATTACH")) {
        f->monitor = *peer; f->monitorLength = peerLength; f->attached = 1; *reply = "OK\n";
    } else if (!strcmp(c, "DETACH")) {
        int same = f->attached && !strcmp(f->monitor.sun_path, peer->sun_path);
        if (same) f->attached = 0;
        *reply = same ? "OK\n" : "FAIL\n";
    }
    *length = strlen(*reply);
}

static void *serve(void *argument) {
    struct Fake *f = argument;
    while (!f->stop) {
        char request[512];
        struct sockaddr_un peer; socklen_t peerLength = sizeof(peer);
        memset(&peer, 0, sizeof(peer));
        ssize_t n = recvfrom(f->fd, request, sizeof(request) - 1, 0, (struct sockaddr *)&peer, &peerLength);
        if (n < 0) continue; /* SO_RCVTIMEO tick or EINTR */
        request[n] = 0;
        pthread_mutex_lock(&f->lock);
        if (f->count < LOG_MAX) {
            snprintf(f->commands[f->count], sizeof(f->commands[0]), "%s", request);
            snprintf(f->peers[f->count], sizeof(f->peers[0]), "%s", peer.sun_path);
            ++f->count;
        }
        if ((size_t)n != strlen(request) || !allowlisted(request)) ++f->violations;
        struct Script *s = NULL;
        for (unsigned i = 0; i < f->scripts; ++i)
            if (!f->script[i].used && !strcmp(f->script[i].command, request)) { s = &f->script[i]; break; }
        const char *reply; size_t length; unsigned delay = 0; int duplicate = 0;
        char copy[4200];
        if (s) {
            s->used = 1; memcpy(copy, s->reply, s->length); reply = copy; length = s->length;
            delay = s->delayMs; duplicate = s->duplicate;
            if (!strcmp(request, "ATTACH") && length == 3 && !memcmp(reply, "OK\n", 3)) {
                f->monitor = peer; f->monitorLength = peerLength; f->attached = 1;
            }
        } else defaultReply(f, request, &peer, peerLength, &reply, &length);
        pthread_mutex_unlock(&f->lock);
        if (delay) usleep(delay * 1000U);
        ssize_t sent = sendto(f->fd, reply, length, 0, (struct sockaddr *)&peer, peerLength);
        if (delay) { pthread_mutex_lock(&f->lock); f->lateSent = sent >= 0; f->lateErrno = sent < 0 ? errno : 0;
                     pthread_mutex_unlock(&f->lock); }
        if (duplicate) (void)sendto(f->fd, reply, length, 0, (struct sockaddr *)&peer, peerLength);
    }
    return NULL;
}

static void fakeScript(struct Fake *f, const char *command, const char *reply, size_t length,
                       int duplicate, unsigned delayMs) {
    pthread_mutex_lock(&f->lock);
    CHECK(f->scripts < SCRIPT_MAX && length <= sizeof(f->script[0].reply));
    struct Script *s = &f->script[f->scripts++];
    memset(s, 0, sizeof(*s));
    snprintf(s->command, sizeof(s->command), "%s", command);
    memcpy(s->reply, reply, length); s->length = length; s->duplicate = duplicate; s->delayMs = delayMs;
    pthread_mutex_unlock(&f->lock);
}
static unsigned fakeCount(struct Fake *f) {
    pthread_mutex_lock(&f->lock); unsigned n = f->count; pthread_mutex_unlock(&f->lock); return n;
}
static unsigned fakeCountOf(struct Fake *f, const char *command) {
    unsigned n = 0;
    pthread_mutex_lock(&f->lock);
    for (unsigned i = 0; i < f->count; ++i) if (!strcmp(f->commands[i], command)) ++n;
    pthread_mutex_unlock(&f->lock);
    return n;
}
static void fakePeer(struct Fake *f, unsigned index, char out[SUN_CAP]) {
    pthread_mutex_lock(&f->lock); CHECK(index < f->count);
    memcpy(out, f->peers[index], SUN_CAP); pthread_mutex_unlock(&f->lock);
}
static void fakeEmit(struct Fake *f, const char *event, size_t length) {
    pthread_mutex_lock(&f->lock);
    CHECK(f->attached);
    CHECK(sendto(f->fd, event, length, 0, (struct sockaddr *)&f->monitor, f->monitorLength) == (ssize_t)length);
    pthread_mutex_unlock(&f->lock);
}

/* ------------------------------------------------------------------ */
/* Fixtures                                                             */

struct Fixture {
    char root[PATH_MAX], runtime[PATH_MAX], control[PATH_MAX], client[PATH_MAX], socketPath[PATH_MAX];
    struct Fake fake;
    int serving;
};
static void join(char *out, const char *a, const char *b) {
    int n = snprintf(out, PATH_MAX, "%s/%s", a, b); CHECK(n > 0 && n < PATH_MAX);
}
static void fixtureAt(struct Fixture *x, const char *root, int withServer) {
    memset(x, 0, sizeof(*x));
    snprintf(x->root, sizeof(x->root), "%s", root);
    join(x->runtime, x->root, "runtime"); join(x->control, x->runtime, "control");
    join(x->client, x->runtime, "client"); join(x->socketPath, x->control, "en0");
    CHECK(mkdir(x->root, 0700) == 0 && chmod(x->root, 0700) == 0);
    CHECK(mkdir(x->runtime, 0700) == 0 && mkdir(x->control, 0700) == 0);
    CHECK(chmod(x->runtime, 0700) == 0 && chmod(x->control, 0700) == 0);
    if (!withServer) return;
    struct Fake *f = &x->fake;
    pthread_mutex_init(&f->lock, NULL);
    CHECK(strlen(x->socketPath) < SUN_CAP);
    snprintf(f->path, sizeof(f->path), "%s", x->socketPath);
    f->fd = socket(AF_UNIX, SOCK_DGRAM, 0); CHECK(f->fd >= 0);
    struct sockaddr_un a; memset(&a, 0, sizeof(a)); a.sun_family = AF_UNIX;
    memcpy(a.sun_path, f->path, strlen(f->path) + 1);
    CHECK(bind(f->fd, (struct sockaddr *)&a, sizeof(a)) == 0);
    CHECK(chmod(f->path, 0770) == 0); /* upstream's mode */
    /* Emulates the required supplicant integration: Darwin's default
     * SO_SNDBUF (2048) would fail every larger reply with EMSGSIZE. */
    int send = 16384;
    CHECK(setsockopt(f->fd, SOL_SOCKET, SO_SNDBUF, &send, sizeof(send)) == 0);
    struct timeval tick = {0, 100000};
    CHECK(setsockopt(f->fd, SOL_SOCKET, SO_RCVTIMEO, &tick, sizeof(tick)) == 0);
    CHECK(pthread_create(&f->thread, NULL, serve, f) == 0);
    x->serving = 1;
}
static void fixture(struct Fixture *x) {
    char root[PATH_MAX];
    int n = snprintf(root, sizeof(root), "%s/r%02u", base, fixtureCounter++);
    CHECK(n > 0 && n < (int)sizeof(root));
    fixtureAt(x, root, 1);
}
static void stopFake(struct Fixture *x) {
    if (!x->serving) return;
    x->fake.stop = 1; pthread_join(x->fake.thread, NULL); close(x->fake.fd);
    pthread_mutex_destroy(&x->fake.lock); x->serving = 0;
}
static int clientSocketsIn(const char *dir) {
    /* Upstream unlinks client sockets on close; count leftovers. */
    char path[PATH_MAX]; int found = 0;
    for (int pid = getpid(), i = 0; i < 400; ++i) {
        snprintf(path, sizeof(path), "%s/wpa_ctrl_%d-%d", dir, pid, i);
        struct stat s; if (!lstat(path, &s)) ++found;
    }
    return found;
}
static int addAllowAcl(const char *path, int link) {
    acl_t acl = acl_init(1); acl_entry_t entry; acl_permset_t permissions; uuid_t uuid;
    int ok = acl && !mbr_uid_to_uuid(geteuid(), uuid) && !acl_create_entry(&acl, &entry) &&
        !acl_set_tag_type(entry, ACL_EXTENDED_ALLOW) && !acl_set_qualifier(entry, uuid) &&
        !acl_get_permset(entry, &permissions) && !acl_add_perm(permissions, ACL_READ_DATA) &&
        !acl_set_permset(entry, permissions) &&
        !(link ? acl_set_link_np(path, ACL_TYPE_EXTENDED, acl) : acl_set_file(path, ACL_TYPE_EXTENDED, acl));
    if (acl) acl_free(acl);
    return ok ? 0 : -1;
}
static int removeAcl(const char *path, int link) {
    acl_t acl = acl_init(0);
    int ok = acl && !(link ? acl_set_link_np(path, ACL_TYPE_EXTENDED, acl) : acl_set_file(path, ACL_TYPE_EXTENDED, acl));
    if (acl) acl_free(acl);
    return ok ? 0 : -1;
}
static double now(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + t.tv_nsec / 1e9;
}
static int opens(const struct Fixture *x) {
    struct BSSupplicantControl *c = (struct BSSupplicantControl *)0x1;
    int rc = BSSupplicantControlOpen(x->root, "en0", &c);
    int ok = rc == 0 && c;
    if (rc != 0) CHECK(c == NULL);
    BSSupplicantControlClose(rc == 0 ? c : NULL);
    return ok;
}


/* Records (does not assert) the host's Unix-datagram limits that make the
 * supplicant-side SO_SNDBUF change an integration requirement. */
static void datagramLimitProbe(void) {
    char a[PATH_MAX], b[PATH_MAX]; join(a, base, "pa"); join(b, base, "pb");
    int s = socket(AF_UNIX, SOCK_DGRAM, 0), r = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(s >= 0 && r >= 0);
    struct sockaddr_un sa, ra; memset(&sa, 0, sizeof(sa)); memset(&ra, 0, sizeof(ra));
    sa.sun_family = ra.sun_family = AF_UNIX;
    memcpy(sa.sun_path, a, strlen(a) + 1); memcpy(ra.sun_path, b, strlen(b) + 1);
    CHECK(bind(s, (struct sockaddr *)&sa, sizeof(sa)) == 0 && bind(r, (struct sockaddr *)&ra, sizeof(ra)) == 0);
    int sndbuf = 0, rcvbuf = 0; socklen_t n = sizeof(int);
    getsockopt(s, SOL_SOCKET, SO_SNDBUF, &sndbuf, &n); n = sizeof(int);
    getsockopt(r, SOL_SOCKET, SO_RCVBUF, &rcvbuf, &n);
    static char data[4200]; memset(data, 'x', sizeof(data));
    char sink[8192];
    int e2048 = sendto(s, data, 2048, 0, (struct sockaddr *)&ra, sizeof(ra)) == 2048 ? 0 : errno;
    if (!e2048) (void)recv(r, sink, sizeof(sink), 0);
    int e2049 = sendto(s, data, 2049, 0, (struct sockaddr *)&ra, sizeof(ra)) == 2049 ? 0 : errno;
    if (!e2049) (void)recv(r, sink, sizeof(sink), 0);
    int big = 16384; CHECK(setsockopt(s, SOL_SOCKET, SO_SNDBUF, &big, sizeof(big)) == 0);
    int e4096 = sendto(s, data, 4096, 0, (struct sockaddr *)&ra, sizeof(ra)) == 4096 ? 0 : errno;
    if (!e4096) (void)recv(r, sink, sizeof(sink), 0);
    int receive = BS_CONTROL_SOCKET_RECEIVE_BUFFER;
    CHECK(setsockopt(r, SOL_SOCKET, SO_RCVBUF, &receive, sizeof(receive)) == 0);
    int e4096r = sendto(s, data, 4096, 0, (struct sockaddr *)&ra, sizeof(ra)) == 4096 ? 0 : errno;
    if (!e4096r) CHECK(recv(r, sink, sizeof(sink), 0) == 4096);
    close(s); close(r); unlink(a); unlink(b);
    printf("datagram-probe: default SO_SNDBUF=%d SO_RCVBUF=%d; send 2048 errno=%d; 2049 errno=%d; "
           "4096 with SNDBUF=16384 errno=%d; plus RCVBUF=%d errno=%d\n", sndbuf, rcvbuf, e2048, e2049, e4096,
           receive, e4096r);
}

/* ------------------------------------------------------------------ */
/* Parser edge cases                                                    */

static int status(const char *text, struct BSControlStatus *s) { return BSControlParseStatus(text, strlen(text), s); }
static int list(const char *text, struct BSControlNetworkList *l) { return BSControlParseNetworkList(text, strlen(text), l); }
static int bss(const char *text, struct BSControlBss *b) { return BSControlParseBss(text, strlen(text), b); }
static int ssid(const char *text, uint8_t *out, size_t *n) { return BSControlDecodeSsid(text, strlen(text), out, n); }

static void parserTests(void) {
    uint8_t raw[BS_CONTROL_SSID_MAX]; size_t n;
    CHECK(!ssid("Home", raw, &n) && n == 4 && !memcmp(raw, "Home", 4));
    CHECK(!ssid("", raw, &n) && n == 0);
    CHECK(!ssid("Caf\\xc3\\xa9", raw, &n) && n == 5 && raw[3] == 0xc3 && raw[4] == 0xa9);
    CHECK(!ssid("\\\"q\\\"\\\\\\e\\n\\r\\t", raw, &n) && n == 8 && raw[0] == '"' && raw[3] == '\\' &&
          raw[4] == 033 && raw[5] == '\n' && raw[6] == '\r' && raw[7] == '\t');
    CHECK(!ssid("\\x00\\x1f\\x7f\\xff", raw, &n) && n == 4 && raw[0] == 0 && raw[3] == 0xff);
    const char *badSsid[] = {"a\"b", "\\x41", "\\x0a", "\\x1b", "\\xC3", "\\xg1", "\\x4", "\\", "\\X41",
        "\\0", "\\101", "a\tb", "\x80", "\x7f", "\\q"};
    for (unsigned i = 0; i < sizeof(badSsid) / sizeof(badSsid[0]); ++i) CHECK(ssid(badSsid[i], raw, &n) && n == 0);
    char longest[4 * 33 + 1] = "";
    for (int i = 0; i < 32; ++i) strcat(longest, "\\xff");
    CHECK(!ssid(longest, raw, &n) && n == 32);
    strcat(longest, "a");
    CHECK(ssid(longest, raw, &n));
    CHECK(BSControlDecodeSsid(NULL, 0, raw, &n) && BSControlDecodeSsid("a", 1, NULL, &n));

    struct BSControlStatus s;
    CHECK(!status(statusDisconnected, &s) && s.state == BS_CONTROL_STATE_DISCONNECTED && !s.hasBssid && !s.hasSsid);
    const char completed[] = "bssid=02:aa:bb:cc:dd:ee\nfreq=5180\nssid=Caf\\xc3\\xa9\nid=1\nid_str=cafe_2\n"
        "mode=station\npassphrase=hunter22-secret\nwifi_generation=6\npairwise_cipher=CCMP\n"
        "Supplicant PAE state=AUTHENTICATED\nselectedMethod=0 (EAP-NONE)\n\nsae_group=19\n"
        "wpa_state=COMPLETED\nip_address=192.0.2.4\naddress=02:00:00:00:00:01\n";
    CHECK(!status(completed, &s) && s.state == BS_CONTROL_STATE_COMPLETED && s.hasBssid && s.bssid[5] == 0xee &&
          s.hasFrequency && s.frequency == 5180 && s.hasSsid && s.ssidLength == 5 && s.hasNetworkId &&
          s.networkId == 1 && s.hasIdString && !strcmp(s.idString, "cafe_2"));
    /* Nothing outside the typed fields is retained (e.g. a passphrase line). */
    CHECK(!memmem(&s, sizeof(s), "hunter22", 8));
    CHECK(!status("bssid=02:aa:bb:cc:dd:ee\nfreq=2412\nwpa_state=ASSOCIATED\n", &s) &&
          s.state == BS_CONTROL_STATE_ASSOCIATED && !s.hasSsid);
    const char *badStatus[] = {
        "bssid=02:aa:bb:cc:dd:ee\nfreq=5180\nssid=Home\nid=0\n",                 /* truncated before wpa_state */
        "wpa_state=DISCONNECTED",                                              /* no final newline */
        "wpa_state=DISCONNECTED\nwpa_state=SCANNING\n",
        "wpa_state=UNKNOWN\n", "wpa_state=completed\n", "wpa_state=\n", "",
        "bssid=02:AA:bb:cc:dd:ee\nfreq=1\nwpa_state=COMPLETED\n",
        "bssid=02:aa:bb:cc:dd\nfreq=1\nwpa_state=COMPLETED\n",
        "bssid=02:aa:bb:cc:dd:ee\nbssid=02:aa:bb:cc:dd:ee\nfreq=1\nwpa_state=COMPLETED\n",
        "freq=5180\nwpa_state=COMPLETED\n",                                     /* associated, no bssid */
        "bssid=02:aa:bb:cc:dd:ee\nfreq=1\nwpa_state=SCANNING\n",               /* not associated, bssid */
        "bssid=02:aa:bb:cc:dd:ee\nfreq=05180\nwpa_state=COMPLETED\n",
        "bssid=02:aa:bb:cc:dd:ee\nfreq=1000001\nwpa_state=COMPLETED\n",
        "bssid=02:aa:bb:cc:dd:ee\nfreq=1\nssid=Home\nwpa_state=COMPLETED\n",   /* ssid without id */
        "bssid=02:aa:bb:cc:dd:ee\nfreq=1\nssid=Home\nid=2147483648\nwpa_state=COMPLETED\n",
        "bssid=02:aa:bb:cc:dd:ee\nfreq=1\nssid=Home\nid=-1\nwpa_state=COMPLETED\n",
        "bssid=02:aa:bb:cc:dd:ee\nfreq=1\nid_str=home\nwpa_state=COMPLETED\n", /* id_str without id */
        "bssid=02:aa:bb:cc:dd:ee\nfreq=1\nssid=Home\nid=0\nid_str=a b\nwpa_state=COMPLETED\n",
        "bssid=02:aa:bb:cc:dd:ee\nfreq=1\nssid=H\"\nid=0\nwpa_state=COMPLETED\n",
        "wpa_state=DISCONNECTED\nbssid=02:aa:bb:cc:dd:ee\n",                  /* after wpa_state */
        "wpa_state=DISCONNECTED\nx=\x01\n", "wpa_state=DISCONNECTED\nx=\x7f\n"};
    for (unsigned i = 0; i < sizeof(badStatus) / sizeof(badStatus[0]); ++i) {
        memset(&s, 0x5a, sizeof(s));
        CHECK(status(badStatus[i], &s) && s.state == 0 && !s.hasBssid && !s.idString[0]);
    }
    CHECK(BSControlParseStatus("wpa_state=DISCONNECTED\n\0", 24, &s));
    char longId[200] = "bssid=02:aa:bb:cc:dd:ee\nfreq=1\nssid=a\nid=0\nid_str=";
    size_t prefix = strlen(longId);
    memset(longId + prefix, 'a', 64); strcpy(longId + prefix + 64, "\nwpa_state=COMPLETED\n");
    CHECK(!status(longId, &s) && strlen(s.idString) == 64);
    memset(longId + prefix, 'a', 65); strcpy(longId + prefix + 65, "\nwpa_state=COMPLETED\n");
    CHECK(status(longId, &s));

    struct BSControlNetworkList l;
    CHECK(!list("network id / ssid / bssid / flags\n", &l) && l.count == 0);
    CHECK(!list(listReply, &l) && l.count == 2 && l.entries[0].id == 0 && l.entries[0].anyBssid &&
          l.entries[0].flags == BS_CONTROL_NETWORK_CURRENT && l.entries[0].ssidLength == 4 &&
          l.entries[1].id == 1 && !l.entries[1].anyBssid && l.entries[1].bssid[1] == 0x11 &&
          l.entries[1].flags == (BS_CONTROL_NETWORK_DISABLED | BS_CONTROL_NETWORK_TEMP_DISABLED) &&
          l.entries[1].ssidLength == 9 && l.entries[1].ssid[3] == 0xc3 && l.entries[1].ssid[6] == 0x22);
    CHECK(!list("network id / ssid / bssid / flags\n7\t\tany\t[CURRENT][DISABLED][TEMP-DISABLED][P2P-PERSISTENT]\n", &l) &&
          l.entries[0].flags == 0xf && l.entries[0].ssidLength == 0);
    const char *badList[] = {"", "network id / ssid / bssid / flags", "network id / ssid / bssid\n",
        "network id / ssid / bssid / flags\n0\tHome\tany\t[DISABLED][CURRENT]\n",
        "network id / ssid / bssid / flags\n0\tHome\tany\t[CURRENT][CURRENT]\n",
        "network id / ssid / bssid / flags\n0\tHome\tany\t[OTHER]\n",
        "network id / ssid / bssid / flags\n0\tHome\tany\t\n0\tWork\tany\t\n",
        "network id / ssid / bssid / flags\n0\tHome\tany\n",
        "network id / ssid / bssid / flags\n0\tHome\tany\t\textra\n",
        "network id / ssid / bssid / flags\n00\tHome\tany\t\n",
        "network id / ssid / bssid / flags\n-1\tHome\tany\t\n",
        "network id / ssid / bssid / flags\n0\tHome\tANY\t\n",
        "network id / ssid / bssid / flags\n0\tHo\"me\tany\t\n",
        "network id / ssid / bssid / flags\n0\tHome\tany\t[CURRENT]"};
    for (unsigned i = 0; i < sizeof(badList) / sizeof(badList[0]); ++i) CHECK(list(badList[i], &l) && l.count == 0);
    static char many[8192];
    strcpy(many, "network id / ssid / bssid / flags\n");
    for (int i = 0; i < 33; ++i) snprintf(many + strlen(many), sizeof(many) - strlen(many), "%d\tn\tany\t\n", i);
    CHECK(list(many, &l));                                       /* 33 entries > bound */
    char *cut = many; for (int k = 0; k < 33; ++k) cut = strchr(cut, '\n') + 1; /* header + 32 entries */
    *cut = 0;
    CHECK(!list(many, &l) && l.count == 32);
    /* A reply close to upstream's 4096-byte buffer may have dropped entries. */
    strcpy(many, "network id / ssid / bssid / flags\n");
    for (int i = 0; strlen(many) < 3900; ++i) {
        snprintf(many + strlen(many), sizeof(many) - strlen(many), "%d\t", i);
        for (int k = 0; k < 32; ++k) strcat(many, "\\xff");
        strcat(many, "\tany\t\n");
    }
    CHECK(strlen(many) < 4096 && list(many, &l));

    char id[BS_CONTROL_ID_STRING_MAX + 1];
    CHECK(!BSControlParseIdString("\"home-1\"", 8, id) && !strcmp(id, "home-1"));
    const char *badId[] = {"home-1", "686f6d65", "\"\"", "\"home\"\n", "\"a b\"", "\"a\"b\"", "\"", "\"home"};
    for (unsigned i = 0; i < sizeof(badId) / sizeof(badId[0]); ++i)
        CHECK(BSControlParseIdString(badId[i], strlen(badId[i]), id) && !id[0]);
    char quoted[70] = "\""; memset(quoted + 1, 'Z', 64); quoted[65] = '"'; quoted[66] = 0;
    CHECK(!BSControlParseIdString(quoted, 66, id) && strlen(id) == 64);
    quoted[65] = 'Z'; quoted[66] = '"'; quoted[67] = 0;
    CHECK(BSControlParseIdString(quoted, 67, id));

    struct BSControlBss b;
    CHECK(!bss(bssFirst, &b) && b.id == 3 && b.bssid[0] == 0x02 && b.bssid[5] == 0xee && b.hasFrequency &&
          b.frequency == 5180 && b.hasLevel && b.level == -48 && b.hasSsid && b.ssidLength == 4 &&
          !strcmp(b.flags, "[WPA2-PSK-CCMP][ESS]"));
    CHECK(!bss(bssSecond, &b) && b.id == 4 && b.hasSsid && b.ssidLength == 0);
    CHECK(!bss("id=0\nbssid=02:aa:bb:cc:dd:ee\nlevel=-2147483648\nwps_device_name=\xc3\xa9\n", &b) &&
          b.level == INT32_MIN && !b.hasSsid && !b.hasFrequency);
    CHECK(!bss("id=3\nbssid=02:00:00:00:00:09\nfreq=5180\nie="
               "ff106bb0010d020000000077090851020100ff0c6c0100000000000000000000\n",&b) &&
          b.hasMl && b.mld[5]==0x77 && b.linkId==9 && b.hasEml && b.eml==0x251 && b.hasEht && !b.hasRsn);
    char flags[300] = "id=1\nbssid=02:aa:bb:cc:dd:ee\nflags=";
    prefix = strlen(flags); memset(flags + prefix, 'F', 255); strcpy(flags + prefix + 255, "\n");
    CHECK(!bss(flags, &b) && strlen(b.flags) == 255);
    memset(flags + prefix, 'F', 256); strcpy(flags + prefix + 256, "\n");
    CHECK(bss(flags, &b));
    const char *badBss[] = {"bssid=02:aa:bb:cc:dd:ee\nid=1\n", "id=1\n", "id=1\nbssid=02:aa:bb:cc:dd:ee\nid=2\n",
        "id=1\nbssid=02:aa:bb:cc:dd:ee\nlevel=-0\n", "id=1\nbssid=02:aa:bb:cc:dd:ee\nlevel=-2147483649\n",
        "id=1\nbssid=02:aa:bb:cc:dd:ee\nfreq=-5\n", "id=1\nbssid=02:aa:bb:cc:dd:ee\nssid=a\nssid=b\n",
        "id=1\nbssid=02:aa:bb:cc:dd:ee\nflags=\xc3\xa9\n", "id=2147483648\nbssid=02:aa:bb:cc:dd:ee\n",
        "id=1\nbssid=02:aa:bb:cc:dd:ee", "FAIL\n", "OK\n"};
    for (unsigned i = 0; i < sizeof(badBss) / sizeof(badBss[0]); ++i) CHECK(bss(badBss[i], &b) && b.id == 0);

    struct BSControlEvent e;
    CHECK(!BSControlParseEvent("<3>CTRL-EVENT-SCAN-RESULTS ", 27, &e) && e.kind == BS_CONTROL_EVENT_SCAN_RESULTS &&
          e.priority == 3 && e.length == 24 && !strcmp(e.text, "CTRL-EVENT-SCAN-RESULTS "));
    CHECK(!BSControlParseEvent("<3>CTRL-EVENT-SCAN-RESULTS", 26, &e) && e.kind == BS_CONTROL_EVENT_SCAN_RESULTS);
    const char connected[] = "<3>CTRL-EVENT-CONNECTED - Connection to 02:aa:bb:cc:dd:ee completed [id=0 id_str=home-1]";
    CHECK(!BSControlParseEvent(connected, strlen(connected), &e) && e.kind == BS_CONTROL_EVENT_CONNECTED);
    CHECK(!BSControlParseEvent("<4>CTRL-EVENT-CONNECTEDX", 24, &e) && e.kind == BS_CONTROL_EVENT_OTHER);
    CHECK(!BSControlParseEvent("<3>CTRL-EVENT-TERMINATING ", 26, &e) && e.kind == BS_CONTROL_EVENT_TERMINATING);
    const char *badEvent[] = {"CTRL-EVENT-SCAN-RESULTS ", "<a>X", "<3>", "<3X", "<3>a\nb", "<3>a\x01", "<10>X"};
    for (unsigned i = 0; i < sizeof(badEvent) / sizeof(badEvent[0]); ++i)
        CHECK(BSControlParseEvent(badEvent[i], strlen(badEvent[i]), &e) && !e.length);
    static char big[BS_CONTROL_EVENT_MAX + 2];
    memset(big, 'x', sizeof(big)); memcpy(big, "<2>", 3);
    CHECK(!BSControlParseEvent(big, BS_CONTROL_EVENT_MAX, &e) && e.length == BS_CONTROL_EVENT_MAX - 3);
    CHECK(BSControlParseEvent(big, BS_CONTROL_EVENT_MAX + 1, &e));

    struct BSControlNetworkMap map; memset(&map, 0, sizeof(map));
    map.count = 2; map.entries[0].id = 4; map.entries[0].hasIdString = 1; strcpy(map.entries[0].idString, "home");
    map.entries[1].id = 9;
    uint32_t found = 77;
    CHECK(!BSControlNetworkMapFindId(&map, "home", &found) && found == 4);
    CHECK(BSControlNetworkMapFindId(&map, "work", &found) && found == 4);
    CHECK(!strcmp(BSControlNetworkMapFindIdString(&map, 4), "home") && !BSControlNetworkMapFindIdString(&map, 9) &&
          !BSControlNetworkMapFindIdString(&map, 5));
    map.count = 99;
    CHECK(BSControlNetworkMapFindId(&map, "home", &found) && !BSControlNetworkMapFindIdString(&map, 4));
}

/* ------------------------------------------------------------------ */
/* Real upstream wpa_ctrl against the fake                              */

static void happyPath(void) {
    struct Fixture x; fixture(&x);
    struct stat st;
    CHECK(lstat(x.client, &st) && errno == ENOENT);
    struct BSSupplicantControl *c = NULL;
    CHECK(BSSupplicantControlOpen(x.root, "en0", &c) == 0 && c);
    CHECK(!lstat(x.client, &st) && S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 0700);
    CHECK(fakeCount(&x.fake) == 0); /* Open never sends */

    struct BSControlStatus s;
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_ACCEPTED && s.state == BS_CONTROL_STATE_DISCONNECTED);
    struct BSControlNetworkList l;
    CHECK(BSSupplicantControlListNetworks(c, &l) == BS_WPA_ACCEPTED && l.count == 2);
    char id[BS_CONTROL_ID_STRING_MAX + 1];
    CHECK(BSSupplicantControlNetworkIdString(c, 0, id) == BS_WPA_ACCEPTED && !strcmp(id, "home-1"));
    CHECK(BSSupplicantControlNetworkIdString(c, 5, id) == BS_WPA_REJECTED && !id[0]);
    struct BSControlNetworkMap map;
    CHECK(BSSupplicantControlNetworkMap(c, &map) == BS_WPA_ACCEPTED && map.count == 2 &&
          map.entries[1].hasIdString && !strcmp(map.entries[1].idString, "cafe_2") &&
          map.entries[0].flags == BS_CONTROL_NETWORK_CURRENT);
    uint32_t networkId = 99;
    CHECK(!BSControlNetworkMapFindId(&map, "cafe_2", &networkId) && networkId == 1);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_SELECT_NETWORK, 0) == BS_WPA_ACCEPTED);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_SELECT_NETWORK, 7) == BS_WPA_REJECTED);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_ENABLE_NETWORK_ALL, 0) == BS_WPA_ACCEPTED);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_DISCONNECT, 0) == BS_WPA_ACCEPTED);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_RECONFIGURE, 0) == BS_WPA_ACCEPTED);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_SCAN_ONLY, 0) == BS_WPA_REJECTED); /* FAIL-BUSY */
    CHECK(BSSupplicantControlMutate(c, BS_WPA_RADIO_DISABLE, 0) == BS_WPA_ACCEPTED);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_RADIO_ENABLE, 0) == BS_WPA_REJECTED);
    struct BSControlBss b;
    CHECK(BSSupplicantControlBss(c, 1, 0, &b) == BS_WPA_ACCEPTED && b.id == 3);
    CHECK(BSSupplicantControlBss(c, 0, b.id, &b) == BS_WPA_ACCEPTED && b.id == 4);
    CHECK(BSSupplicantControlBss(c, 0, b.id, &b) == BS_WPA_END && b.id == 0);

    /* Invalid requests never reach the server. */
    unsigned before = fakeCount(&x.fake);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_SELECT_NETWORK, BS_CONTROL_ID_MAX + 1U) == BS_WPA_INVALID);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_SELECT_NETWORK, UINT32_MAX) == BS_WPA_INVALID);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_DISCONNECT, 5) == BS_WPA_INVALID);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_RADIO_DISABLE, 1) == BS_WPA_INVALID);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_RADIO_ENABLE, 1) == BS_WPA_INVALID);
    CHECK(BSSupplicantControlMutate(c, (enum BSControlMutation)0, 0) == BS_WPA_INVALID);
    CHECK(BSSupplicantControlMutate(c, (enum BSControlMutation)99, 0) == BS_WPA_INVALID);
    CHECK(BSSupplicantControlNetworkIdString(c, BS_CONTROL_ID_MAX + 1U, id) == BS_WPA_INVALID);
    CHECK(BSSupplicantControlBss(c, 1, 3, &b) == BS_WPA_INVALID);
    CHECK(BSSupplicantControlBss(c, 0, BS_CONTROL_ID_MAX + 1U, &b) == BS_WPA_INVALID);
    CHECK(BSSupplicantControlStatus(c, NULL) == BS_WPA_INVALID);
    CHECK(BSSupplicantControlStatus(NULL, &s) == BS_WPA_UNAVAILABLE);
    CHECK(BSSupplicantControlMutate(NULL, BS_WPA_DISCONNECT, 0) == BS_WPA_UNAVAILABLE);
    CHECK(BSSupplicantControlDetach(c) == BS_WPA_REJECTED);
    struct BSControlEvent e;
    CHECK(BSSupplicantControlReceiveEvent(c, &e) == BS_WPA_UNAVAILABLE);
    CHECK(BSSupplicantControlMonitorDescriptor(c) == -1);
    CHECK(fakeCount(&x.fake) == before);

    const char *expected[] = {"STATUS", "LIST_NETWORKS", "GET_NETWORK 0 id_str", "GET_NETWORK 5 id_str",
        "LIST_NETWORKS", "GET_NETWORK 0 id_str", "GET_NETWORK 1 id_str", "SELECT_NETWORK 0", "SELECT_NETWORK 7",
        "ENABLE_NETWORK all", "DISCONNECT", "RECONFIGURE", "SCAN TYPE=ONLY", "SET radio_disabled 1",
        "SET radio_disabled 0", "BSS FIRST MASK=1c87", "BSS NEXT-3 MASK=1c87", "BSS NEXT-4 MASK=1c87"};
    CHECK(fakeCount(&x.fake) == sizeof(expected) / sizeof(expected[0]));
    char first[SUN_CAP], peer[SUN_CAP];
    fakePeer(&x.fake, 0, first);
    char prefix[PATH_MAX]; snprintf(prefix, sizeof(prefix), "%s/wpa_ctrl_%d-", x.client, (int)getpid());
    CHECK(!strncmp(first, prefix, strlen(prefix)));
    for (unsigned i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        CHECK(!strcmp(x.fake.commands[i], expected[i]));
        fakePeer(&x.fake, i, peer);
        CHECK(!strcmp(peer, first)); /* one command connection throughout */
    }
    CHECK(x.fake.violations == 0);
    BSSupplicantControlClose(c);
    CHECK(clientSocketsIn(x.client) == 0);
    stopFake(&x);
}

/* Every mutation selector, including out-of-range values, can emit only an
 * allowlisted literal. FLUSH (upstream radio_disable(0)) is never sent, and the
 * radio commands are the only SET forms. */
static void mutationSpace(void) {
    struct Fixture x; fixture(&x);
    struct BSSupplicantControl *c = NULL;
    CHECK(BSSupplicantControlOpen(x.root, "en0", &c) == 0);
    for (int op = -2; op <= 64; ++op) {
        for (uint32_t id = 0; id < 2; ++id) (void)BSSupplicantControlMutate(c, (enum BSControlMutation)op, id);
    }
    unsigned sets = 0;
    for (unsigned i = 0; i < fakeCount(&x.fake); ++i) {
        const char *command = x.fake.commands[i];
        CHECK(strncmp(command, "FLUSH", 5) != 0 && strstr(command, "FLUSH") == NULL);
        if (!strncmp(command, "SET", 3)) {
            CHECK(!strcmp(command, "SET radio_disabled 1") || !strcmp(command, "SET radio_disabled 0"));
            ++sets;
        }
        CHECK(allowlisted(command));
    }
    CHECK(sets == 2 && fakeCountOf(&x.fake, "SET radio_disabled 1") == 1 &&
          fakeCountOf(&x.fake, "SET radio_disabled 0") == 1);
    CHECK(!allowlisted("FLUSH") && !allowlisted("SET radio_disabled 2") && !allowlisted("SET ap_scan 1"));
    CHECK(x.fake.violations == 0);
    BSSupplicantControlClose(c);
    stopFake(&x);
}

static void boundsAndMalformed(void) {
    struct Fixture x; fixture(&x);
    struct BSSupplicantControl *c = NULL;
    CHECK(BSSupplicantControlOpen(x.root, "en0", &c) == 0);
    static char reply[4200];
    /* Exactly BS_CONTROL_RESPONSE_MAX bytes is accepted. */
    strcpy(reply, "wpa_state=SCANNING\n");
    while (strlen(reply) < BS_CONTROL_RESPONSE_MAX - 40) strcat(reply, "pad=0123456789\n");
    size_t used = strlen(reply), fill = BS_CONTROL_RESPONSE_MAX - used - 3;
    memcpy(reply + used, "x=", 2); memset(reply + used + 2, 'y', fill); reply[used + 2 + fill] = '\n';
    fakeScript(&x.fake, "STATUS", reply, BS_CONTROL_RESPONSE_MAX, 0, 0);
    struct BSControlStatus s;
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_ACCEPTED && s.state == BS_CONTROL_STATE_SCANNING);
    /* One byte more is truncation: rejected and the connection discarded. */
    memmove(reply + 1, reply, BS_CONTROL_RESPONSE_MAX); reply[0] = 'z';
    fakeScript(&x.fake, "STATUS", reply, BS_CONTROL_RESPONSE_MAX + 1, 0, 0);
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_MALFORMED && s.state == 0);
    fakeScript(&x.fake, "STATUS", "", 0, 0, 0);
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_MALFORMED);
    fakeScript(&x.fake, "STATUS", "OK\n", 3, 0, 0);
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_MALFORMED);
    fakeScript(&x.fake, "STATUS", "FAIL\n", 5, 0, 0);
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_REJECTED);
    fakeScript(&x.fake, "STATUS", "wpa_state=X\n", 12, 0, 0);
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_MALFORMED);
    /* Mutation: anything but OK/FAIL forms is outcome-unknown, never retried. */
    fakeScript(&x.fake, "DISCONNECT", "OK", 2, 0, 0);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_DISCONNECT, 0) == BS_WPA_OUTCOME_UNKNOWN);
    fakeScript(&x.fake, "RECONFIGURE", "OK\nOK\n", 6, 0, 0);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_RECONFIGURE, 0) == BS_WPA_OUTCOME_UNKNOWN);
    fakeScript(&x.fake, "ENABLE_NETWORK all", "UNKNOWN COMMAND\n", 16, 0, 0);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_ENABLE_NETWORK_ALL, 0) == BS_WPA_REJECTED);
    fakeScript(&x.fake, "SCAN TYPE=ONLY", reply, BS_CONTROL_RESPONSE_MAX + 1, 0, 0);
    CHECK(BSSupplicantControlMutate(c, BS_WPA_SCAN_ONLY, 0) == BS_WPA_OUTCOME_UNKNOWN);
    fakeScript(&x.fake, "GET_NETWORK 0 id_str", "686f6d65", 8, 0, 0);
    char id[BS_CONTROL_ID_STRING_MAX + 1];
    CHECK(BSSupplicantControlNetworkIdString(c, 0, id) == BS_WPA_MALFORMED && !id[0]);
    /* Duplicate id_str values make the mapping ambiguous. */
    fakeScript(&x.fake, "GET_NETWORK 1 id_str", "\"home-1\"", 8, 0, 0);
    struct BSControlNetworkMap map;
    CHECK(BSSupplicantControlNetworkMap(c, &map) == BS_WPA_MALFORMED && map.count == 0);
    fakeScript(&x.fake, "BSS FIRST MASK=1c87", "id=1\n", 5, 0, 0);
    struct BSControlBss b;
    CHECK(BSSupplicantControlBss(c, 1, 0, &b) == BS_WPA_MALFORMED);
    CHECK(fakeCountOf(&x.fake, "DISCONNECT") == 1 && fakeCountOf(&x.fake, "RECONFIGURE") == 1 &&
          fakeCountOf(&x.fake, "SCAN TYPE=ONLY") == 1);
    /* Each discard switched to a fresh client address. */
    char a[SUN_CAP], z[SUN_CAP];
    fakePeer(&x.fake, 0, a); fakePeer(&x.fake, 1, z);
    CHECK(!strcmp(a, z));   /* ACCEPTED keeps the connection */
    fakePeer(&x.fake, 2, a);
    CHECK(strcmp(a, z));    /* after MALFORMED (oversized) a new connection */
    CHECK(x.fake.violations == 0);
    BSSupplicantControlClose(c);
    CHECK(clientSocketsIn(x.client) == 0);
    stopFake(&x);
}

static void staleDatagram(void) {
    struct Fixture x; fixture(&x);
    struct BSSupplicantControl *c = NULL;
    CHECK(BSSupplicantControlOpen(x.root, "en0", &c) == 0);
    fakeScript(&x.fake, "LIST_NETWORKS", listReply, strlen(listReply), 1, 0);
    struct BSControlNetworkList l;
    CHECK(BSSupplicantControlListNetworks(c, &l) == BS_WPA_ACCEPTED && l.count == 2);
    usleep(50000); /* let the duplicate arrive */
    struct BSControlStatus s;
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_ACCEPTED && s.state == BS_CONTROL_STATE_DISCONNECTED);
    char a[SUN_CAP], b[SUN_CAP];
    fakePeer(&x.fake, 0, a); fakePeer(&x.fake, 1, b);
    CHECK(strcmp(a, b)); /* the pending stray forced a fresh connection before send */
    BSSupplicantControlClose(c);
    stopFake(&x);
}

static void timeoutAndLateReply(void) {
    struct Fixture x; fixture(&x);
    struct BSSupplicantControl *c = NULL;
    CHECK(BSSupplicantControlOpen(x.root, "en0", &c) == 0);
    struct BSControlStatus s;
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_ACCEPTED);
    fakeScript(&x.fake, "SCAN TYPE=ONLY", "OK\n", 3, 0, 10800);
    double start = now();
    enum BSControlOutcome outcome = BSSupplicantControlMutate(c, BS_WPA_SCAN_ONLY, 0);
    double elapsed = now() - start;
    CHECK(outcome == BS_WPA_OUTCOME_UNKNOWN);
    CHECK(elapsed >= 9.9 && elapsed < 10.8); /* upstream's fixed 10 s select deadline */
    /* Next command uses a fresh connection; the late "OK\n" cannot answer it. */
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_ACCEPTED && s.state == BS_CONTROL_STATE_DISCONNECTED);
    pthread_mutex_lock(&x.fake.lock);
    int lateSent = x.fake.lateSent, lateErrno = x.fake.lateErrno;
    pthread_mutex_unlock(&x.fake.lock);
    CHECK(!lateSent && (lateErrno == ENOENT || lateErrno == ECONNREFUSED));
    CHECK(fakeCountOf(&x.fake, "SCAN TYPE=ONLY") == 1); /* no automatic retry */
    char a[SUN_CAP], b[SUN_CAP];
    fakePeer(&x.fake, 1, a); fakePeer(&x.fake, 2, b);
    CHECK(strcmp(a, b));
    BSSupplicantControlClose(c);
    CHECK(clientSocketsIn(x.client) == 0);
    stopFake(&x);
    printf("timeout: SCAN TYPE=ONLY outcome-unknown after %.3f s; late reply errno %d\n", elapsed, lateErrno);
}

static void monitorTests(void) {
    struct Fixture x; fixture(&x);
    struct BSSupplicantControl *c = NULL;
    CHECK(BSSupplicantControlOpen(x.root, "en0", &c) == 0);
    struct BSControlStatus s;
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_ACCEPTED);
    fakeScript(&x.fake, "ATTACH", "FAIL\n", 5, 0, 0);
    CHECK(BSSupplicantControlAttach(c) == BS_WPA_UNAVAILABLE && BSSupplicantControlMonitorDescriptor(c) == -1);
    CHECK(BSSupplicantControlAttach(c) == BS_WPA_ACCEPTED);
    int fd = BSSupplicantControlMonitorDescriptor(c), rcvbuf = 0, nosig = 0;
    socklen_t optionLength = sizeof(rcvbuf);
    CHECK(fd >= 0 && fd < FD_SETSIZE && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
    CHECK(!getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, &optionLength) && rcvbuf >= BS_CONTROL_SOCKET_RECEIVE_BUFFER);
    optionLength = sizeof(nosig);
    CHECK(!getsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, &optionLength) && nosig);
    unsigned before = fakeCount(&x.fake);
    CHECK(BSSupplicantControlAttach(c) == BS_WPA_REJECTED && fakeCount(&x.fake) == before);
    char command[SUN_CAP], monitor[SUN_CAP];
    fakePeer(&x.fake, 0, command); fakePeer(&x.fake, before - 1, monitor);
    CHECK(strcmp(command, monitor)); /* separate socket for the monitor */

    struct BSControlEvent e;
    CHECK(BSSupplicantControlReceiveEvent(c, &e) == BS_WPA_NO_EVENT);
    const char scan[] = "<3>CTRL-EVENT-SCAN-RESULTS ";
    fakeEmit(&x.fake, scan, strlen(scan));
    usleep(20000);
    /* An event queued on the monitor does not disturb the command connection. */
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_ACCEPTED && s.state == BS_CONTROL_STATE_DISCONNECTED);
    fakePeer(&x.fake, fakeCount(&x.fake) - 1, monitor);
    CHECK(!strcmp(monitor, command));
    CHECK(BSSupplicantControlReceiveEvent(c, &e) == BS_WPA_ACCEPTED && e.kind == BS_CONTROL_EVENT_SCAN_RESULTS);
    CHECK(BSSupplicantControlReceiveEvent(c, &e) == BS_WPA_NO_EVENT);
    static char big[BS_CONTROL_EVENT_MAX + 1];
    memset(big, 'x', sizeof(big)); memcpy(big, "<2>", 3);
    fakeEmit(&x.fake, big, sizeof(big));
    fakeEmit(&x.fake, big, BS_CONTROL_EVENT_MAX);
    const char bad[] = "no-priority";
    fakeEmit(&x.fake, bad, strlen(bad));
    const char done[] = "<3>CTRL-EVENT-DISCONNECTED bssid=02:aa:bb:cc:dd:ee reason=3 locally_generated=1";
    fakeEmit(&x.fake, done, strlen(done));
    usleep(20000);
    CHECK(BSSupplicantControlReceiveEvent(c, &e) == BS_WPA_MALFORMED && !e.length);
    CHECK(BSSupplicantControlReceiveEvent(c, &e) == BS_WPA_ACCEPTED && e.length == BS_CONTROL_EVENT_MAX - 3 &&
          e.kind == BS_CONTROL_EVENT_OTHER && e.priority == 2);
    CHECK(BSSupplicantControlReceiveEvent(c, &e) == BS_WPA_MALFORMED);
    CHECK(BSSupplicantControlReceiveEvent(c, &e) == BS_WPA_ACCEPTED && e.kind == BS_CONTROL_EVENT_DISCONNECTED);
    /* DETACH goes over the monitor; queued events are dropped with it. */
    fakeEmit(&x.fake, scan, strlen(scan));
    usleep(20000);
    CHECK(BSSupplicantControlDetach(c) == BS_WPA_ACCEPTED);
    pthread_mutex_lock(&x.fake.lock);
    CHECK(!x.fake.attached && !strcmp(x.fake.commands[x.fake.count - 1], "DETACH"));
    pthread_mutex_unlock(&x.fake.lock);
    CHECK(BSSupplicantControlMonitorDescriptor(c) == -1);
    CHECK(BSSupplicantControlReceiveEvent(c, &e) == BS_WPA_UNAVAILABLE);
    CHECK(BSSupplicantControlDetach(c) == BS_WPA_REJECTED);
    CHECK(BSSupplicantControlAttach(c) == BS_WPA_ACCEPTED);
    BSSupplicantControlClose(c); /* closes an attached monitor without DETACH */
    CHECK(clientSocketsIn(x.client) == 0);
    CHECK(x.fake.violations == 0);
    stopFake(&x);
}

/* ------------------------------------------------------------------ */
/* Private path policy                                                  */

static void pathTests(void) {
    struct Fixture x; fixture(&x);
    struct BSSupplicantControl *c = (struct BSSupplicantControl *)0x1;
    CHECK(opens(&x));
    const char *badNames[] = {"en0\nSTATUS", "wl0", "en", "en0a", "en01234567890123", "../en0", "", "EN0"};
    for (unsigned i = 0; i < sizeof(badNames) / sizeof(badNames[0]); ++i) {
        c = (struct BSSupplicantControl *)0x1;
        CHECK(BSSupplicantControlOpen(x.root, badNames[i], &c) < 0 && !c);
    }
    c = (struct BSSupplicantControl *)0x1;
    CHECK(BSSupplicantControlOpen(NULL, "en0", &c) < 0 && !c);
    CHECK(BSSupplicantControlOpen("relative/root", "en0", &c) < 0 && !c);
    CHECK(BSSupplicantControlOpen(x.root, "en0", NULL) < 0);
    CHECK(BSSupplicantControlOpen(x.root, "en1", &c) < 0 && !c); /* no such socket */

    /* Directory modes. */
    CHECK(chmod(x.client, 0755) == 0); CHECK(!opens(&x)); CHECK(chmod(x.client, 0700) == 0);
    CHECK(chmod(x.client, 0500) == 0); CHECK(!opens(&x)); CHECK(chmod(x.client, 0700) == 0);
    CHECK(chmod(x.control, 0750) == 0); CHECK(!opens(&x)); CHECK(chmod(x.control, 0700) == 0);
    CHECK(chmod(x.runtime, 0711) == 0); CHECK(!opens(&x)); CHECK(chmod(x.runtime, 0700) == 0);
    CHECK(chmod(x.root, 0770) == 0); CHECK(!opens(&x)); CHECK(chmod(x.root, 0700) == 0);
    CHECK(!addAllowAcl(x.client, 0)); CHECK(!opens(&x)); CHECK(!removeAcl(x.client, 0));
    CHECK(opens(&x));

    /* Symlinked client directory (pointing at a valid private directory). */
    char aside[PATH_MAX]; join(aside, x.runtime, "client-real");
    CHECK(rename(x.client, aside) == 0 && symlink(aside, x.client) == 0);
    CHECK(!opens(&x));
    CHECK(unlink(x.client) == 0 && rename(aside, x.client) == 0);
    /* Symlinked control directory. */
    join(aside, x.runtime, "control-real");
    CHECK(rename(x.control, aside) == 0 && symlink(aside, x.control) == 0);
    CHECK(!opens(&x));
    CHECK(unlink(x.control) == 0 && rename(aside, x.control) == 0);
    CHECK(opens(&x));

    /* Control socket checks. */
    CHECK(chmod(x.socketPath, 0777) == 0); CHECK(!opens(&x));
    CHECK(chmod(x.socketPath, 0774) == 0); CHECK(!opens(&x));
    CHECK(chmod(x.socketPath, 0170) == 0); CHECK(!opens(&x));
    CHECK(chmod(x.socketPath, 0600) == 0); CHECK(opens(&x));
    CHECK(chmod(x.socketPath, 0770) == 0); CHECK(opens(&x));
    CHECK(!addAllowAcl(x.socketPath, 1)); CHECK(!opens(&x)); CHECK(!removeAcl(x.socketPath, 1));
    CHECK(opens(&x));
    char second[PATH_MAX]; join(second, x.control, "en9");
    if (link(x.socketPath, second) == 0) { /* hard-linked socket inode */
        CHECK(!opens(&x)); CHECK(unlink(second) == 0); CHECK(opens(&x));
    }
    join(aside, x.control, "en7");
    CHECK(rename(x.socketPath, aside) == 0 && symlink(aside, x.socketPath) == 0);
    CHECK(!opens(&x));
    CHECK(unlink(x.socketPath) == 0);
    int file = open(x.socketPath, O_CREAT | O_EXCL | O_WRONLY, 0600); CHECK(file >= 0); close(file);
    CHECK(!opens(&x));
    CHECK(unlink(x.socketPath) == 0 && rename(aside, x.socketPath) == 0);
    CHECK(opens(&x));
    CHECK(x.fake.count == 0 && x.fake.violations == 0); /* validation never sends */
    stopFake(&x);

    /* A regular file where the client directory should be. */
    struct Fixture y; fixture(&y);
    file = open(y.client, O_CREAT | O_EXCL | O_WRONLY, 0600); CHECK(file >= 0); close(file);
    CHECK(!opens(&y));
    stopFake(&y);

    /* Group-writable ancestor above a private root. */
    char shared[PATH_MAX]; snprintf(shared, sizeof(shared), "%s/g", base);
    CHECK(mkdir(shared, 0700) == 0 && chmod(shared, 0770) == 0);
    char root[PATH_MAX]; join(root, shared, "r");
    struct Fixture z; fixtureAt(&z, root, 1);
    CHECK(!opens(&z));
    CHECK(chmod(shared, 0700) == 0); CHECK(opens(&z));
    stopFake(&z);

    /* sun_path: a root BSServiceRootValid accepts, whose worst-case client
     * socket path would overflow sockaddr_un, is refused before binding. */
    size_t baseLength = strlen(base);
    CHECK(baseLength + 2 < 64);
    char longRoot[PATH_MAX]; memcpy(longRoot, base, baseLength); longRoot[baseLength] = '/';
    memset(longRoot + baseLength + 1, 'L', 64 - baseLength - 1); longRoot[64] = 0;
    struct Fixture w; fixtureAt(&w, longRoot, 1);
    CHECK(!opens(&w));
    CHECK(w.fake.count == 0);
    stopFake(&w);
}

/* ------------------------------------------------------------------ */
/* Injected transport boundary                                          */

#ifdef BS_SUPPLICANT_CONTROL_TESTING
#include "wpa_ctrl.h"
static struct {
    int requestResult, attachResult, detachResult, receiveResult, receiveErrno, pendingForce, descriptorValue;
    size_t replyLength;
    unsigned requests, opens, closes, attaches, detaches, receives;
    char lastCommand[64];
} inj;
static struct wpa_ctrl *injOpen(const char *a, const char *b) { ++inj.opens; return wpa_ctrl_open2(a, b); }
static void injClose(struct wpa_ctrl *c) { ++inj.closes; wpa_ctrl_close(c); }
static int injRequest(struct wpa_ctrl *c, const char *cmd, size_t n, char *reply, size_t *len,
                      void (*cb)(char *, size_t)) {
    (void)c; (void)cb; ++inj.requests;
    snprintf(inj.lastCommand, sizeof(inj.lastCommand), "%.*s", (int)n, cmd);
    if (inj.requestResult) return inj.requestResult;
    memset(reply, 'a', inj.replyLength <= *len ? inj.replyLength : *len);
    if (inj.replyLength == 3) memcpy(reply, "OK\n", 3);
    *len = inj.replyLength;
    return 0;
}
static int injAttach(struct wpa_ctrl *c) { (void)c; ++inj.attaches; return inj.attachResult; }
static int injDetach(struct wpa_ctrl *c) { (void)c; ++inj.detaches; return inj.detachResult; }
static int injReceive(struct wpa_ctrl *c, char *reply, size_t *len) {
    (void)c; (void)reply; (void)len; ++inj.receives; errno = inj.receiveErrno; return inj.receiveResult;
}
static int injPending(struct wpa_ctrl *c) { return inj.pendingForce > 0 ? (--inj.pendingForce, 1) : wpa_ctrl_pending(c); }
static int injDescriptor(struct wpa_ctrl *c) { return inj.descriptorValue >= 0 ? inj.descriptorValue : wpa_ctrl_get_fd(c); }

static void injectedTests(void) {
    struct BSControlTransport t = {injOpen, injClose, injRequest, injAttach, injDetach, injReceive, injPending,
                                   injDescriptor};
    memset(&inj, 0, sizeof(inj)); inj.descriptorValue = -1;
    BSSupplicantControlSetTransportForTesting(&t);
    struct Fixture x; fixture(&x);
    struct BSSupplicantControl *c = NULL;
    CHECK(BSSupplicantControlOpen(x.root, "en0", &c) == 0 && inj.opens == 1);

    /* send/recv failure (-1): mutation outcome unknown, query unavailable. */
    inj.requestResult = -1;
    CHECK(BSSupplicantControlMutate(c, BS_WPA_SELECT_NETWORK, 2) == BS_WPA_OUTCOME_UNKNOWN);
    CHECK(inj.requests == 1 && inj.closes == 1 && !strcmp(inj.lastCommand, "SELECT_NETWORK 2"));
    struct BSControlStatus s;
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_UNAVAILABLE && inj.opens == 2 && inj.closes == 2);
    /* timeout (-2): outcome unknown for both kinds; one request each. */
    inj.requestResult = -2;
    CHECK(BSSupplicantControlMutate(c, BS_WPA_DISCONNECT, 0) == BS_WPA_OUTCOME_UNKNOWN);
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_OUTCOME_UNKNOWN);
    CHECK(inj.requests == 4 && inj.opens == 4 && inj.closes == 4);
    /* Oversized length report. */
    inj.requestResult = 0; inj.replyLength = BS_CONTROL_RESPONSE_MAX + 1;
    CHECK(BSSupplicantControlStatus(c, &s) == BS_WPA_MALFORMED && inj.closes == 5);
    inj.replyLength = 3;
    CHECK(BSSupplicantControlMutate(c, BS_WPA_RECONFIGURE, 0) == BS_WPA_ACCEPTED && inj.closes == 5);
    /* A pending datagram forces a new connection before sending. */
    unsigned opened = inj.opens;
    inj.pendingForce = 1;
    CHECK(BSSupplicantControlMutate(c, BS_WPA_RECONFIGURE, 0) == BS_WPA_ACCEPTED);
    CHECK(inj.opens == opened + 1 && inj.closes == 6);
    /* Monitor boundary. */
    inj.attachResult = -2;
    CHECK(BSSupplicantControlAttach(c) == BS_WPA_OUTCOME_UNKNOWN && BSSupplicantControlMonitorDescriptor(c) == -1);
    inj.attachResult = -1;
    CHECK(BSSupplicantControlAttach(c) == BS_WPA_UNAVAILABLE && BSSupplicantControlMonitorDescriptor(c) == -1);
    CHECK(inj.closes == 8);
    inj.attachResult = 0;
    CHECK(BSSupplicantControlAttach(c) == BS_WPA_ACCEPTED);
    inj.pendingForce = 1; inj.receiveResult = -1; inj.receiveErrno = ECONNREFUSED;
    struct BSControlEvent e;
    CHECK(BSSupplicantControlReceiveEvent(c, &e) == BS_WPA_UNAVAILABLE && BSSupplicantControlMonitorDescriptor(c) == -1);
    CHECK(BSSupplicantControlAttach(c) == BS_WPA_ACCEPTED);
    inj.pendingForce = 1; inj.receiveErrno = EAGAIN;
    CHECK(BSSupplicantControlReceiveEvent(c, &e) == BS_WPA_NO_EVENT && BSSupplicantControlMonitorDescriptor(c) >= 0);
    inj.detachResult = -1;
    CHECK(BSSupplicantControlDetach(c) == BS_WPA_UNAVAILABLE && BSSupplicantControlMonitorDescriptor(c) == -1);
    BSSupplicantControlClose(c);
    CHECK(fakeCount(&x.fake) == 0); /* injected requests never reached the server */

    /* Descriptor too large for upstream select(): refused, socket closed. */
    unsigned closes = inj.closes;
    inj.descriptorValue = FD_SETSIZE;
    c = (struct BSSupplicantControl *)0x1;
    CHECK(BSSupplicantControlOpen(x.root, "en0", &c) < 0 && !c && inj.closes == closes + 1);
    inj.descriptorValue = -1;
    BSSupplicantControlSetTransportForTesting(NULL);
    CHECK(opens(&x));
    CHECK(clientSocketsIn(x.client) == 0);
    stopFake(&x);
}
#endif

int main(void) {
    base = getenv("BS_CONTROL_FIXTURE_BASE");
    CHECK(base && base[0] == '/' && strlen(base) < 48);
    struct stat st;
    CHECK(!lstat(base, &st) && S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 0700 && st.st_uid == geteuid());
    datagramLimitProbe();
    parserTests();
    printf("parsers: %u checks\n", checks);
    happyPath();
    boundsAndMalformed();
    mutationSpace();
    staleDatagram();
    monitorTests();
    pathTests();
#ifdef BS_SUPPLICANT_CONTROL_TESTING
    injectedTests();
#endif
    if (!getenv("BS_CONTROL_SKIP_TIMEOUT")) timeoutAndLateReply();
    else puts("timeout: skipped by BS_CONTROL_SKIP_TIMEOUT");
    printf("SupplicantControlTests: PASS (%u checks)\n", checks);
    return 0;
}
