/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_NETWORK_CONFIG_H
#define BIGSURF_NETWORK_CONFIG_H

enum BSNetworkConfigResult {
    BS_NETWORK_EXISTING=0, BS_NETWORK_CREATED=1,
    BS_NETWORK_INVALID=2, BS_NETWORK_PERMISSION=3, BS_NETWORK_BUSY=4,
    BS_NETWORK_FAILED=5, BS_NETWORK_COMMITTED_NOT_APPLIED=6
};
/* Native adapter boundaries; the state machine is shared with non-mutating host
 * tests. find returns 1 for an existing service in the current location, 0 for
 * none, -1 on error. create configures only a new service and appends its order. */
struct BSNetworkConfigOps {
    int (*begin)(void *); /* 0 success, BS_NETWORK_* error otherwise */
    int (*find)(void *, const char *);
    int (*create)(void *, const char *);
    int (*commit)(void *);
    int (*apply)(void *);
    void (*finish)(void *);
};
int BSNetworkEnsureWithOps(const char *,const struct BSNetworkConfigOps *,void *);
/* Root-only. The name must come from validated BigSurf driver discovery, never
 * a client-selected interface. Existing user configuration is never rewritten. */
int BSNetworkEnsure(const char *validatedInterfaceName);
#endif
