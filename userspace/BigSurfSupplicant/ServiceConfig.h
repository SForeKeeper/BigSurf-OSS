/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_SERVICE_CONFIG_H
#define BIGSURF_SERVICE_CONFIG_H
#include <stddef.h>
#include <stdint.h>
#define BS_SERVICE_NETWORKS 32
/* 32 enterprise blocks at their field bounds render to about 33 KiB. */
#define BS_SERVICE_CONFIG_MAX 40960
struct BSServiceProfile { char id[65], ssid[65]; unsigned mode, hidden; int priority; };
struct BSServiceProfiles { unsigned count; struct BSServiceProfile entries[BS_SERVICE_NETWORKS]; };
/* Metadata-only format: network ID MODE SSID_HEX HIDDEN PRIORITY.
 * Modes: open, wpa2, sae, transition, sae-h2e, transition-h2e.
 * HIDDEN may be 0 or 1; the launcher requires typed-scan support for 1. */
int BSServiceParse(const char *text,size_t length,struct BSServiceProfiles *profiles);
int BSServiceRender(const struct BSServiceProfiles *profiles,const char *root,char *text,size_t capacity);
int BSServiceRootValid(const char *root);
int BSServiceInterfaceValid(const char *name);
/* Shared startup/UI credential policy; returns 0 for valid, -1 otherwise.
 * Open requires no secret. WPA2/transition require 8..63 bytes; WPA2 alone
 * also permits a 64-digit hexadecimal PSK. SAE-only permits 1..BS_SECRET_MAX
 * bytes. Protected credentials cannot contain NUL. Secret bytes are never
 * rendered into configuration text. */
int BSServiceValidateCredential(unsigned mode,const unsigned char *bytes,size_t length);

/* Persistence v2, separate from the legacy launcher structures/APIs above.
 * Header: bigsurf-profiles 2 GENERATION (3 when any enterprise profile exists,
 * so a package without 802.1X refuses such a store instead of misreading it)
 * Entries: profile ID MODE SSID_HEX HIDDEN PRIORITY CREDENTIAL_ID
 * Open profiles use '-' instead of CREDENTIAL_ID. IDs are private identifiers,
 * never UI handles. Credential revisions are distinct from stable profile IDs.
 * GENERATION is 1..UINT64_MAX. Zero entries are valid. Parsing also accepts the
 * legacy network format, assigning generation=0, legacy=1 and credentialId=id
 * for protected profiles. Empty/missing legacy metadata is NOT a valid store. */
#define BS_PROFILE_METADATA_MAX 24576U

/* 802.1X (WPA2/WPA3-Enterprise), persistence v3. Modes 6 and 7 exist only in
 * BSProfileDocument (v3), never in the legacy launcher format:
 *   eap-wpa2: key_mgmt WPA-EAP WPA-EAP-SHA256, PMF optional
 *   eap-wpa3: key_mgmt WPA-EAP WPA-EAP-SHA256, PMF required
 * Each such profile carries one line
 *   eap ID METHOD PHASE2 CA IDENTITY_HEX ANONYMOUS_HEX|- SERVER|-
 * METHOD peap|ttls|tls; PHASE2 mschapv2|pap|-; CA file|system|none.
 * Secrets stay in the credential directory under the profile's credential
 * revision ID: CREDENTIAL (the EAP password, or the PKCS#12 passphrase for
 * EAP-TLS), CREDENTIAL-ca (PEM trust anchors, CA=file) and CREDENTIAL-key
 * (PKCS#12 client identity, EAP-TLS). CA=none is only the user's explicit
 * choice not to validate the server; it is refused for TTLS/PAP, which would
 * hand the password in clear text to an unauthenticated server. CA=system
 * (the base system's /etc/ssl/cert.pem) requires a server name. */
#define BS_PROFILE_MODE_EAP_WPA2 6U
#define BS_PROFILE_MODE_EAP_WPA3 7U
#define BS_PROFILE_MODE_LAST BS_PROFILE_MODE_EAP_WPA3
#define BS_ENTERPRISE_TEXT_MAX 64U
#define BS_ENTERPRISE_FILE_MAX 8192U
#define BS_ENTERPRISE_SYSTEM_ROOTS "/etc/ssl/cert.pem"
enum BSEnterpriseMethod { BS_EAP_PEAP=1, BS_EAP_TTLS=2, BS_EAP_TLS=3 };
enum BSEnterprisePhase2 { BS_EAP_PHASE2_NONE=0, BS_EAP_PHASE2_MSCHAPV2=1, BS_EAP_PHASE2_PAP=2 };
enum BSEnterpriseTrust { BS_EAP_CA_NONE=0, BS_EAP_CA_FILE=1, BS_EAP_CA_SYSTEM=2 };
struct BSEnterpriseProfile {
    unsigned method, phase2, ca;
    /* NUL-terminated text: identity 1..64 bytes and anonymous identity
     * 0..64 bytes, no control bytes; serverName 0..64 bytes of DNS name
     * characters, matched as wpa_supplicant domain_suffix_match. */
    char identity[BS_ENTERPRISE_TEXT_MAX+1], anonymous[BS_ENTERPRISE_TEXT_MAX+1];
    char serverName[BS_ENTERPRISE_TEXT_MAX+1];
};
int BSProfileModeEnterprise(unsigned mode);
/* Metadata rules only (method/phase2/trust combination and text fields). */
int BSEnterpriseValid(const struct BSEnterpriseProfile *enterprise);
/* Full save-time rule: metadata plus the credential payloads. secret is the
 * password (PEAP/TTLS) or PKCS#12 passphrase (TLS), 1..BS_SECRET_MAX bytes,
 * no NUL. ca is PEM certificates, present exactly for CA=file; client is a
 * DER PKCS#12, present exactly for TLS; each at most BS_ENTERPRISE_FILE_MAX. */
int BSEnterpriseValidateCredentials(const struct BSEnterpriseProfile *enterprise,
                                    const unsigned char *secret,size_t secretLength,
                                    const unsigned char *ca,size_t caLength,
                                    const unsigned char *client,size_t clientLength);
/* Companion file names for a credential revision; 0 on success. */
int BSEnterpriseCompanion(const char *credentialId,const char *suffix,char name[65]);
struct BSSavedProfile {
    struct BSServiceProfile network;
    char credentialId[65];
    struct BSEnterpriseProfile enterprise; /* zero unless the mode is enterprise */
};
struct BSProfileDocument {
    uint64_t generation;
    unsigned count, legacy;
    struct BSSavedProfile entries[BS_SERVICE_NETWORKS];
};
/* Credential IDs name files. Compare valid ASCII identifiers without case to
 * conservatively reject aliases on case-insensitive APFS/HFS+, regardless of
 * the filesystem hosting a test. Invalid/unterminated IDs are not equal. Stable
 * profile IDs remain case-sensitive because v2 uses them as id_str, not paths. */
int BSProfileCredentialIdEqual(const char *first,const char *second);
int BSProfileDocumentValid(const struct BSProfileDocument *document);
int BSProfileParse(const char *text,size_t length,struct BSProfileDocument *document);
/* Emits canonical v2 only; legacy documents must first receive generation 1.
 * Returns 0 on success, clears output/length on failure. */
int BSProfileSerialize(const struct BSProfileDocument *document,char *text,
                       size_t capacity,size_t *length);
/* Renders credential-free configuration, including zero-profile stores.
 * disabled=1 starts every profile disabled for broker-controlled activation.
 * Unlike serialization, rendering accepts an established legacy document. */
int BSProfileRender(const struct BSProfileDocument *document,const char *root,
                    int disabled,char *text,size_t capacity);
/* Join policy for the broker. AUTOMATIC enables every profile (upstream joins
 * by priority/visibility, as BSProfileRender(...,0,...)); NONE disables every
 * profile (no automatic join); SELECTED enables only the named existing
 * profile ID and disables the rest, which matches the runtime state upstream
 * SELECT_NETWORK leaves. selected must be NULL except for SELECTED. */
enum BSProfileJoin {
    BS_PROFILE_JOIN_AUTOMATIC=0, BS_PROFILE_JOIN_NONE=1, BS_PROFILE_JOIN_SELECTED=2
};
int BSProfileRenderJoin(const struct BSProfileDocument *document,const char *root,unsigned join,
                        const char *selected,char *text,size_t capacity);
#endif
