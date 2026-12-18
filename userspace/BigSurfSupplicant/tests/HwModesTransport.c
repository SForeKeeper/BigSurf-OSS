/* SPDX-License-Identifier: BSD-3-Clause */
/* Device boundary only. Linked with the real supplicant, ctrl_iface and backend. */
#include "DriverConnection.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static unsigned pending,sequence;
IOReturn BSDriverOpen(struct BSDriverConnection *c) {
    memset(c,0,sizeof(*c));c->connection=1;c->status.generation=1;c->status.bound=1;
    c->status.capabilities=BS_SUPPLICANT_CAP_SCAN|BS_SUPPLICANT_CAP_SCAN_REQUEST|BS_SUPPLICANT_CAP_AUTH_FRAMES|
        BS_SUPPLICANT_CAP_ASSOCIATION|BS_SUPPLICANT_CAP_EAPOL|BS_SUPPLICANT_CAP_CCMP_KEYS|BS_SUPPLICANT_CAP_PORT|
        BS_SUPPLICANT_CAP_DEAUTHENTICATE;
    memcpy(c->identity.address,"\2\0\0\0\0\1",6);strcpy(c->identity.interfaceName,"en540");return 0;
}
void BSDriverClose(struct BSDriverConnection *c){c->connection=0;}
IOReturn BSDriverRefresh(struct BSDriverConnection *c){(void)c;return 0;}
IOReturn BSDriverBind(struct BSDriverConnection *c){(void)c;return 0;}
IOReturn BSDriverChannels(struct BSDriverConnection *c,struct BSSupplicantChannels *out) {
    (void)c;memset(out,0,sizeof(*out));out->version=BS_SUPPLICANT_ABI_VERSION;out->size=sizeof(*out);
    const int revoked=access(getenv("BS_CHANNEL_REVOKE"),F_OK)==0;
    out->count=4;out->sequence=revoked?2:1;
    out->channels[0]=(struct BSSupplicantChannel){2412,1,0};
    out->channels[1]=(struct BSSupplicantChannel){5180,36,0};
    out->channels[2]=(struct BSSupplicantChannel){5280,56,BS_SUPPLICANT_CHANNEL_NO_IR|BS_SUPPLICANT_CHANNEL_RADAR|
        (revoked?BS_SUPPLICANT_CHANNEL_DISABLED:0)};
    out->channels[3]=(struct BSSupplicantChannel){5300,60,BS_SUPPLICANT_CHANNEL_DISABLED};
    out->rateCount2G=out->rateCount5G=1;out->rates2G[0]=10;out->rates5G[0]=60;return 0;
}
IOReturn BSDriverMlProbe(struct BSDriverConnection *c,const struct BSSupplicantMlProbe *p) {
    (void)c;(void)p;return kIOReturnUnsupported;
}
IOReturn BSDriverScanRequest(struct BSDriverConnection *c,const struct BSSupplicantScan *request) {
    (void)c;FILE *file=fopen(getenv("BS_CHANNEL_SCANS"),"a");if(!file)return kIOReturnIOError;
    /* A firmware-real admission boundary: disabled channel never submitted. */
    for(unsigned i=0;i<request->frequencyCount;++i) {
        const unsigned f=request->frequencies[i];
        if(f==5300 || (f==5280 && access(getenv("BS_CHANNEL_REVOKE"),F_OK)==0)){fclose(file);return kIOReturnNotPermitted;}
        fprintf(file,"%s%u",i?",":"",f);
    }
    fputc('\n',file);fclose(file);pending=1;return 0;
}
IOReturn BSDriverReadEvent(struct BSDriverConnection *c,struct BSSupplicantEvent *event) {
    if(!pending)return kIOReturnNotReady;
    pending=0;memset(event,0,sizeof(*event));event->version=BS_SUPPLICANT_ABI_VERSION;
    event->generation=c->status.generation;event->sequence=++sequence;event->kind=BS_SUPPLICANT_EVENT_SCAN_DONE;return 0;
}
#define UNUSED_ONE(name) IOReturn name(struct BSDriverConnection *c){(void)c;return kIOReturnUnsupported;}
UNUSED_ONE(BSDriverScan)
UNUSED_ONE(BSDriverDisconnect)
#define UNUSED_REQUEST(name,type) IOReturn name(struct BSDriverConnection *c,const struct type *r){(void)c;(void)r;return kIOReturnUnsupported;}
// This fixture exercises the v1 transport exclusively.
IOReturn BSDriverMlAuth(struct BSDriverConnection *c,const struct BSSupplicantAuth *a,const struct BSMlPeer *p)
{(void)c;(void)a;(void)p;return kIOReturnUnsupported;}
IOReturn BSDriverMlAssociate(struct BSDriverConnection *c,const struct BSSupplicantAssociate *a,const struct BSMlSetup *s,uint16_t *refused)
{(void)refused;(void)c;(void)a;(void)s;return kIOReturnUnsupported;}
// The single-link radio does not expose a scoped-key selector.
IOReturn BSDriverMlRestore(struct BSDriverConnection *connection,const struct BSMlRestore *request)
{ (void)connection;(void)request;return kIOReturnUnsupported; }
IOReturn BSDriverMlKey(struct BSDriverConnection *c,const struct BSMlKey *key)
{ (void)c;(void)key;return kIOReturnUnsupported; }
IOReturn BSDriverMlInfo(struct BSDriverConnection *c,const struct BSMlQuery *q,struct BSMlAssociationInfo *i)
{(void)c;(void)q;(void)i;return kIOReturnUnsupported;}
UNUSED_REQUEST(BSDriverAuthenticate,BSSupplicantAuth)
UNUSED_REQUEST(BSDriverAssociate,BSSupplicantAssociate)
UNUSED_REQUEST(BSDriverEapol,BSSupplicantEapol)
IOReturn BSDriverKey(struct BSDriverConnection *c,const struct BSSupplicantKey *r){(void)c;return r->action?kIOReturnUnsupported:0;}
IOReturn BSDriverPort(struct BSDriverConnection *c,const struct BSSupplicantPort *r){(void)c;return r->authorized?kIOReturnUnsupported:0;}
UNUSED_REQUEST(BSDriverDeauthenticate,BSSupplicantDeauthenticate)
UNUSED_REQUEST(BSDriverRoam,BSSupplicantRoam)
UNUSED_REQUEST(BSDriverManagement,BSSupplicantManagement)
UNUSED_REQUEST(BSDriverRadio,BSSupplicantRadio)
IOReturn BSDriverRadioStatus(struct BSDriverConnection *c,struct BSSupplicantRadioStatus *r){(void)c;(void)r;return kIOReturnUnsupported;}
IOReturn BSDriverLink(struct BSDriverConnection *c,struct BSSupplicantLink *r){(void)c;(void)r;return kIOReturnUnsupported;}
