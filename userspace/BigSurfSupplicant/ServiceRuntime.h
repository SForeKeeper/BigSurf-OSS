/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_SERVICE_RUNTIME_H
#define BIGSURF_SERVICE_RUNTIME_H
#include "ServiceConfig.h"
#include <sys/types.h>
struct BSServiceRuntime { int lock,requiresDirectedScan; char root[128]; };
/* Prepare acquires the exclusive service lock before loading metadata and
 * credentials through ProfileStore. Explicit empty v2 and legacy stores are
 * accepted; missing/corrupt stores are not initialized or migrated. It creates
 * private runtime files without touching a radio. Exec replaces this process,
 * retaining the service lock until the supplicant exits. */
int BSServicePrepare(const char *root,struct BSServiceRuntime *runtime);
int BSServiceExec(struct BSServiceRuntime *runtime,const char *interfaceName);
/* Spawn (posix_spawn, never fork) the supplicant as a child with the same
 * fixed arguments, environment and validated private binary/config as Exec.
 * The child inherits only stdio (or /dev/null for a closed stream) and
 * runtime->lock at its descriptor number, so parent and child share the
 * instance lock; the caller keeps runtime->lock open. The child starts with an
 * empty signal mask and default dispositions. Requires a successful Prepare
 * (core limit 0) and a lock descriptor above stderr. Sets the process umask to
 * 0077 and leaves it there. Thread-safe with respect to other Spawn calls; it
 * neither reaps nor signals the child (see ServiceSupervisor.h). Returns 0 and
 * *child, or -1 with errno and *child=0. */
int BSServiceSpawn(struct BSServiceRuntime *runtime,const char *interfaceName,pid_t *child);
/* Atomically replaces <root>/runtime/station.conf (0600, fsync, rename,
 * directory fsync) for a prepared runtime. text must be credential-free
 * rendered configuration (BSProfileRender*); inline psk/password values are
 * refused. The caller serializes writers. Returns 0 or -1. */
int BSServiceWriteConfig(const struct BSServiceRuntime *runtime,const char *text);
void BSServiceClose(struct BSServiceRuntime *runtime);
#endif
