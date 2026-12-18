/* SPDX-License-Identifier: BSD-3-Clause */
/* Test-only 802.1X authentication server for tools/test-be201-eap.py: the
 * pinned release's own RADIUS server and EAP server methods (PEAP, TTLS,
 * TLS, MSCHAPv2), with one user. The station side is the unmodified
 * upstream eapol_test reading a configuration rendered by BSProfileRender.
 * Usage: EapRadiusServer PORT CLIENTS_FILE CA SERVER_CERT SERVER_KEY USER PASSWORD
 * Prints "READY" once listening; runs until killed. */
#include "utils/includes.h"
#include "utils/common.h"
#include "utils/eloop.h"
#include "crypto/tls.h"
#include "eap_server/eap.h"
#include "eap_server/eap_methods.h"
#include "radius/radius_server.h"

static const char *user, *password;

static int eapUser(void *ctx, const u8 *identity, size_t length, int phase2, struct eap_user *u) {
    (void)ctx;
    os_memset(u, 0, sizeof(*u));
    if (!phase2) {
        /* Any outer (possibly anonymous) identity may start a tunnel or EAP-TLS. */
        u->methods[0].vendor = EAP_VENDOR_IETF; u->methods[0].method = EAP_TYPE_PEAP;
        u->methods[1].vendor = EAP_VENDOR_IETF; u->methods[1].method = EAP_TYPE_TTLS;
        u->methods[2].vendor = EAP_VENDOR_IETF; u->methods[2].method = EAP_TYPE_TLS;
        return 0;
    }
    if (!identity || length != os_strlen(user) || os_memcmp(identity, user, length))
        return -1;
    u->phase2 = 1;
    u->methods[0].vendor = EAP_VENDOR_IETF; u->methods[0].method = EAP_TYPE_MSCHAPV2;
    u->ttls_auth = EAP_TTLS_AUTH_PAP | EAP_TTLS_AUTH_MSCHAPV2;
    u->password = (u8 *) os_strdup(password);
    if (!u->password) return -1;
    u->password_len = os_strlen(password);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 8) return 2;
    user = argv[6]; password = argv[7];
    if (os_program_init() || eloop_init()) return 1;
    wpa_debug_level = getenv("EAP_SERVER_DEBUG") ? MSG_DEBUG : MSG_INFO;
    if (eap_server_identity_register() || eap_server_tls_register() || eap_server_peap_register() ||
        eap_server_ttls_register() || eap_server_mschapv2_register())
        return 1;
    struct tls_config tconf;
    os_memset(&tconf, 0, sizeof(tconf));
    void *ssl = tls_init(&tconf);
    if (!ssl) return 1;
    struct tls_connection_params params;
    os_memset(&params, 0, sizeof(params));
    params.ca_cert = argv[3]; params.client_cert = argv[4]; params.private_key = argv[5];
    if (tls_global_set_params(ssl, &params) || tls_global_set_verify(ssl, 0, 1)) return 1;
    struct eap_config eap;
    os_memset(&eap, 0, sizeof(eap));
    eap.ssl_ctx = ssl;
    eap.max_auth_rounds = 100; eap.max_auth_rounds_short = 50;
    struct radius_server_conf conf;
    os_memset(&conf, 0, sizeof(conf));
    conf.auth_port = atoi(argv[1]);
    conf.client_file = argv[2];
    conf.eap_cfg = &eap;
    conf.get_eap_user = eapUser;
    struct radius_server_data *server = radius_server_init(&conf);
    if (!server) return 1;
    printf("READY\n");
    fflush(stdout);
    eloop_run();
    radius_server_deinit(server);
    tls_deinit(ssl);
    eloop_destroy();
    os_program_deinit();
    return 0;
}
