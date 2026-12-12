/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_PROFILE_STORE_H
#define BIGSURF_PROFILE_STORE_H
#include "ServiceConfig.h"
#include <limits.h>

/* Native paths must already be private directories (0700, effective owner,
 * no granting ACLs/symlinks). Effective owner is root in production; tests use
 * owned temporary directories without root. Open holds profiles.lock for its
 * lifetime. Callers must ALSO hold the service instance lock when a runtime
 * exists, serialize every call, and forbid direct writes by other tools.
 * This layer never contacts a radio or applies supplicant configuration.
 * fsync establishes our filesystem ordering contract, NOT a guarantee against
 * physical power loss/volatile device caches. No physical erasure is promised. */
enum BSProfileResult {
    BS_PROFILE_OK=0, BS_PROFILE_INVALID, BS_PROFILE_NOT_FOUND,
    BS_PROFILE_ABSENT, BS_PROFILE_CONFLICT, BS_PROFILE_INVALID_STORE,
    BS_PROFILE_IO, BS_PROFILE_VETOED, BS_PROFILE_UNCERTAIN, BS_PROFILE_BUSY
};
enum BSProfileCommitState {
    BS_PROFILE_NOT_COMMITTED=0, BS_PROFILE_COMMITTED=1,
    BS_PROFILE_PERSISTENCE_INDETERMINATE=2
};
enum BSProfileChangeKind {
    BS_PROFILE_INITIALIZE=1, BS_PROFILE_MIGRATE, BS_PROFILE_CREATE,
    BS_PROFILE_REPLACE, BS_PROFILE_REPLACE_SECRET, BS_PROFILE_PRIORITY,
    BS_PROFILE_FORGET
};
struct BSProfileChange {
    unsigned kind;
    uint64_t expectedGeneration; /* legacy and absent stores have generation 0 */
    const char *profileId;       /* required only for mutations of an existing ID */
    struct BSServiceProfile profile; /* CREATE/REPLACE; .id is ignored */
    int priority;               /* PRIORITY only */
    const unsigned char *secret;/* borrowed for this synchronous call only */
    size_t secretLength;
    /* CREATE/REPLACE of an enterprise mode: its metadata and, borrowed like
     * secret, the CA=file trust anchors and the EAP-TLS PKCS#12. They are
     * written as companions of the new credential revision. REPLACE_SECRET
     * of an enterprise profile copies the old revision's companions. */
    struct BSEnterpriseProfile enterprise;
    const unsigned char *ca, *client;
    size_t caLength, clientLength;
};
/* A retirement token is issued ONLY after definite metadata directory sync.
 * It is valid only on this open store and at this exact canonical generation.
 * Before Retire(), the caller must confirm that every old runtime reference
 * has been retired (successful reload or child exit), not merely that the
 * canonical file changed. Never persist/reuse tokens across service restarts. */
struct BSProfileRetirement {
    uint64_t instance, generation;
    unsigned count;
    char credentialIds[BS_SERVICE_NETWORKS][65];
};
struct BSProfileOutcome {
    unsigned result, commitState;
    uint64_t generation;
    char profileId[65];
    unsigned orphanCleanupPending;
    struct BSProfileRetirement retirement;
};
/* Test seam: a nonzero return fails this boundary. Before-* callbacks happen
 * before the syscall. AFTER_RENAME fails after publication (indeterminate);
 * AFTER_DIRECTORY_SYNC fails after confirmed commit (committed, IO result).
 * Production passes NULL. Hooks must not mutate this store or call it again. */
enum BSProfileBoundary {
    BS_PROFILE_READ_OPEN=1, BS_PROFILE_READ_DATA,
    BS_PROFILE_SECRET_CREATE, BS_PROFILE_SECRET_WRITE,
    BS_PROFILE_SECRET_FILE_SYNC, BS_PROFILE_SECRET_CLOSE,
    BS_PROFILE_SECRET_DIRECTORY_SYNC,
    BS_PROFILE_METADATA_CREATE, BS_PROFILE_METADATA_WRITE,
    BS_PROFILE_METADATA_FILE_SYNC, BS_PROFILE_METADATA_CLOSE,
    BS_PROFILE_BEFORE_PUBLISH, BS_PROFILE_METADATA_RENAME,
    BS_PROFILE_AFTER_RENAME, BS_PROFILE_METADATA_DIRECTORY_SYNC,
    BS_PROFILE_AFTER_DIRECTORY_SYNC,
    BS_PROFILE_ABORT_UNLINK, BS_PROFILE_ABORT_DIRECTORY_SYNC,
    BS_PROFILE_RETIRE_UNLINK, BS_PROFILE_RETIRE_DIRECTORY_SYNC,
    BS_PROFILE_RECOVER_SECRET_SYNC, BS_PROFILE_RECOVER_METADATA_SYNC
};
typedef int (*BSProfileFault)(void *context,enum BSProfileBoundary boundary);
/* Called after ALL staging/sync work, immediately before canonical rename.
 * The future broker revalidates console authorization here. Quiescing can be
 * done beforehand, but an earlier authorization decision is not sufficient.
 * Return nonzero to veto. This hook must not reenter the store. For explicit
 * INITIALIZE only, previous is the absent-store sentinel (generation/count 0),
 * not a valid established BSProfileDocument. */
typedef int (*BSProfileBeforePublish)(void *context,
    const struct BSProfileDocument *previous,const struct BSProfileDocument *next);
struct BSProfileStore {
    int directory, credentials, lock;
    unsigned uncertain;
    uint64_t instance;
    char root[PATH_MAX];
    BSProfileFault fault;
    void *faultContext;
};
int BSProfileStoreOpen(const char *root,struct BSProfileStore *store);
void BSProfileStoreClose(struct BSProfileStore *store);
void BSProfileStoreSetFault(struct BSProfileStore *store,BSProfileFault fault,void *context);
/* Load validates metadata AND all live referenced credentials. ABSENT never
 * means an empty store. INITIALIZE is explicit and requires empty credentials. */
int BSProfileStoreLoad(struct BSProfileStore *store,struct BSProfileDocument *document);
/* Commit/indeterminate outcomes must be inspected even when return != OK.
 * New secrets use exclusive, random COW revisions. Old revisions are NEVER
 * deleted by Apply. Failed prepublication cleanup may leave an orphan, reported
 * separately. Secret buffers remain caller-owned and must be cleared by it. */
int BSProfileStoreApply(struct BSProfileStore *store,const struct BSProfileChange *change,
    BSProfileBeforePublish beforePublish,void *context,struct BSProfileOutcome *outcome);
/* Revalidates referenced credentials and synchronizes both directories before
 * clearing an in-process uncertain-publication latch. Does not collect orphans
 * or mint a retirement token for an indeterminate transaction. */
int BSProfileStoreRecover(struct BSProfileStore *store);
int BSProfileStoreRetire(struct BSProfileStore *store,const struct BSProfileRetirement *retirement,
                        uint64_t appliedGeneration);
/* Per-installation secret for deriving opaque, restart-stable profile handles
 * (BrokerExecutor). <root>/profile-handles.key must be a private regular file
 * (0600, effective owner, one link, no ACL grants) of exactly
 * BS_PROFILE_HANDLE_KEY_BYTES; one that violates this is rejected
 * (INVALID_STORE), never replaced. When absent (first start, or an upgrade
 * from a version without it) a random key is staged as .profiles-key-*,
 * synced, published with an exclusive rename and the directory synced, then
 * read back. Requires an open store, whose lock serializes creation. The key
 * is not a credential and never leaves the broker; uninstall keeps it with
 * the profiles and --purge deletes it. Returns OK, INVALID_STORE or IO. */
#define BS_PROFILE_HANDLE_KEY_BYTES 32U
int BSProfileStoreHandleKey(struct BSProfileStore *store,unsigned char key[BS_PROFILE_HANDLE_KEY_BYTES]);
#endif
