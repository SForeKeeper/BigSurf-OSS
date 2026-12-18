/* SPDX-License-Identifier: BSD-3-Clause */
#include "SupplicantControl.h"
#include "MlScanInfo.h"
#include "SecretStore.h"
#include "ServiceConfig.h"
#include "wpa_ctrl.h"
#include <sys/acl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

_Static_assert(BS_CONTROL_NETWORKS_MAX == BS_SERVICE_NETWORKS, "network bound mirrors profiles");
_Static_assert(BS_CONTROL_ID_MAX == (unsigned)INT_MAX, "upstream IDs are int");

#define SUN_PATH_CAPACITY sizeof(((struct sockaddr_un *)0)->sun_path)
/* Worst-case suffix wpa_ctrl_open2 appends: "/wpa_ctrl_%d-%d" with int values. */
#define CLIENT_SUFFIX_WORST "/wpa_ctrl_-2147483648--2147483648"
/* Longest LIST_NETWORKS entry upstream can emit: "%d\t" (10+1), printf_encode
 * SSID (32*4) "\t", MAC or "any" (17) "\t", all four flags (50), "\n". */
#define LIST_ENTRY_MAX (10U + 1U + 128U + 1U + 17U + 1U + 50U + 1U)

struct BSSupplicantControl {
    struct wpa_ctrl *command;
    struct wpa_ctrl *monitor;
    char remote[SUN_PATH_CAPACITY];
    char clientDir[SUN_PATH_CAPACITY];
    char controlDir[SUN_PATH_CAPACITY];
};

/* ------------------------------------------------------------------ */
/* Transport boundary                                                   */

static int upstreamDescriptor(struct wpa_ctrl *ctrl) { return wpa_ctrl_get_fd(ctrl); }
struct Transport {
    struct wpa_ctrl *(*open2)(const char *, const char *);
    void (*close)(struct wpa_ctrl *);
    int (*request)(struct wpa_ctrl *, const char *, size_t, char *, size_t *,
                   void (*)(char *, size_t));
    int (*attach)(struct wpa_ctrl *);
    int (*detach)(struct wpa_ctrl *);
    int (*receive)(struct wpa_ctrl *, char *, size_t *);
    int (*pending)(struct wpa_ctrl *);
    int (*descriptor)(struct wpa_ctrl *);
};
#define UPSTREAM_TRANSPORT {wpa_ctrl_open2, wpa_ctrl_close, wpa_ctrl_request, wpa_ctrl_attach, \
                            wpa_ctrl_detach, wpa_ctrl_recv, wpa_ctrl_pending, upstreamDescriptor}
#ifdef BS_SUPPLICANT_CONTROL_TESTING
static struct Transport T = UPSTREAM_TRANSPORT;
void BSSupplicantControlSetTransportForTesting(const struct BSControlTransport *t) {
    static const struct Transport defaults = UPSTREAM_TRANSPORT;
    if (!t) { T = defaults; return; }
    T.open2 = t->open2; T.close = t->close; T.request = t->request; T.attach = t->attach;
    T.detach = t->detach; T.receive = t->receive; T.pending = t->pending;
    T.descriptor = t->descriptor;
}
#else
static const struct Transport T = UPSTREAM_TRANSPORT;
#endif

/* wpa_ctrl_open2 increments an unsynchronized static counter. */
static pthread_mutex_t openLock = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------------------------------------------------ */
/* Private path policy                                                  */

static int buildPath(char *out, size_t cap, const char *base, const char *suffix) {
    int n = snprintf(out, cap, "%s/%s", base, suffix);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}
static int noAclGrant(const char *path) {
    acl_t acl = acl_get_link_np(path, ACL_TYPE_EXTENDED);
    if (!acl) return errno == ENOENT;
    acl_entry_t entry; int next = ACL_FIRST_ENTRY, ok = 1, status;
    while ((status = acl_get_entry(acl, next, &entry)) == 0) {
        acl_tag_t tag;
        if (acl_get_tag_type(entry, &tag) || tag == ACL_EXTENDED_ALLOW) { ok = 0; break; }
        next = ACL_NEXT_ENTRY;
    }
    if (status < 0 && errno != EINVAL) ok = 0;
    acl_free(acl);
    return ok;
}
/* The control socket must be the euid's single-link socket with owner rw,
 * no other-access and no setuid/setgid/sticky bits. Upstream chmods it 0770;
 * the verified owner-private parent directory is the access boundary. */
static int controlSocketValid(const char *path, struct stat *out) {
    struct stat s;
    if (lstat(path, &s) || !S_ISSOCK(s.st_mode) || s.st_uid != geteuid() || s.st_nlink != 1)
        return 0;
    mode_t mode = s.st_mode & 07777;
    if ((mode & 07007) || (mode & 0600) != 0600 || !noAclGrant(path)) return 0;
    if (out) *out = s;
    return 1;
}
static int privateDirectory(const char *path) {
    int fd = BSSecretOpen(path);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}
/* Validates both directories and the socket, opens one upstream connection,
 * and checks that the socket inode did not change across connect. */
static struct wpa_ctrl *openConnection(const struct BSSupplicantControl *c) {
    struct stat before, after;
    if (!privateDirectory(c->clientDir) || !privateDirectory(c->controlDir) ||
        !controlSocketValid(c->remote, &before)) return NULL;
    pthread_mutex_lock(&openLock);
    struct wpa_ctrl *ctrl = T.open2(c->remote, c->clientDir);
    pthread_mutex_unlock(&openLock);
    if (!ctrl) return NULL;
    int fd = T.descriptor(ctrl), one = 1, receive = BS_CONTROL_SOCKET_RECEIVE_BUFFER;
    /* Darwin's default datagram receive space (net.local.dgram.recvspace,
     * 4096) cannot hold a full-size reply plus its address. */
    if (fd < 0 || fd >= FD_SETSIZE || fcntl(fd, F_SETFD, FD_CLOEXEC) ||
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) ||
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive, sizeof(receive)) ||
        !controlSocketValid(c->remote, &after) || before.st_dev != after.st_dev ||
        before.st_ino != after.st_ino) {
        T.close(ctrl);
        return NULL;
    }
    return ctrl;
}

int BSSupplicantControlOpen(const char *root, const char *interfaceName,
                            struct BSSupplicantControl **output) {
    if (output) *output = NULL;
    if (!output || !BSServiceRootValid(root) || !BSServiceInterfaceValid(interfaceName))
        return -1;
    char runtime[PATH_MAX], worst[PATH_MAX];
    struct BSSupplicantControl *c = calloc(1, sizeof(*c));
    if (!c) return -1;
    if (buildPath(runtime, sizeof(runtime), root, "runtime") ||
        buildPath(c->controlDir, sizeof(c->controlDir), runtime, "control") ||
        buildPath(c->clientDir, sizeof(c->clientDir), runtime, "client") ||
        buildPath(c->remote, sizeof(c->remote), c->controlDir, interfaceName) ||
        snprintf(worst, sizeof(worst), "%s" CLIENT_SUFFIX_WORST, c->clientDir) < 0 ||
        strlen(worst) >= SUN_PATH_CAPACITY) goto failed;
    int state = BSSecretOpen(runtime);
    if (state < 0) goto failed;
    int made = mkdirat(state, "client", 0700);
    int error = errno;
    close(state);
    if (made && error != EEXIST) goto failed;
    c->command = openConnection(c);
    if (!c->command) goto failed;
    *output = c;
    return 0;
failed:
    free(c);
    return -1;
}

void BSSupplicantControlClose(struct BSSupplicantControl *c) {
    if (!c) return;
    if (c->monitor) T.close(c->monitor);
    if (c->command) T.close(c->command);
    free(c);
}

static void discardCommand(struct BSSupplicantControl *c) {
    if (c->command) T.close(c->command);
    c->command = NULL;
}
static void discardMonitor(struct BSSupplicantControl *c) {
    if (c->monitor) T.close(c->monitor);
    c->monitor = NULL;
}

/* ------------------------------------------------------------------ */
/* Strict parsing helpers                                               */

static int hexValue(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    return -1;
}
/* Unsigned decimal, no sign, no leading zero, value <= max. */
static int parseUnsigned(const char *s, size_t n, uint32_t max, uint32_t *out) {
    if (!n || n > 10 || (n > 1 && s[0] == '0')) return -1;
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    if (v > max) return -1;
    *out = (uint32_t)v;
    return 0;
}
static int parseSigned(const char *s, size_t n, int32_t *out) {
    uint32_t magnitude;
    if (n && s[0] == '-') {
        if (n == 2 && s[1] == '0') return -1;
        if (parseUnsigned(s + 1, n - 1, (uint32_t)INT32_MAX + 1U, &magnitude)) return -1;
        *out = magnitude == (uint32_t)INT32_MAX + 1U ? INT32_MIN : -(int32_t)magnitude;
        return 0;
    }
    if (parseUnsigned(s, n, INT32_MAX, &magnitude)) return -1;
    *out = (int32_t)magnitude;
    return 0;
}
/* MACSTR is "%02x:%02x:...". */
static int parseMac(const char *s, size_t n, uint8_t mac[6]) {
    if (n != 17) return -1;
    for (unsigned i = 0; i < 6; ++i) {
        int hi = hexValue(s[i * 3]), lo = hexValue(s[i * 3 + 1]);
        if (hi < 0 || lo < 0 || (i < 5 && s[i * 3 + 2] != ':')) return -1;
        mac[i] = (uint8_t)(hi << 4 | lo);
    }
    return 0;
}
static int identifierText(const char *s, size_t n) {
    if (!n || n > BS_CONTROL_ID_STRING_MAX) return 0;
    for (size_t i = 0; i < n; ++i)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
              (s[i] >= '0' && s[i] <= '9') || s[i] == '-' || s[i] == '_')) return 0;
    return 1;
}

int BSControlDecodeSsid(const char *s, size_t n, uint8_t ssid[BS_CONTROL_SSID_MAX],
                        size_t *length) {
    if (!ssid || !length) return -1;
    memset(ssid, 0, BS_CONTROL_SSID_MAX);
    *length = 0;
    if (!s) return -1;
    size_t used = 0;
    for (size_t i = 0; i < n;) {
        unsigned char ch = (unsigned char)s[i++], value;
        if (ch == '\\') {
            if (i >= n) goto bad;
            switch (s[i++]) {
            case '\\': value = '\\'; break;
            case '"': value = '"'; break;
            case 'e': value = 033; break;
            case 'n': value = '\n'; break;
            case 'r': value = '\r'; break;
            case 't': value = '\t'; break;
            case 'x': {
                if (i + 2 > n) goto bad;
                int hi = hexValue(s[i]), lo = hexValue(s[i + 1]);
                if (hi < 0 || lo < 0) goto bad;
                i += 2;
                value = (unsigned char)(hi << 4 | lo);
                /* printf_encode uses \x only for bytes without a short form. */
                if ((value >= 32 && value <= 126) || value == 033 || value == '\n' ||
                    value == '\r' || value == '\t') goto bad;
                break;
            }
            default: goto bad;
            }
        } else if (ch < 32 || ch > 126 || ch == '"') {
            goto bad;
        } else {
            value = ch;
        }
        if (used == BS_CONTROL_SSID_MAX) goto bad;
        ssid[used++] = value;
    }
    *length = used;
    return 0;
bad:
    memset(ssid, 0, BS_CONTROL_SSID_MAX);
    return -1;
}

/* Every reply line is '\n'-terminated, NUL-free and free of C0 controls other
 * than TAB, and of DEL. Bytes >= 0x80 are tolerated only in fields this module
 * does not interpret. */
static int replyLinesValid(const char *r, size_t n) {
    if (!n || r[n - 1] != '\n') return 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned char ch = (unsigned char)r[i];
        if ((ch < 0x20 && ch != '\t' && ch != '\n') || ch == 0x7f) return 0;
    }
    return 1;
}
struct Line { const char *key, *value; size_t keyLength, valueLength; };
/* Returns 1 with the next line, 0 at end. A line without '=' has key NULL. */
static int nextLine(const char *r, size_t n, size_t *position, struct Line *line) {
    if (*position >= n) return 0;
    const char *start = r + *position, *end = memchr(start, '\n', n - *position);
    size_t size = (size_t)(end - start);
    *position += size + 1;
    const char *eq = memchr(start, '=', size);
    if (!eq) { line->key = NULL; line->keyLength = 0; line->value = start; line->valueLength = size; }
    else {
        line->key = start; line->keyLength = (size_t)(eq - start);
        line->value = eq + 1; line->valueLength = size - line->keyLength - 1;
    }
    return 1;
}
static int keyIs(const struct Line *l, const char *key) {
    size_t n = strlen(key);
    return l->key && l->keyLength == n && !memcmp(l->key, key, n);
}

static const char *const stateNames[] = {
    "DISCONNECTED", "INTERFACE_DISABLED", "INACTIVE", "SCANNING", "AUTHENTICATING",
    "ASSOCIATING", "ASSOCIATED", "4WAY_HANDSHAKE", "GROUP_HANDSHAKE", "COMPLETED"};

int BSControlParseStatus(const char *r, size_t n, struct BSControlStatus *s) {
    if (!s) return -1;
    memset(s, 0, sizeof(*s));
    if (!r || !replyLinesValid(r, n)) return -1;
    size_t position = 0;
    struct Line l;
    int haveState = 0;
    while (nextLine(r, n, &position, &l)) {
        if (haveState && (keyIs(&l, "bssid") || keyIs(&l, "freq") || keyIs(&l, "ssid") ||
                          keyIs(&l, "id") || keyIs(&l, "id_str"))) goto bad;
        if (keyIs(&l, "wpa_state")) {
            if (haveState) goto bad;
            unsigned i;
            for (i = 0; i < sizeof(stateNames) / sizeof(stateNames[0]); ++i)
                if (strlen(stateNames[i]) == l.valueLength &&
                    !memcmp(stateNames[i], l.value, l.valueLength)) break;
            if (i == sizeof(stateNames) / sizeof(stateNames[0])) goto bad;
            s->state = (enum BSControlState)i;
            haveState = 1;
        } else if (keyIs(&l, "bssid")) {
            if (s->hasBssid || parseMac(l.value, l.valueLength, s->bssid)) goto bad;
            s->hasBssid = 1;
        } else if (keyIs(&l, "freq")) {
            if (s->hasFrequency || parseUnsigned(l.value, l.valueLength, 1000000U, &s->frequency))
                goto bad;
            s->hasFrequency = 1;
        } else if (keyIs(&l, "ssid")) {
            if (s->hasSsid || BSControlDecodeSsid(l.value, l.valueLength, s->ssid, &s->ssidLength))
                goto bad;
            s->hasSsid = 1;
        } else if (keyIs(&l, "id")) {
            if (s->hasNetworkId ||
                parseUnsigned(l.value, l.valueLength, BS_CONTROL_ID_MAX, &s->networkId)) goto bad;
            s->hasNetworkId = 1;
        } else if (keyIs(&l, "id_str")) {
            if (s->hasIdString || !identifierText(l.value, l.valueLength)) goto bad;
            memcpy(s->idString, l.value, l.valueLength);
            s->hasIdString = 1;
        }
    }
    /* Upstream emits these fields before wpa_state; truncation drops wpa_state. */
    int associated = s->state >= BS_CONTROL_STATE_ASSOCIATED;
    if (!haveState ||
        s->hasBssid != (unsigned)associated || s->hasFrequency != (unsigned)associated ||
        s->hasSsid != s->hasNetworkId || (s->hasSsid && !associated) ||
        (s->hasIdString && !s->hasNetworkId)) goto bad;
    return 0;
bad:
    memset(s, 0, sizeof(*s));
    return -1;
}

static const char listHeader[] = "network id / ssid / bssid / flags\n";
static const struct { const char *text; unsigned bit; } networkFlags[] = {
    {"[CURRENT]", BS_CONTROL_NETWORK_CURRENT}, {"[DISABLED]", BS_CONTROL_NETWORK_DISABLED},
    {"[TEMP-DISABLED]", BS_CONTROL_NETWORK_TEMP_DISABLED},
    {"[P2P-PERSISTENT]", BS_CONTROL_NETWORK_P2P_PERSISTENT}};

int BSControlParseNetworkList(const char *r, size_t n, struct BSControlNetworkList *list) {
    if (!list) return -1;
    memset(list, 0, sizeof(*list));
    size_t headerLength = sizeof(listHeader) - 1;
    /* Upstream silently drops entries that no longer fit its 4096-byte reply;
     * a reply this close to the limit may be incomplete. */
    if (!r || n + LIST_ENTRY_MAX >= BS_CONTROL_RESPONSE_MAX || !replyLinesValid(r, n) ||
        n < headerLength || memcmp(r, listHeader, headerLength)) goto bad;
    size_t position = headerLength;
    while (position < n) {
        const char *line = r + position, *end = memchr(line, '\n', n - position);
        size_t size = (size_t)(end - line);
        position += size + 1;
        const char *field[4]; size_t length[4]; size_t start = 0; unsigned count = 0;
        for (size_t i = 0; i <= size; ++i) {
            if (i == size || line[i] == '\t') {
                if (count == 4) goto bad;
                field[count] = line + start; length[count] = i - start; ++count;
                start = i + 1;
            }
        }
        if (count != 4 || list->count == BS_CONTROL_NETWORKS_MAX) goto bad;
        struct BSControlNetwork *e = &list->entries[list->count];
        if (parseUnsigned(field[0], length[0], BS_CONTROL_ID_MAX, &e->id) ||
            BSControlDecodeSsid(field[1], length[1], e->ssid, &e->ssidLength)) goto bad;
        if (length[2] == 3 && !memcmp(field[2], "any", 3)) e->anyBssid = 1;
        else if (parseMac(field[2], length[2], e->bssid)) goto bad;
        const char *f = field[3]; size_t left = length[3];
        for (unsigned i = 0; i < sizeof(networkFlags) / sizeof(networkFlags[0]); ++i) {
            size_t k = strlen(networkFlags[i].text);
            if (left >= k && !memcmp(f, networkFlags[i].text, k)) {
                e->flags |= networkFlags[i].bit; f += k; left -= k;
            }
        }
        if (left) goto bad;
        for (unsigned i = 0; i < list->count; ++i) if (list->entries[i].id == e->id) goto bad;
        ++list->count;
    }
    return 0;
bad:
    memset(list, 0, sizeof(*list));
    return -1;
}

/* wpa_config_write_string: printable values are quoted, others hex. Profile
 * IDs are printable identifiers, so only the quoted form is accepted. */
int BSControlParseIdString(const char *r, size_t n, char out[BS_CONTROL_ID_STRING_MAX + 1]) {
    if (!out) return -1;
    memset(out, 0, BS_CONTROL_ID_STRING_MAX + 1);
    if (!r || n < 3 || r[0] != '"' || r[n - 1] != '"' || !identifierText(r + 1, n - 2)) return -1;
    memcpy(out, r + 1, n - 2);
    return 0;
}

// hostap BSS "ie" contains the complete effective IE set for this BSSID.
// Keep the broker reply compact; the full capability bytes remain in BSS.
static void readMlScanIes(const struct Line *line,struct BSControlBss *b) {
    uint8_t ies[4096]; // Maximum scan event frame, before removing its header.
    size_t length=line->valueLength/2;
    if(line->valueLength%2 || length>sizeof(ies))return;
    for(size_t i=0;i<length;++i) {
        int hi=hexValue(line->value[2*i]),lo=hexValue(line->value[2*i+1]);
        if(hi<0 || lo<0)return;
        ies[i]=(uint8_t)(hi*16+lo);
    }
    struct BSMlScanInfo info;
    if(!BSMlBssInfo(ies,length,&info))return;
    unsigned eht=0,rsn=0;
    for(size_t pos=0;pos<length;) {
        if(length-pos<2 || ies[pos+1]>length-pos-2)return;
        eht|=ies[pos]==255 && ies[pos+1]>=12 && ies[pos+2]==108;
        rsn|=ies[pos]==48 && ies[pos+1]>=2;
        pos+=2+ies[pos+1];
    }
    memcpy(b->mld,info.address,6);b->linkId=info.linkId;b->eml=info.eml;
    b->hasMl=1;b->hasEml=info.hasEml;b->hasEht=eht;b->hasRsn=rsn;
}
int BSControlParseBss(const char *r, size_t n, struct BSControlBss *b) {
    if (!b) return -1;
    memset(b, 0, sizeof(*b));
    if (!r || !replyLinesValid(r, n)) return -1;
    size_t position = 0;
    struct Line l;
    int first = 1, haveBssid = 0, haveFlags = 0;
    while (nextLine(r, n, &position, &l)) {
        if (first) {
            if (!keyIs(&l, "id") || parseUnsigned(l.value, l.valueLength, BS_CONTROL_ID_MAX, &b->id))
                goto bad;
            first = 0;
        } else if (keyIs(&l, "id")) {
            goto bad;
        } else if (keyIs(&l, "bssid")) {
            if (haveBssid || parseMac(l.value, l.valueLength, b->bssid)) goto bad;
            haveBssid = 1;
        } else if (keyIs(&l, "freq")) {
            if (b->hasFrequency || parseUnsigned(l.value, l.valueLength, 1000000U, &b->frequency))
                goto bad;
            b->hasFrequency = 1;
        } else if (keyIs(&l, "level")) {
            if (b->hasLevel || parseSigned(l.value, l.valueLength, &b->level)) goto bad;
            b->hasLevel = 1;
        } else if (keyIs(&l, "ssid")) {
            if (b->hasSsid || BSControlDecodeSsid(l.value, l.valueLength, b->ssid, &b->ssidLength))
                goto bad;
            b->hasSsid = 1;
        } else if (keyIs(&l, "ie")) {
            readMlScanIes(&l,b);
        } else if (keyIs(&l, "flags")) {
            if (haveFlags || l.valueLength > BS_CONTROL_BSS_FLAGS_MAX) goto bad;
            for (size_t i = 0; i < l.valueLength; ++i)
                if ((unsigned char)l.value[i] < 32 || (unsigned char)l.value[i] > 126) goto bad;
            memcpy(b->flags, l.value, l.valueLength);
            haveFlags = 1;
        }
    }
    if (!haveBssid) goto bad;
    return 0;
bad:
    memset(b, 0, sizeof(*b));
    return -1;
}

static const struct { const char *prefix; enum BSControlEventKind kind; } eventKinds[] = {
    {WPA_EVENT_CONNECTED, BS_CONTROL_EVENT_CONNECTED},
    {WPA_EVENT_DISCONNECTED, BS_CONTROL_EVENT_DISCONNECTED},
    {WPA_EVENT_SCAN_STARTED, BS_CONTROL_EVENT_SCAN_STARTED},
    {WPA_EVENT_SCAN_RESULTS, BS_CONTROL_EVENT_SCAN_RESULTS},
    {WPA_EVENT_SCAN_FAILED, BS_CONTROL_EVENT_SCAN_FAILED},
    {WPA_EVENT_ASSOC_REJECT, BS_CONTROL_EVENT_ASSOC_REJECT},
    {WPA_EVENT_AUTH_REJECT, BS_CONTROL_EVENT_AUTH_REJECT},
    {WPA_EVENT_TEMP_DISABLED, BS_CONTROL_EVENT_SSID_TEMP_DISABLED},
    {WPA_EVENT_NETWORK_NOT_FOUND, BS_CONTROL_EVENT_NETWORK_NOT_FOUND},
    {WPA_EVENT_TERMINATING, BS_CONTROL_EVENT_TERMINATING},
    {WPA_EVENT_EAP_FAILURE, BS_CONTROL_EVENT_EAP_FAILURE},
    {WPA_EVENT_EAP_TLS_CERT_ERROR, BS_CONTROL_EVENT_EAP_CERT_ERROR}};

int BSControlParseEvent(const char *d, size_t n, struct BSControlEvent *e) {
    if (!e) return -1;
    memset(e, 0, sizeof(*e));
    if (!d || n < 4 || n > BS_CONTROL_EVENT_MAX || d[0] != '<' || d[1] < '0' || d[1] > '9' ||
        d[2] != '>') return -1;
    for (size_t i = 3; i < n; ++i) {
        unsigned char ch = (unsigned char)d[i];
        if ((ch < 0x20 && ch != '\t') || ch == 0x7f) return -1;
    }
    e->priority = (unsigned)(d[1] - '0');
    e->length = n - 3;
    memcpy(e->text, d + 3, e->length);
    for (unsigned i = 0; i < sizeof(eventKinds) / sizeof(eventKinds[0]); ++i) {
        size_t k = strlen(eventKinds[i].prefix); /* includes the trailing space */
        if ((e->length >= k && !memcmp(e->text, eventKinds[i].prefix, k)) ||
            (e->length == k - 1 && !memcmp(e->text, eventKinds[i].prefix, k - 1))) {
            e->kind = eventKinds[i].kind;
            break;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Command exchange                                                     */

static int isRejection(const char *r, size_t n) {
    return (n == 5 && !memcmp(r, "FAIL\n", 5)) || (n == 10 && !memcmp(r, "FAIL-BUSY\n", 10)) ||
           (n == 16 && !memcmp(r, "UNKNOWN COMMAND\n", 16));
}

struct Reply { size_t length; char bytes[BS_CONTROL_BSS_RESPONSE_MAX + 1]; };

/* Sends one fixed command and receives one bounded reply. On ACCEPTED the
 * reply is in *reply and may be empty at the end of BSS iteration. */
static enum BSControlOutcome exchange(struct BSSupplicantControl *c, const char *command,
                                      int mutation, struct Reply *reply) {
    reply->length = 0;
    if (!c->command) c->command = openConnection(c);
    if (c->command && T.pending(c->command)) {
        /* A stray datagram must never be read as this command's reply. */
        discardCommand(c);
        c->command = openConnection(c);
    }
    if (!c->command) return BS_WPA_UNAVAILABLE;
    const size_t limit = !strncmp(command,"BSS ",4) ? BS_CONTROL_BSS_RESPONSE_MAX : BS_CONTROL_RESPONSE_MAX;
    size_t length = limit+1;
    int rc = T.request(c->command, command, strlen(command), reply->bytes, &length, NULL);
    if (rc == -2) { discardCommand(c); return BS_WPA_OUTCOME_UNKNOWN; }
    if (rc != 0) {
        discardCommand(c);
        return mutation ? BS_WPA_OUTCOME_UNKNOWN : BS_WPA_UNAVAILABLE;
    }
    if (length > limit) {
        discardCommand(c);
        memset(reply, 0, sizeof(*reply));
        return mutation ? BS_WPA_OUTCOME_UNKNOWN : BS_WPA_MALFORMED;
    }
    reply->length = length;
    return BS_WPA_ACCEPTED;
}
static void wipe(struct Reply *reply) { memset(reply, 0, sizeof(*reply)); }

enum BSControlOutcome BSSupplicantControlMutate(struct BSSupplicantControl *c,
                                                enum BSControlMutation op, uint32_t id) {
    char command[48];
    int n;
    switch (op) {
    case BS_WPA_SELECT_NETWORK:
        if (id > BS_CONTROL_ID_MAX) return BS_WPA_INVALID;
        n = snprintf(command, sizeof(command), "SELECT_NETWORK %u", (unsigned)id);
        break;
    case BS_WPA_ENABLE_NETWORK_ALL: n = snprintf(command, sizeof(command), "ENABLE_NETWORK all"); break;
    case BS_WPA_DISCONNECT: n = snprintf(command, sizeof(command), "DISCONNECT"); break;
    case BS_WPA_RECONFIGURE: n = snprintf(command, sizeof(command), "RECONFIGURE"); break;
    case BS_WPA_SCAN_ONLY: n = snprintf(command, sizeof(command), "SCAN TYPE=ONLY"); break;
    /* The only SET forms: fixed literals, never a caller-chosen key/value. */
    case BS_WPA_RADIO_DISABLE: n = snprintf(command, sizeof(command), "SET radio_disabled 1"); break;
    case BS_WPA_RADIO_ENABLE: n = snprintf(command, sizeof(command), "SET radio_disabled 0"); break;
    default: return BS_WPA_INVALID;
    }
    if (op != BS_WPA_SELECT_NETWORK && id) return BS_WPA_INVALID;
    if (n <= 0 || (size_t)n >= sizeof(command)) return BS_WPA_INVALID;
    if (!c) return BS_WPA_UNAVAILABLE;
    struct Reply reply;
    enum BSControlOutcome outcome = exchange(c, command, 1, &reply);
    if (outcome == BS_WPA_ACCEPTED) {
        if (reply.length == 3 && !memcmp(reply.bytes, "OK\n", 3)) outcome = BS_WPA_ACCEPTED;
        else if (isRejection(reply.bytes, reply.length)) outcome = BS_WPA_REJECTED;
        else { discardCommand(c); outcome = BS_WPA_OUTCOME_UNKNOWN; }
    }
    wipe(&reply);
    return outcome;
}

/* Query: REJECTED for rejection replies, END for empty replies when allowed,
 * otherwise the parser decides between ACCEPTED and MALFORMED. */
static enum BSControlOutcome query(struct BSSupplicantControl *c, const char *command,
                                   int allowEmpty, struct Reply *reply) {
    if (!c) return BS_WPA_UNAVAILABLE;
    enum BSControlOutcome outcome = exchange(c, command, 0, reply);
    if (outcome != BS_WPA_ACCEPTED) return outcome;
    if (isRejection(reply->bytes, reply->length)) return BS_WPA_REJECTED;
    if (!reply->length) {
        if (allowEmpty) return BS_WPA_END;
        discardCommand(c);
        return BS_WPA_MALFORMED;
    }
    return BS_WPA_ACCEPTED;
}
static enum BSControlOutcome parsed(struct BSSupplicantControl *c, int failed) {
    if (!failed) return BS_WPA_ACCEPTED;
    discardCommand(c);
    return BS_WPA_MALFORMED;
}

enum BSControlOutcome BSSupplicantControlStatus(struct BSSupplicantControl *c,
                                                struct BSControlStatus *status) {
    if (!status) return BS_WPA_INVALID;
    memset(status, 0, sizeof(*status));
    struct Reply reply;
    enum BSControlOutcome outcome = query(c, "STATUS", 0, &reply);
    if (outcome == BS_WPA_ACCEPTED)
        outcome = parsed(c, BSControlParseStatus(reply.bytes, reply.length, status));
    wipe(&reply);
    return outcome;
}

enum BSControlOutcome BSSupplicantControlListNetworks(struct BSSupplicantControl *c,
                                                      struct BSControlNetworkList *list) {
    if (!list) return BS_WPA_INVALID;
    memset(list, 0, sizeof(*list));
    struct Reply reply;
    enum BSControlOutcome outcome = query(c, "LIST_NETWORKS", 0, &reply);
    if (outcome == BS_WPA_ACCEPTED)
        outcome = parsed(c, BSControlParseNetworkList(reply.bytes, reply.length, list));
    wipe(&reply);
    return outcome;
}

enum BSControlOutcome BSSupplicantControlNetworkIdString(struct BSSupplicantControl *c,
    uint32_t id, char out[BS_CONTROL_ID_STRING_MAX + 1]) {
    if (!out) return BS_WPA_INVALID;
    memset(out, 0, BS_CONTROL_ID_STRING_MAX + 1);
    if (id > BS_CONTROL_ID_MAX) return BS_WPA_INVALID;
    char command[48];
    snprintf(command, sizeof(command), "GET_NETWORK %u id_str", (unsigned)id);
    struct Reply reply;
    enum BSControlOutcome outcome = query(c, command, 0, &reply);
    if (outcome == BS_WPA_ACCEPTED)
        outcome = parsed(c, BSControlParseIdString(reply.bytes, reply.length, out));
    wipe(&reply);
    return outcome;
}

enum BSControlOutcome BSSupplicantControlNetworkMap(struct BSSupplicantControl *c,
                                                    struct BSControlNetworkMap *map) {
    if (!map) return BS_WPA_INVALID;
    memset(map, 0, sizeof(*map));
    struct BSControlNetworkList list;
    enum BSControlOutcome outcome = BSSupplicantControlListNetworks(c, &list);
    if (outcome != BS_WPA_ACCEPTED) return outcome;
    for (unsigned i = 0; i < list.count; ++i) {
        struct BSControlNetworkMapEntry *e = &map->entries[i];
        e->id = list.entries[i].id;
        e->flags = list.entries[i].flags;
        outcome = BSSupplicantControlNetworkIdString(c, e->id, e->idString);
        if (outcome == BS_WPA_ACCEPTED) e->hasIdString = 1;
        else if (outcome != BS_WPA_REJECTED) { memset(map, 0, sizeof(*map)); return outcome; }
        for (unsigned j = 0; e->hasIdString && j < i; ++j)
            if (map->entries[j].hasIdString && !strcmp(map->entries[j].idString, e->idString)) {
                memset(map, 0, sizeof(*map));
                return BS_WPA_MALFORMED;
            }
    }
    map->count = list.count;
    return BS_WPA_ACCEPTED;
}

enum BSControlOutcome BSSupplicantControlBss(struct BSSupplicantControl *c, int first,
                                             uint32_t previous, struct BSControlBss *bss) {
    if (!bss) return BS_WPA_INVALID;
    memset(bss, 0, sizeof(*bss));
    if (first ? previous != 0 : previous > BS_CONTROL_ID_MAX) return BS_WPA_INVALID;
    char command[48];
    // ID, BSSID, frequency, level, effective IEs, flags and SSID only.
    if (first) snprintf(command, sizeof(command), "BSS FIRST MASK=1c87");
    else snprintf(command, sizeof(command), "BSS NEXT-%u MASK=1c87", (unsigned)previous);
    struct Reply reply;
    enum BSControlOutcome outcome = query(c, command, 1, &reply);
    if (outcome == BS_WPA_ACCEPTED)
        outcome = parsed(c, BSControlParseBss(reply.bytes, reply.length, bss));
    wipe(&reply);
    return outcome;
}

int BSControlNetworkMapFindId(const struct BSControlNetworkMap *map, const char *idString,
                              uint32_t *networkId) {
    if (!map || !idString || !networkId || map->count > BS_CONTROL_NETWORKS_MAX) return -1;
    for (unsigned i = 0; i < map->count; ++i)
        if (map->entries[i].hasIdString && !strcmp(map->entries[i].idString, idString)) {
            *networkId = map->entries[i].id;
            return 0;
        }
    return -1;
}
const char *BSControlNetworkMapFindIdString(const struct BSControlNetworkMap *map, uint32_t id) {
    if (!map || map->count > BS_CONTROL_NETWORKS_MAX) return NULL;
    for (unsigned i = 0; i < map->count; ++i)
        if (map->entries[i].id == id) return map->entries[i].hasIdString ? map->entries[i].idString : NULL;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Monitor                                                              */

enum BSControlOutcome BSSupplicantControlAttach(struct BSSupplicantControl *c) {
    if (!c) return BS_WPA_UNAVAILABLE;
    if (c->monitor) return BS_WPA_REJECTED;
    c->monitor = openConnection(c);
    if (!c->monitor) return BS_WPA_UNAVAILABLE;
    int rc = T.attach(c->monitor);
    if (rc == 0) return BS_WPA_ACCEPTED;
    discardMonitor(c);
    return rc == -2 ? BS_WPA_OUTCOME_UNKNOWN : BS_WPA_UNAVAILABLE;
}

enum BSControlOutcome BSSupplicantControlDetach(struct BSSupplicantControl *c) {
    if (!c) return BS_WPA_UNAVAILABLE;
    if (!c->monitor) return BS_WPA_REJECTED;
    int rc = T.detach(c->monitor);
    discardMonitor(c);
    return rc == 0 ? BS_WPA_ACCEPTED : rc == -2 ? BS_WPA_OUTCOME_UNKNOWN : BS_WPA_UNAVAILABLE;
}

enum BSControlOutcome BSSupplicantControlReceiveEvent(struct BSSupplicantControl *c,
                                                      struct BSControlEvent *event) {
    if (!event) return BS_WPA_INVALID;
    memset(event, 0, sizeof(*event));
    if (!c || !c->monitor) return BS_WPA_UNAVAILABLE;
    if (!T.pending(c->monitor)) return BS_WPA_NO_EVENT;
    char datagram[BS_CONTROL_EVENT_MAX + 1];
    size_t length = sizeof(datagram);
    int rc = T.receive(c->monitor, datagram, &length);
    if (rc < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return BS_WPA_NO_EVENT;
        discardMonitor(c);
        return BS_WPA_UNAVAILABLE;
    }
    enum BSControlOutcome outcome = length > BS_CONTROL_EVENT_MAX ||
        BSControlParseEvent(datagram, length, event) ? BS_WPA_MALFORMED : BS_WPA_ACCEPTED;
    memset(datagram, 0, sizeof(datagram));
    return outcome;
}

int BSSupplicantControlMonitorDescriptor(const struct BSSupplicantControl *c) {
    return c && c->monitor ? T.descriptor(c->monitor) : -1;
}
