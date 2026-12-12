/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_DRIVER_CONNECTION_H
#define BIGSURF_DRIVER_CONNECTION_H
#include <IOKit/IOKitLib.h>
#include "SupplicantABI.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Single-threaded transport, owned by the supplicant eloop thread. */
struct BSDriverConnection {
    io_connect_t connection;
    struct BSSupplicantStatus status;
    struct BSSupplicantIdentity identity;
    uint64_t lastEventSequence;
};
IOReturn BSDriverOpen(struct BSDriverConnection *);
void BSDriverClose(struct BSDriverConnection *);
IOReturn BSDriverRefresh(struct BSDriverConnection *);
IOReturn BSDriverBind(struct BSDriverConnection *);
IOReturn BSDriverScan(struct BSDriverConnection *);
IOReturn BSDriverScanRequest(struct BSDriverConnection *,const struct BSSupplicantScan *);
IOReturn BSDriverMlProbe(struct BSDriverConnection *,const struct BSSupplicantMlProbe *);
IOReturn BSDriverDisconnect(struct BSDriverConnection *);
IOReturn BSDriverMlAuth(struct BSDriverConnection *,const struct BSSupplicantAuth *,const struct BSMlPeer *);
IOReturn BSDriverMlAssociate(struct BSDriverConnection *,const struct BSSupplicantAssociate *,const struct BSMlSetup *,uint16_t *);
IOReturn BSDriverMlInfo(struct BSDriverConnection *,const struct BSMlQuery *,struct BSMlAssociationInfo *);
IOReturn BSDriverAuthenticate(struct BSDriverConnection *,const struct BSSupplicantAuth *);
IOReturn BSDriverAssociate(struct BSDriverConnection *,const struct BSSupplicantAssociate *);
IOReturn BSDriverEapol(struct BSDriverConnection *,const struct BSSupplicantEapol *);
IOReturn BSDriverMlRestore(struct BSDriverConnection *,const struct BSMlRestore *);
IOReturn BSDriverMlKey(struct BSDriverConnection *,const struct BSMlKey *);
IOReturn BSDriverKey(struct BSDriverConnection *,const struct BSSupplicantKey *);
IOReturn BSDriverPort(struct BSDriverConnection *,const struct BSSupplicantPort *);
IOReturn BSDriverRoam(struct BSDriverConnection *,const struct BSSupplicantRoam *);
IOReturn BSDriverDeauthenticate(struct BSDriverConnection *,const struct BSSupplicantDeauthenticate *);
IOReturn BSDriverManagement(struct BSDriverConnection *,const struct BSSupplicantManagement *);
IOReturn BSDriverReadEvent(struct BSDriverConnection *,struct BSSupplicantEvent *);
/* Owner mutation; refreshes observation after success, never interprets it. */
IOReturn BSDriverRadio(struct BSDriverConnection *,const struct BSSupplicantRadio *);
/* Observation only. Works on an open, unbound connection (no lease/bind). */
IOReturn BSDriverRadioStatus(struct BSDriverConnection *,struct BSSupplicantRadioStatus *);
/* Observation only (CAP_ROAM): the current association's beacon signal. */
IOReturn BSDriverLink(struct BSDriverConnection *,struct BSSupplicantLink *);
IOReturn BSDriverChannels(struct BSDriverConnection *,struct BSSupplicantChannels *);
#ifdef __cplusplus
}
#endif
#endif
