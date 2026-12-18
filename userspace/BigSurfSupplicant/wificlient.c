/* SPDX-License-Identifier: BSD-3-Clause */
/* bigsurf-wifi: unprivileged typed client for the BigSurf WiFi broker. */
#include "WifiCli.h"
#include "ServiceConfig.h"
#include "SecretStore.h"
#include <errno.h>
#include <readpassphrase.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

struct Cli {
    const struct BSWifiCliEnvironment *env;
    FILE *out, *err;
    BSControlClient *client;
};

static void usage(FILE *f) {
    fputs("Usage: bigsurf-wifi COMMAND [ARGUMENTS]\n"
          "  status                         broker, link and radio state\n"
          "  list                           saved networks and their handles\n"
          "  scan [--cached]                start a scan, then show the result snapshot\n"
          "  connect HANDLE                 join a saved network\n"
          "  disconnect                     leave the current network (no automatic rejoin)\n"
          "  radio on|off                   set the radio power intent\n"
          "  save [--hex] [--hidden] [--priority N] [--replace HANDLE] SSID MODE\n"
          "                                 save a network; MODE is open, wpa2, sae,\n"
          "                                 transition, sae-h2e or transition-h2e\n"
          "  replace-secret HANDLE          replace a saved network's password\n"
          "  forget HANDLE                  delete a saved network and its password\n"
          "  priority HANDLE N              set a saved network's priority (-999..999)\n"
          "SSID is literal text (1-32 bytes) or, with --hex, 2-64 hex digits.\n"
          "Passwords are read from the terminal without echo, or from non-terminal\n"
          "standard input to end of file (one trailing newline is removed). They are\n"
          "never accepted as arguments or printed.\n"
          "Exit status: 0 done, 1 refused, 2 usage, 3 broker unavailable (nothing changed),\n"
          "4 outcome unknown, 5 malformed or untrusted broker reply.\n",f);
}
static int usageError(struct Cli *cli,const char *message) {
    fprintf(cli->err,"bigsurf-wifi: %s (see `bigsurf-wifi --help`)\n",message);return BS_WIFI_EXIT_USAGE;
}

/* ---------------- parsing ---------------- */

static int hexValue(char c) {
    if(c>='0' && c<='9')return c-'0';
    if(c>='a' && c<='f')return c-'a'+10;
    if(c>='A' && c<='F')return c-'A'+10;
    return -1;
}
static int parseHandle(const char *text,uint64_t *handle) {
    if(!text)return -1;
    if(text[0]=='0' && (text[1]=='x' || text[1]=='X'))text+=2;
    size_t n=strlen(text);
    if(!n || n>16)return -1;
    uint64_t value=0;
    for(size_t i=0;i<n;++i){int v=hexValue(text[i]);if(v<0)return -1;value=value<<4|(uint64_t)v;}
    if(!value)return -1;
    *handle=value;return 0;
}
static int parsePriority(const char *text,int32_t *priority) {
    if(!text)return -1;
    const char *digits=text[0]=='-'?text+1:text;
    size_t n=strlen(digits);
    if(!n || n>3)return -1;
    for(size_t i=0;i<n;++i)if(digits[i]<'0' || digits[i]>'9')return -1;
    long value=strtol(text,NULL,10);
    if(value< -999 || value>999)return -1;
    *priority=(int32_t)value;return 0;
}
static int parseSsid(const char *text,int hex,uint8_t ssid[BS_CONTROL_MAX_SSID],uint32_t *length) {
    size_t n=strlen(text);
    if(!hex) {
        if(!n || n>BS_CONTROL_MAX_SSID)return -1;
        memcpy(ssid,text,n);*length=(uint32_t)n;return 0;
    }
    if(!n || n>2*BS_CONTROL_MAX_SSID || (n&1))return -1;
    for(size_t i=0;i<n;i+=2) {
        int a=hexValue(text[i]),b=hexValue(text[i+1]);
        if(a<0 || b<0)return -1;
        ssid[i/2]=(uint8_t)(a<<4|b);
    }
    *length=(uint32_t)(n/2);return 0;
}

/* ---------------- secrets ---------------- */

static int readSecret(struct Cli *cli,const char *prompt,int confirm,uint8_t secret[BS_SECRET_MAX],size_t *length) {
    *length=0;
    char first[BS_SECRET_MAX+2],second[BS_SECRET_MAX+2];
    size_t used=0;int ok=1;
    const int fd=cli->env->secretDescriptor;
    if(isatty(fd)) {
        /* readpassphrase disables echo on /dev/tty and restores it, including
         * when interrupted by a signal. */
        if(!readpassphrase(prompt,first,sizeof(first),RPP_ECHO_OFF|RPP_REQUIRE_TTY)) {
            fputs("bigsurf-wifi: could not read the password\n",cli->err);ok=0;
        } else used=strlen(first);
        if(ok && confirm) {
            if(!readpassphrase("Confirm password: ",second,sizeof(second),RPP_ECHO_OFF|RPP_REQUIRE_TTY) ||
               strlen(second)!=used || memcmp(first,second,used)) {
                fputs("bigsurf-wifi: passwords did not match\n",cli->err);ok=0;
            }
        }
    } else {
        /* Exact bytes to EOF; sizeof(first) is one past the longest secret
         * plus its newline, so a full buffer is always over length. */
        while(used<sizeof(first)) {
            ssize_t n=read(fd,first+used,sizeof(first)-used);
            if(n<0 && errno==EINTR)continue;
            if(n<0){fputs("bigsurf-wifi: could not read the password\n",cli->err);ok=0;break;}
            if(!n)break;
            used+=(size_t)n;
        }
        if(ok && used && used<sizeof(first) && first[used-1]=='\n')--used;
    }
    if(ok) {
        if(!used){fputs("bigsurf-wifi: empty password\n",cli->err);ok=0;}
        else if(used>BS_SECRET_MAX){fputs("bigsurf-wifi: password exceeds 1024 bytes\n",cli->err);ok=0;}
        else if(memchr(first,0,used) || memchr(first,'\n',used) || memchr(first,'\r',used)) {
            fputs("bigsurf-wifi: password contains NUL or line-break bytes\n",cli->err);ok=0;
        }
    }
    if(ok){memcpy(secret,first,used);*length=used;}
    BSSecretClear(first,sizeof(first));BSSecretClear(second,sizeof(second));
    return ok?0:-1;
}
static int secretAcceptable(struct Cli *cli,uint32_t mode,const uint8_t *secret,size_t length) {
    if(!BSServiceValidateCredential(mode,secret,length))return 1;
    if(mode==BS_CONTROL_MODE_WPA2 || mode==BS_CONTROL_MODE_TRANSITION || mode==BS_CONTROL_MODE_TRANSITION_H2E)
        fputs("bigsurf-wifi: WPA2 and transition passwords are 8-63 bytes (or 64 hex digits for WPA2)\n",cli->err);
    else fputs("bigsurf-wifi: the password is not valid for this mode\n",cli->err);
    return 0;
}

/* ---------------- reporting ---------------- */

static const char *pick(const char *const *names,size_t count,uint32_t value) {
    return value<count?names[value]:"unknown";
}
#define PICK(names,value) pick(names,sizeof(names)/sizeof(names[0]),value)
static const char *const serviceNames[]={"unavailable","starting","ready","failed","stopping"};
static const char *const phaseNames[]={"unknown","disconnected","scanning","authenticating","associating",
    "4-way handshake","group-key handshake","completed"};
static const char *const radioNames[]={"unknown","off","on","unsupported"};
static const char *const errorNames[]={"none","backend unavailable","authentication rejected",
    "association rejected","network not found","credential rejected","unknown","profile store error",
    "configuration not applied","supplicant exited","driver lease lost","driver failed",
    "server certificate not trusted"};
_Static_assert(sizeof(errorNames)/sizeof(errorNames[0])==BS_CONTROL_ERROR_LAST+1,"every protocol error is named");
static const char *const operationNames[]={"","status","list","scan","connect","disconnect","radio",
    "priority","save","forget","replace-secret","scan results"};

static int transportExit(struct Cli *cli,int status,const char *what) {
    switch(status) {
    case BS_CONTROL_CLIENT_TRANSPORT: case BS_CONTROL_CLIENT_CLOSED:
        fprintf(cli->err,"bigsurf-wifi: no reply from the WiFi broker to %s; nothing was changed.\n"
                "Is it loaded? Check: sudo launchctl print system/org.bigsurf.wifi\n",what);
        return BS_WIFI_EXIT_UNAVAILABLE;
    case BS_CONTROL_CLIENT_OUTCOME_UNKNOWN:
        fprintf(cli->err,"bigsurf-wifi: %s was sent but no valid reply arrived; it may or may not have "
                "taken effect.\nRun `bigsurf-wifi status` and `bigsurf-wifi list` before retrying.\n",what);
        return BS_WIFI_EXIT_UNKNOWN;
    case BS_CONTROL_CLIENT_UNTRUSTED_PEER:
        fprintf(cli->err,"bigsurf-wifi: the reply to %s did not come from a root service; refusing to continue\n",what);
        return BS_WIFI_EXIT_PROTOCOL;
    case BS_CONTROL_CLIENT_PROTOCOL:
        fprintf(cli->err,"bigsurf-wifi: malformed broker reply to %s\n",what);
        return BS_WIFI_EXIT_PROTOCOL;
    case BS_CONTROL_CLIENT_UNVERIFIED_PEER:
        fprintf(cli->err,"bigsurf-wifi: broker identity not verified; %s was not sent\n",what);
        return BS_WIFI_EXIT_PROTOCOL;
    default:
        fprintf(cli->err,"bigsurf-wifi: %s was rejected locally and not sent\n",what);
        return BS_WIFI_EXIT_REFUSED;
    }
}
/* Epoch-0 refusals come from the broker's admission policy, before any
 * broker state is consulted. */
static const char *admissionHint(uint32_t result) {
    switch(result) {
    case BS_CONTROL_UNAVAILABLE: return "no user is logged in at the console; the broker serves only the console user and root";
    case BS_CONTROL_BUSY: return "the broker has too many open connections; try again shortly";
    default: return NULL;
    }
}
static const char *hint(uint32_t result) {
    switch(result) {
    case BS_CONTROL_DENIED: return "only root or the user logged in at the console may control WiFi";
    case BS_CONTROL_UNAVAILABLE: return "not possible now (supplicant not running, driver lease lost, radio off, or profile store unavailable)";
    case BS_CONTROL_STALE_CONSOLE: return "the console session changed; run the command again";
    case BS_CONTROL_NOT_FOUND: return "not found in the current broker session; run `bigsurf-wifi list`";
    case BS_CONTROL_BUSY: return "the broker or supplicant is busy; try again shortly";
    case BS_CONTROL_CONFLICT: return "saved networks changed or the SSID is already saved; run `bigsurf-wifi list`";
    case BS_CONTROL_STALE_EPOCH: return "the broker restarted; run `bigsurf-wifi list` for current handles";
    case BS_CONTROL_UNSUPPORTED: return "not supported by this driver or broker";
    case BS_CONTROL_INVALID: return "the broker rejected the request as invalid";
    case BS_CONTROL_TIMEOUT: return "the broker timed out";
    default: return "the operation failed";
    }
}
static int resultExit(struct Cli *cli,const struct BSControlReply *r,const char *what) {
    fprintf(cli->err,"bigsurf-wifi: %s: %s (%s)\n",what,BSControlResultName(r->result),
            (!r->brokerEpoch && admissionHint(r->result))?admissionHint(r->result):hint(r->result));
    return BS_WIFI_EXIT_REFUSED;
}
static int readCall(struct Cli *cli,int status,const struct BSControlReply *r,const char *what) {
    if(status!=BS_CONTROL_CLIENT_REPLY)return transportExit(cli,status,what);
    if(r->result!=BS_CONTROL_OK)return resultExit(cli,r,what);
    return 0;
}
/* Mutation outcome, stated exactly as the broker reported it. */
static int report(struct Cli *cli,int status,const struct BSControlReply *r) {
    const char *what=PICK(operationNames,r->operation);
    if(status!=BS_CONTROL_CLIENT_REPLY)return transportExit(cli,status,"the request");
    const uint32_t d=r->body.mutation.disposition;
    switch(r->result) {
    case BS_CONTROL_OK:
        if(d==BS_CONTROL_ACCEPTED)
            fprintf(cli->out,"%s: accepted (asynchronous; not a confirmation of the result)\n",what);
        else if(d==BS_CONTROL_COMMITTED_APPLIED)fprintf(cli->out,"%s: done and applied\n",what);
        else if(r->operation==BS_CONTROL_RADIO)fprintf(cli->out,"radio: intent recorded; transition in progress\n");
        else fprintf(cli->out,"%s: saved, but not applied to the running supplicant "
                     "(it applies on the next connect or service start)\n",what);
        return BS_WIFI_EXIT_OK;
    case BS_CONTROL_OUTCOME_UNKNOWN:
        if(d==BS_CONTROL_COMMITTED_NOT_APPLIED)
            fprintf(cli->err,"bigsurf-wifi: %s: saved, but applying it to the supplicant had an unknown "
                    "outcome; check `bigsurf-wifi status`\n",what);
        else fprintf(cli->err,"bigsurf-wifi: %s: outcome unknown; it may or may not have taken effect. "
                     "Run `bigsurf-wifi status` and `bigsurf-wifi list` before retrying.\n",what);
        return BS_WIFI_EXIT_UNKNOWN;
    case BS_CONTROL_FAILED:
        if(d==BS_CONTROL_COMMITTED_NOT_APPLIED) {
            fputs("bigsurf-wifi: radio: intent recorded, but the radio transition failed\n",cli->err);
            return BS_WIFI_EXIT_REFUSED;
        }
        /* fall through */
    default:
        fprintf(cli->err,"bigsurf-wifi: %s: %s (%s); nothing was changed\n",what,
                BSControlResultName(r->result),
            (!r->brokerEpoch && admissionHint(r->result))?admissionHint(r->result):hint(r->result));
        return BS_WIFI_EXIT_REFUSED;
    }
}

static void printSsid(FILE *f,const uint8_t *ssid,size_t length) {
    char text[BS_CONTROL_SSID_TEXT_MAX];
    BSControlFormatSsid(ssid,length,text,sizeof(text));
    fprintf(f,"\"%s\"",text);
}
static void printBssid(FILE *f,const uint8_t b[6]) {
    fprintf(f,"%02x:%02x:%02x:%02x:%02x:%02x",b[0],b[1],b[2],b[3],b[4],b[5]);
}
static void security(uint32_t bits,char *text,size_t capacity) {
    static const struct { uint32_t bit; const char *name; } names[]={
        {BS_CONTROL_SECURITY_OPEN,"open"},{BS_CONTROL_SECURITY_OWE,"owe"},{BS_CONTROL_SECURITY_WEP,"wep"},
        {BS_CONTROL_SECURITY_WPA1,"wpa"},{BS_CONTROL_SECURITY_WPA2,"wpa2"},{BS_CONTROL_SECURITY_SAE,"sae"},
        {BS_CONTROL_SECURITY_ENTERPRISE,"enterprise"},{BS_CONTROL_SECURITY_UNSUPPORTED_AKM,"unsupported"},
        {BS_CONTROL_SECURITY_UNKNOWN,"unknown"}};
    text[0]=0;
    for(size_t i=0;i<sizeof(names)/sizeof(names[0]);++i)if(bits&names[i].bit) {
        if(text[0])strlcat(text,"+",capacity);
        strlcat(text,names[i].name,capacity);
    }
    if(!text[0])strlcpy(text,"-",capacity);
}
static const struct BSControlProfile *findProfile(const struct BSControlReply *list,uint64_t handle) {
    for(uint32_t i=0;i<list->body.list.count;++i)
        if(list->body.list.entries[i].profileHandle==handle)return list->body.list.entries+i;
    return NULL;
}

/* ---------------- commands ---------------- */

static int cmdStatus(struct Cli *cli) {
    struct BSControlReply r;
    int rc=readCall(cli,BSControlClientStatus(cli->client,0,&r),&r,"status");
    if(rc)return rc;
    const __typeof__(r.body.status) *s=&r.body.status;
    FILE *o=cli->out;
    fprintf(o,"Service:       %s\n",PICK(serviceNames,s->serviceState));
    fprintf(o,"State:         %s",PICK(phaseNames,s->phase));
    if(s->phase==BS_CONTROL_PHASE_COMPLETED)fputs(s->portAuthorized?", port authorized":", port not authorized",o);
    fputs("\n",o);
    if(s->ssidLength || s->currentProfileHandle) {
        fputs("Network:       ",o);
        if(s->ssidLength)printSsid(o,s->ssid,s->ssidLength);else fputs("(unknown SSID)",o);
        if(s->currentProfileHandle)fprintf(o," [profile %016llx]",(unsigned long long)s->currentProfileHandle);
        fputs("\n",o);
    }
    if(s->targetProfileHandle && s->targetProfileHandle!=s->currentProfileHandle)
        fprintf(o,"Joining:       profile %016llx\n",(unsigned long long)s->targetProfileHandle);
    static const uint8_t none[6];
    if(memcmp(s->bssid,none,6)){fputs("BSSID:         ",o);printBssid(o,s->bssid);fputs("\n",o);}
    if(s->frequencyMHz)fprintf(o,"Frequency:     %u MHz\n",s->frequencyMHz);
    fprintf(o,"Radio:         %s",PICK(radioNames,s->radioState));
    if(s->requestedRadioState)fprintf(o," (requested %s)",PICK(radioNames,s->requestedRadioState));
    fputs("\n",o);
    fprintf(o,"Last error:    %s\n",PICK(errorNames,s->lastError));
    if(s->serviceState==BS_CONTROL_SERVICE_FAILED &&
       (s->lastError==BS_CONTROL_ERROR_DRIVER_LEASE_LOST || s->lastError==BS_CONTROL_ERROR_DRIVER_FAILED))
        fputs("Recovery:      the supplicant lost its WiFi driver lease; the broker restarts it at most once\n"
              "               per 10 minutes. `bigsurf-wifi connect HANDLE` or `bigsurf-wifi radio on`\n"
              "               starts it again now.\n",o);
    fprintf(o,"Observed:      supplicant %s, kernel %s\n",
            s->observationFlags&BS_CONTROL_OBSERVATION_SUPPLICANT_FRESH?"fresh":"unavailable",
            s->observationFlags&BS_CONTROL_OBSERVATION_KERNEL_FRESH?"fresh":"unavailable");
    fprintf(o,"Hidden SSIDs:  %s\n",s->hiddenProfilesSupported?"supported":"not supported");
    fprintf(o,"Radio control: %s\n",s->supportedOperations&(1ULL<<BS_CONTROL_RADIO)?"supported":"not supported");
    fprintf(o,"Broker:        epoch %016llx, store generation %llu\n",
            (unsigned long long)r.brokerEpoch,(unsigned long long)r.storeGeneration);
    fputs("Link state only; this is not an IP address or Internet check.\n",o);
    return BS_WIFI_EXIT_OK;
}
static int cmdList(struct Cli *cli) {
    struct BSControlReply list,status;
    int rc=readCall(cli,BSControlClientList(cli->client,0,&list),&list,"list");
    if(rc)return rc;
    uint64_t current=0,target=0;
    /* Markers are best effort; the list itself is already complete. */
    if(BSControlClientStatus(cli->client,list.brokerEpoch,&status)==BS_CONTROL_CLIENT_REPLY &&
       status.result==BS_CONTROL_OK && status.brokerEpoch==list.brokerEpoch) {
        current=status.body.status.currentProfileHandle;target=status.body.status.targetProfileHandle;
    }
    FILE *o=cli->out;
    if(!list.body.list.count){fputs("No saved networks.\n",o);return BS_WIFI_EXIT_OK;}
    fputs("  HANDLE            PRIORITY  MODE            HIDDEN  SSID\n",o);
    for(uint32_t i=0;i<list.body.list.count;++i) {
        const struct BSControlProfile *p=list.body.list.entries+i;
        char mark=p->profileHandle==current?'*':p->profileHandle==target?'>':' ';
        fprintf(o,"%c %016llx  %8d  %-14s  %-6s  ",mark,(unsigned long long)p->profileHandle,p->priority,
                BSControlModeName(p->mode),p->hidden?"yes":"no");
        printSsid(o,p->ssid,p->ssidLength);fputs("\n",o);
    }
    if(current || target)fputs("(* connected, > joining)\n",o);
    return BS_WIFI_EXIT_OK;
}
static void waitPoll(const struct Cli *cli) {
    unsigned ms=cli->env->pollIntervalMs?cli->env->pollIntervalMs:500;
    struct timespec t={ms/1000,(long)(ms%1000)*1000000L};
    while(nanosleep(&t,&t) && errno==EINTR){}
}
static int byRssi(const void *a,const void *b) {
    const struct BSControlBSS *x=a,*y=b;
    return x->rssiDbm<y->rssiDbm?1:x->rssiDbm>y->rssiDbm?-1:0;
}
static int cmdScan(struct Cli *cli,int cached) {
    struct BSControlReply r;
    int rc=readCall(cli,BSControlClientStatus(cli->client,0,&r),&r,"status");
    if(rc)return rc;
    const uint64_t epoch=r.brokerEpoch;
    int started=0;
    if(!cached) {
        int status=BSControlClientScan(cli->client,epoch,&r);
        if(status!=BS_CONTROL_CLIENT_REPLY)return transportExit(cli,status,"scan");
        if(r.result==BS_CONTROL_OK)started=1;
        else if(r.result==BS_CONTROL_BUSY)
            fputs("bigsurf-wifi: scan not started (busy); showing the latest results\n",cli->err);
        else if(r.result==BS_CONTROL_OUTCOME_UNKNOWN)
            fputs("bigsurf-wifi: scan request outcome unknown; showing the latest results\n",cli->err);
        else return report(cli,BS_CONTROL_CLIENT_REPLY,&r);
    }
    const unsigned limit=cli->env->pollLimit?cli->env->pollLimit:20;
    for(unsigned poll=0;;++poll) {
        rc=readCall(cli,BSControlClientScanResults(cli->client,epoch,0,0,&r),&r,"scan results");
        if(rc)return rc;
        if(!started || r.body.scan.state!=BS_CONTROL_SCAN_RUNNING || poll+1>=limit)break;
        waitPoll(cli);
    }
    struct BSControlBSS *all=calloc(BS_CONTROL_MAX_SCAN_SNAPSHOT,sizeof(*all));
    if(!all){fputs("bigsurf-wifi: out of memory\n",cli->err);return BS_WIFI_EXIT_REFUSED;}
    const uint64_t snapshot=r.body.scan.snapshotId;
    const uint32_t total=r.body.scan.totalCount,state=r.body.scan.state,flags=r.body.scan.flags,age=r.body.scan.ageMs;
    uint32_t have=0;
    for(;;) {
        memcpy(all+have,r.body.scan.entries,r.body.scan.count*sizeof(*all));have+=r.body.scan.count;
        if(r.body.scan.nextOffset==BS_CONTROL_SCAN_END)break;
        rc=readCall(cli,BSControlClientScanResults(cli->client,epoch,snapshot,r.body.scan.nextOffset,&r),&r,"scan results");
        if(rc){free(all);return rc;}
        if(r.body.scan.totalCount!=total){free(all);return transportExit(cli,BS_CONTROL_CLIENT_PROTOCOL,"scan results");}
    }
    qsort(all,have,sizeof(*all),byRssi);
    FILE *o=cli->out;
    fprintf(o,"%u networks (snapshot age %u ms)%s%s\n",have,age,flags&BS_CONTROL_SCAN_TRUNCATED?", truncated":"",
            state==BS_CONTROL_SCAN_RUNNING?", scan still running":state==BS_CONTROL_SCAN_FAILED?", last scan failed":"");
    if(have)fputs("BSSID              FREQ  RSSI  SECURITY         SSID\n",o);
    for(uint32_t i=0;i<have;++i) {
        char sec[96];security(all[i].securityBits,sec,sizeof(sec));
        printBssid(o,all[i].bssid);
        fprintf(o,"  %4u  %4d  %-15s  ",all[i].frequencyMHz,all[i].rssiDbm,sec);
        if(all[i].ssidLength)printSsid(o,all[i].ssid,all[i].ssidLength);else fputs("(hidden)",o);
        if(all[i].mlFlags&BS_BSS_ML) {
            fputs("  MLD ",o);printBssid(o,all[i].mld);
            fprintf(o,"  link %u  EHT %s  RSN %s",all[i].linkId,
                    all[i].mlFlags&BS_BSS_EHT?"yes":"no",all[i].mlFlags&BS_BSS_RSN?"yes":"no");
            if(all[i].mlFlags&BS_BSS_EML)fprintf(o,"  EML 0x%04x",all[i].eml);
        }
        fputs("\n",o);
    }
    free(all);
    return BS_WIFI_EXIT_OK;
}
static int listFor(struct Cli *cli,struct BSControlReply *list) {
    return readCall(cli,BSControlClientList(cli->client,0,list),list,"list");
}
static int missing(struct Cli *cli,uint64_t handle) {
    fprintf(cli->err,"bigsurf-wifi: no saved network has handle %016llx in the current broker session; "
            "run `bigsurf-wifi list`\n",(unsigned long long)handle);
    return BS_WIFI_EXIT_REFUSED;
}
static int cmdConnect(struct Cli *cli,uint64_t handle) {
    struct BSControlReply list,r;
    int rc=listFor(cli,&list);if(rc)return rc;
    const struct BSControlProfile *p=findProfile(&list,handle);
    if(!p)return missing(cli,handle);
    fputs("Joining ",cli->out);printSsid(cli->out,p->ssid,p->ssidLength);fputs("\n",cli->out);
    rc=report(cli,BSControlClientConnect(cli->client,list.brokerEpoch,list.storeGeneration,handle,&r),&r);
    if(!rc)fputs("Check progress with `bigsurf-wifi status`.\n",cli->out);
    return rc;
}
static int cmdSimple(struct Cli *cli,uint32_t op,uint32_t state) {
    struct BSControlReply r;
    int rc=readCall(cli,BSControlClientStatus(cli->client,0,&r),&r,"status");
    if(rc)return rc;
    const uint64_t epoch=r.brokerEpoch;
    int status=op==BS_CONTROL_DISCONNECT?BSControlClientDisconnect(cli->client,epoch,&r):
        BSControlClientRadio(cli->client,epoch,state,&r);
    return report(cli,status,&r);
}
static int cmdForget(struct Cli *cli,uint64_t handle) {
    struct BSControlReply list,r;
    int rc=listFor(cli,&list);if(rc)return rc;
    const struct BSControlProfile *p=findProfile(&list,handle);
    if(!p)return missing(cli,handle);
    fputs("Forgetting ",cli->out);printSsid(cli->out,p->ssid,p->ssidLength);fputs("\n",cli->out);
    return report(cli,BSControlClientForget(cli->client,list.brokerEpoch,list.storeGeneration,handle,&r),&r);
}
static int cmdPriority(struct Cli *cli,uint64_t handle,int32_t priority) {
    struct BSControlReply list,r;
    int rc=listFor(cli,&list);if(rc)return rc;
    if(!findProfile(&list,handle))return missing(cli,handle);
    return report(cli,BSControlClientSetPriority(cli->client,list.brokerEpoch,list.storeGeneration,handle,
                                                 priority,&r),&r);
}
static int cmdReplaceSecret(struct Cli *cli,uint64_t handle) {
    struct BSControlReply list,r;
    int rc=listFor(cli,&list);if(rc)return rc;
    const struct BSControlProfile *p=findProfile(&list,handle);
    if(!p)return missing(cli,handle);
    if(p->mode==BS_CONTROL_MODE_OPEN) {
        fputs("bigsurf-wifi: open networks have no password\n",cli->err);return BS_WIFI_EXIT_REFUSED;
    }
    uint32_t mode=p->mode;
    char text[BS_CONTROL_SSID_TEXT_MAX],prompt[BS_CONTROL_SSID_TEXT_MAX+32];
    BSControlFormatSsid(p->ssid,p->ssidLength,text,sizeof(text));
    snprintf(prompt,sizeof(prompt),"New password for \"%s\": ",text);
    uint8_t secret[BS_SECRET_MAX];size_t length=0;
    if(readSecret(cli,prompt,1,secret,&length))return BS_WIFI_EXIT_REFUSED;
    if(!secretAcceptable(cli,mode,secret,length)){BSSecretClear(secret,sizeof(secret));return BS_WIFI_EXIT_REFUSED;}
    int status=BSControlClientReplaceSecret(cli->client,list.brokerEpoch,list.storeGeneration,handle,mode,
                                            secret,length,&r);
    BSSecretClear(secret,sizeof(secret));
    return report(cli,status,&r);
}
struct SaveArguments {
    uint32_t hidden, mode, ssidLength;
    int32_t priority;
    uint64_t replace;
    uint8_t ssid[BS_CONTROL_MAX_SSID];
};
/* Parsed completely before any connection is made. */
static int parseSave(struct Cli *cli,int argc,char **argv,struct SaveArguments *a) {
    memset(a,0,sizeof(*a));
    int hex=0;const char *positional[2];int count=0;
    for(int i=0;i<argc;++i) {
        if(!strcmp(argv[i],"--hex"))hex=1;
        else if(!strcmp(argv[i],"--hidden"))a->hidden=1;
        else if(!strcmp(argv[i],"--priority")) {
            if(++i==argc || parsePriority(argv[i],&a->priority))return usageError(cli,"--priority needs -999..999");
        } else if(!strcmp(argv[i],"--replace")) {
            if(++i==argc || parseHandle(argv[i],&a->replace))return usageError(cli,"--replace needs a profile handle");
        } else if(!strcmp(argv[i],"--")) {
            for(++i;i<argc;++i){if(count==2)return usageError(cli,"save takes SSID and MODE");positional[count++]=argv[i];}
        } else if(argv[i][0]=='-' && argv[i][1])return usageError(cli,"unknown save option");
        else {
            if(count==2)return usageError(cli,"save takes SSID and MODE");
            positional[count++]=argv[i];
        }
    }
    if(count!=2)return usageError(cli,"save takes SSID and MODE");
    if(parseSsid(positional[0],hex,a->ssid,&a->ssidLength))
        return usageError(cli,hex?"SSID must be 2-64 hex digits":"SSID must be 1-32 bytes");
    if(BSControlModeParse(positional[1],&a->mode))return usageError(cli,"unknown MODE");
    return 0;
}
static int cmdSave(struct Cli *cli,const struct SaveArguments *a) {
    const uint8_t *ssid=a->ssid;const uint32_t ssidLength=a->ssidLength,mode=a->mode;
    const uint64_t replace=a->replace;
    struct BSControlReply list,r;
    int rc=listFor(cli,&list);if(rc)return rc;
    for(uint32_t i=0;i<list.body.list.count;++i) {
        const struct BSControlProfile *p=list.body.list.entries+i;
        if(p->ssidLength==ssidLength && !memcmp(p->ssid,ssid,ssidLength) && p->profileHandle!=replace) {
            fprintf(cli->err,"bigsurf-wifi: this SSID is already saved as profile %016llx; use "
                    "`save --replace %016llx ...` or `replace-secret %016llx`\n",
                    (unsigned long long)p->profileHandle,(unsigned long long)p->profileHandle,
                    (unsigned long long)p->profileHandle);
            return BS_WIFI_EXIT_REFUSED;
        }
    }
    if(replace && !findProfile(&list,replace))return missing(cli,replace);
    if(!replace && list.body.list.count>=BS_CONTROL_MAX_PROFILES) {
        fputs("bigsurf-wifi: at most 32 networks can be saved; forget one first\n",cli->err);
        return BS_WIFI_EXIT_REFUSED;
    }
    uint8_t secret[BS_SECRET_MAX];size_t length=0;
    if(mode!=BS_CONTROL_MODE_OPEN) {
        char text[BS_CONTROL_SSID_TEXT_MAX],prompt[BS_CONTROL_SSID_TEXT_MAX+32];
        BSControlFormatSsid(ssid,ssidLength,text,sizeof(text));
        snprintf(prompt,sizeof(prompt),"Password for \"%s\": ",text);
        if(readSecret(cli,prompt,1,secret,&length))return BS_WIFI_EXIT_REFUSED;
        if(!secretAcceptable(cli,mode,secret,length)){BSSecretClear(secret,sizeof(secret));return BS_WIFI_EXIT_REFUSED;}
    }
    struct BSControlClientProfile profile={replace,mode,a->hidden,a->priority,ssidLength,ssid};
    int status=BSControlClientSave(cli->client,list.brokerEpoch,list.storeGeneration,&profile,secret,length,&r);
    BSSecretClear(secret,sizeof(secret));
    rc=report(cli,status,&r);
    const uint32_t d=r.body.mutation.disposition;
    if(status==BS_CONTROL_CLIENT_REPLY && (d==BS_CONTROL_COMMITTED_APPLIED || d==BS_CONTROL_COMMITTED_NOT_APPLIED))
        fprintf(cli->out,"Profile %016llx, store generation %llu\n",(unsigned long long)r.body.mutation.profileHandle,
                (unsigned long long)r.storeGeneration);
    return rc;
}

int BSWifiCliRun(int argc,char **argv,const struct BSWifiCliEnvironment *env) {
    if(!env || !env->out || !env->err || !env->connect)return BS_WIFI_EXIT_USAGE;
    struct Cli cli={env,env->out,env->err,NULL};
    if(argc<2){fputs("bigsurf-wifi: missing command\n",env->err);usage(env->err);return BS_WIFI_EXIT_USAGE;}
    const char *command=argv[1];
    if(!strcmp(command,"--help") || !strcmp(command,"help") || !strcmp(command,"-h")) {
        usage(env->out);return BS_WIFI_EXIT_OK;
    }
    int rest=argc-2;char **args=argv+2;
    uint64_t handle=0;int32_t priority=0;uint32_t radio=0;int cached=0;
    struct SaveArguments save;memset(&save,0,sizeof(save));
    enum { STATUS, LIST, SCAN, CONNECT, DISCONNECT, RADIO, SAVE, REPLACE, FORGET, PRIORITY } which=STATUS;
    if(!strcmp(command,"status") && !rest)which=STATUS;
    else if(!strcmp(command,"list") && !rest)which=LIST;
    else if(!strcmp(command,"scan") && (!rest || (rest==1 && !strcmp(args[0],"--cached")))){which=SCAN;cached=rest==1;}
    else if(!strcmp(command,"disconnect") && !rest)which=DISCONNECT;
    else if(!strcmp(command,"radio") && rest==1 && (!strcmp(args[0],"on") || !strcmp(args[0],"off"))) {
        which=RADIO;radio=!strcmp(args[0],"on")?BS_CONTROL_RADIO_ON:BS_CONTROL_RADIO_OFF;
    } else if((!strcmp(command,"connect") || !strcmp(command,"forget") || !strcmp(command,"replace-secret")) && rest==1) {
        if(parseHandle(args[0],&handle))return usageError(&cli,"HANDLE must be 1-16 hex digits, as shown by `list`");
        which=command[0]=='c'?CONNECT:command[0]=='f'?FORGET:REPLACE;
    } else if(!strcmp(command,"priority") && rest==2) {
        if(parseHandle(args[0],&handle))return usageError(&cli,"HANDLE must be 1-16 hex digits, as shown by `list`");
        if(parsePriority(args[1],&priority))return usageError(&cli,"priority must be -999..999");
        which=PRIORITY;
    } else if(!strcmp(command,"save")) {
        int rc=parseSave(&cli,rest,args,&save);
        if(rc)return rc;
        which=SAVE;
    }
    else {fputs("bigsurf-wifi: unknown command or wrong arguments\n",env->err);usage(env->err);return BS_WIFI_EXIT_USAGE;}
    cli.client=env->connect(env->context);
    if(!cli.client) {
        fputs("bigsurf-wifi: could not create a broker connection; nothing was changed\n",env->err);
        return BS_WIFI_EXIT_UNAVAILABLE;
    }
    int rc;
    switch(which) {
    case STATUS: rc=cmdStatus(&cli);break;
    case LIST: rc=cmdList(&cli);break;
    case SCAN: rc=cmdScan(&cli,cached);break;
    case CONNECT: rc=cmdConnect(&cli,handle);break;
    case DISCONNECT: rc=cmdSimple(&cli,BS_CONTROL_DISCONNECT,0);break;
    case RADIO: rc=cmdSimple(&cli,BS_CONTROL_RADIO,radio);break;
    case SAVE: rc=cmdSave(&cli,&save);break;
    case REPLACE: rc=cmdReplaceSecret(&cli,handle);break;
    case FORGET: rc=cmdForget(&cli,handle);break;
    default: rc=cmdPriority(&cli,handle,priority);break;
    }
    BSControlClientDestroy(cli.client);
    fflush(env->out);fflush(env->err);
    return rc;
}

#ifndef BS_WIFI_CLI_NO_MAIN
static BSControlClient *productionConnect(void *context) {
    (void)context;return BSControlClientCreate(NULL);
}
int main(int argc,char **argv) {
    /* Passwords pass through this process: never write them to a core file. */
    struct rlimit cores={0,0};
    if(setrlimit(RLIMIT_CORE,&cores)){fputs("bigsurf-wifi: could not disable core dumps\n",stderr);return 1;}
    struct BSWifiCliEnvironment env={stdout,stderr,STDIN_FILENO,productionConnect,NULL,0,0};
    return BSWifiCliRun(argc,argv,&env);
}
#endif
