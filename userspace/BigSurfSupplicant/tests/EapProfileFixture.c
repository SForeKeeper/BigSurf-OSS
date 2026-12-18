/* SPDX-License-Identifier: BSD-3-Clause */
/* Test-only: stores one 802.1X profile through the production ProfileStore
 * (secret and certificate companions in ROOT/credentials) and renders the
 * production configuration to ROOT/station.conf, for tools/test-be201-eap.py.
 * Usage: EapProfileFixture ROOT METHOD PHASE2 TRUST IDENTITY ANONYMOUS|- SERVER|- SECRET CA|- CLIENT|-
 * METHOD peap|ttls|tls, PHASE2 mschapv2|pap|-, TRUST file|system|none. */
#include "../ProfileStore.h"
#include "../SecretStore.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static size_t readAll(const char *path, unsigned char *bytes, size_t capacity) {
    if (!strcmp(path, "-")) return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) exit(3);
    ssize_t n = read(fd, bytes, capacity);
    close(fd);
    if (n <= 0 || (size_t)n == capacity) exit(3);
    return (size_t)n;
}
static unsigned pick(const char *value, const char *const *names, unsigned count) {
    for (unsigned i = 0; i < count; ++i) if (names[i] && !strcmp(value, names[i])) return i;
    exit(4);
}
int main(int argc, char **argv) {
    if (argc != 11) return 2;
    static const char *const methods[] = {NULL, "peap", "ttls", "tls"}, *const phase2[] = {"-", "mschapv2", "pap"},
                             *const trust[] = {"none", "file", "system"};
    static unsigned char ca[BS_ENTERPRISE_FILE_MAX + 1], client[BS_ENTERPRISE_FILE_MAX + 1];
    struct BSProfileStore store;
    if (BSProfileStoreOpen(argv[1], &store) != BS_PROFILE_OK) return 5;
    struct BSProfileChange init = {.kind = BS_PROFILE_INITIALIZE};
    struct BSProfileOutcome outcome;
    if (BSProfileStoreApply(&store, &init, NULL, NULL, &outcome) != BS_PROFILE_OK) return 6;
    struct BSProfileChange c = {.kind = BS_PROFILE_CREATE, .expectedGeneration = 1};
    c.profile.mode = BS_PROFILE_MODE_EAP_WPA2;
    strcpy(c.profile.ssid, "656e7465727072697365"); /* "enterprise" */
    c.enterprise.method = pick(argv[2], methods, 4);
    c.enterprise.phase2 = pick(argv[3], phase2, 3);
    c.enterprise.ca = pick(argv[4], trust, 3);
    snprintf(c.enterprise.identity, sizeof(c.enterprise.identity), "%s", argv[5]);
    if (strcmp(argv[6], "-")) snprintf(c.enterprise.anonymous, sizeof(c.enterprise.anonymous), "%s", argv[6]);
    if (strcmp(argv[7], "-")) snprintf(c.enterprise.serverName, sizeof(c.enterprise.serverName), "%s", argv[7]);
    c.secret = (const unsigned char *)argv[8];
    c.secretLength = strlen(argv[8]);
    c.caLength = readAll(argv[9], ca, sizeof(ca));
    c.ca = c.caLength ? ca : NULL;
    c.clientLength = readAll(argv[10], client, sizeof(client));
    c.client = c.clientLength ? client : NULL;
    if (BSProfileStoreApply(&store, &c, NULL, NULL, &outcome) != BS_PROFILE_OK) return 7;
    struct BSProfileDocument d;
    if (BSProfileStoreLoad(&store, &d) != BS_PROFILE_OK) return 8;
    static char text[BS_SERVICE_CONFIG_MAX];
    if (BSProfileRender(&d, argv[1], 0, text, sizeof(text))) return 9;
    char path[512];
    snprintf(path, sizeof(path), "%s/station.conf", argv[1]);
    FILE *f = fopen(path, "w");
    if (!f || fputs(text, f) < 0 || fclose(f)) return 10;
    BSProfileStoreClose(&store);
    return 0;
}
