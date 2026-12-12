/* SPDX-License-Identifier: BSD-3-Clause */
#include "../ServiceConfig.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
static void check(int yes,const char *why) {
    ++checks;if(!yes){fprintf(stderr,"FAIL %s\n",why);exit(1);}
}
static void parseBad(const char *text) {
    struct BSProfileDocument d;memset(&d,0x55,sizeof(d));
    check(BSProfileParse(text,strlen(text),&d)<0,"invalid format rejected");
    struct BSProfileDocument empty;memset(&empty,0,sizeof(empty));
    check(!memcmp(&d,&empty,sizeof(d)),"failed parse exposes no partial document");
}
static const char *block(const char *config,const char *id,char *out,size_t capacity) {
    char marker[96];snprintf(marker,sizeof(marker),"id_str=\"%s\"",id);
    const char *start=strstr(config,marker),*end=start?strchr(start,'}'):NULL;
    if(!start || !end || (size_t)(end-start)>=capacity)return NULL;
    memcpy(out,start,(size_t)(end-start));out[end-start]=0;return out;
}
/* 802.1X documents: one profile per method, the generated network blocks,
 * the v3 round trip, and the combinations the store refuses. */
static void testEnterprise(void) {
    static struct BSProfileDocument d,round;static char text[BS_PROFILE_METADATA_MAX+1],config[BS_SERVICE_CONFIG_MAX];
    char one[2048];size_t length;
    const char *v3="bigsurf-profiles 3 4\n"
        "profile p-peap eap-wpa2 70656170 0 5 c-peap\n"
        "eap p-peap peap mschapv2 file 616c69636540636f7270 616e6f6e796d6f7573 radius.corp.example\n"
        "profile p-ttls eap-wpa3 74746c73 0 4 c-ttls\n"
        "eap p-ttls ttls pap system 626f62 - wifi.uni.example\n"
        "profile p-tls eap-wpa2 746c73 1 3 c-tls\n"
        "eap p-tls tls - file 6465766963652d3432 - -\n"
        "profile p-open eap-wpa2 6e6f6e65 0 2 c-none\n"
        "eap p-open peap mschapv2 none 6775657374 - -\n"
        "profile home wpa2 686f6d65 0 1 c-home\n";
    check(!BSProfileParse(v3,strlen(v3),&d) && d.count==5 && d.generation==4,"v3 enterprise document parses");
    check(d.entries[0].enterprise.method==BS_EAP_PEAP && !strcmp(d.entries[0].enterprise.identity,"alice@corp") &&
          !strcmp(d.entries[0].enterprise.anonymous,"anonymous") && !strcmp(d.entries[0].enterprise.serverName,"radius.corp.example"),
          "enterprise text fields decode");
    check(!BSProfileSerialize(&d,text,sizeof(text),&length) && !strcmp(text,v3),"v3 serialization is canonical");
    check(!BSProfileRender(&d,"/private/service",0,config,sizeof(config)),"enterprise profiles render");
    check(block(config,"p-peap",one,sizeof(one)) && strstr(one," key_mgmt=WPA-EAP WPA-EAP-SHA256 FT-EAP\n") &&
          strstr(one," ieee80211w=1\n") && strstr(one," eap=PEAP\n") && strstr(one," identity=616c69636540636f7270\n") &&
          strstr(one," anonymous_identity=616e6f6e796d6f7573\n") && strstr(one," password=ext:c-peap\n") &&
          strstr(one," phase2=\"auth=MSCHAPV2\"\n") && strstr(one," ca_cert=\"/private/service/credentials/c-peap-ca\"\n") &&
          strstr(one," domain_suffix_match=\"radius.corp.example\"\n") && strstr(one," proactive_key_caching=1\n") &&
          !strstr(one,"psk=") && !strstr(one,"private_key"),"PEAP/MSCHAPv2 block");
    check(block(config,"p-ttls",one,sizeof(one)) && strstr(one," eap=TTLS\n") && strstr(one," ieee80211w=2\n") &&
          strstr(one," phase2=\"auth=PAP\"\n") && strstr(one," ca_cert=\"/etc/ssl/cert.pem\"\n") &&
          strstr(one," domain_suffix_match=\"wifi.uni.example\"\n") && !strstr(one,"anonymous_identity"),"TTLS/PAP block, system roots");
    check(block(config,"p-tls",one,sizeof(one)) && strstr(one," eap=TLS\n") && strstr(one," scan_ssid=1\n") &&
          strstr(one," private_key=\"/private/service/credentials/c-tls-key\"\n") &&
          strstr(one," private_key_passwd=\"ext:c-tls\"\n") && !strstr(one,"password=ext") && !strstr(one,"phase2") &&
          strstr(one," ca_cert=\"/private/service/credentials/c-tls-ca\"\n") && !strstr(one,"domain_suffix_match"),
          "EAP-TLS block with client identity");
    check(block(config,"p-open",one,sizeof(one)) && !strstr(one,"ca_cert") && !strstr(one,"domain_"),
          "explicit no-validation renders no trust anchor");
    check(block(config,"home",one,sizeof(one)) && strstr(one,"psk=ext:c-home") && !strstr(one,"eap="),"personal block unchanged");
    /* Refusals. */
    parseBad("bigsurf-profiles 2 4\nprofile p-peap eap-wpa2 70656170 0 5 c-peap\neap p-peap peap mschapv2 file 61 - -\n");
    parseBad("bigsurf-profiles 3 4\nprofile p-peap eap-wpa2 70656170 0 5 c-peap\n"); /* no eap line */
    parseBad("bigsurf-profiles 3 4\nprofile p-peap eap-wpa2 70656170 0 5 c-peap\neap p-peap peap mschapv2 system 61 - -\n");
    parseBad("bigsurf-profiles 3 4\nprofile p-peap eap-wpa2 70656170 0 5 c-peap\neap p-peap ttls pap none 61 - -\n");
    parseBad("bigsurf-profiles 3 4\nprofile p-peap eap-wpa2 70656170 0 5 c-peap\neap p-peap peap pap file 61 - -\n");
    parseBad("bigsurf-profiles 3 4\nprofile p-peap eap-wpa2 70656170 0 5 c-peap\neap p-peap tls mschapv2 file 61 - -\n");
    parseBad("bigsurf-profiles 3 4\nprofile p-peap eap-wpa2 70656170 0 5 c-peap\neap p-peap peap mschapv2 file 610a62 - -\n");
    parseBad("bigsurf-profiles 3 4\nprofile p-peap eap-wpa2 70656170 0 5 c-peap\neap p-peap peap mschapv2 file 61 - bad..name\n");
    parseBad("bigsurf-profiles 3 4\nprofile home wpa2 686f6d65 0 1 c-home\neap home peap mschapv2 file 61 - -\n");
    parseBad("bigsurf-profiles 3 4\nprofile p-peap eap-wpa2 70656170 0 5 c-peap\neap p-peap peap mschapv2 file 61 - -\neap p-peap peap mschapv2 file 61 - -\n");
    parseBad("network legacy eap-wpa2 61 0 1\n");
    /* A document without enterprise profiles keeps writing v2. */
    const char *v2="bigsurf-profiles 3 9\nprofile home wpa2 686f6d65 0 1 c-home\n";
    check(!BSProfileParse(v2,strlen(v2),&round) && !BSProfileSerialize(&round,text,sizeof(text),&length) &&
          !strncmp(text,"bigsurf-profiles 2 9\n",21),"personal-only stores stay readable by older packages");
    /* Field bounds: 32 enterprise profiles at their limits fit both buffers. */
    memset(&round,0,sizeof(round));round.generation=1;round.count=BS_SERVICE_NETWORKS;
    for(unsigned i=0;i<BS_SERVICE_NETWORKS;++i) {
        struct BSSavedProfile *s=round.entries+i;
        snprintf(s->network.id,sizeof(s->network.id),"p-%062u",i);
        for(unsigned j=0;j<64;++j)s->network.ssid[j]="0123456789abcdef"[(i+j)%16];
        snprintf(s->network.ssid,3,"%02x",i);s->network.ssid[2]='a';
        s->network.mode=BS_PROFILE_MODE_EAP_WPA3;s->network.priority=-999;s->network.hidden=1;
        snprintf(s->credentialId,sizeof(s->credentialId),"c-%058u",i);
        s->enterprise.method=BS_EAP_TLS;s->enterprise.ca=BS_EAP_CA_FILE;
        memset(s->enterprise.identity,'i',BS_ENTERPRISE_TEXT_MAX);
        memset(s->enterprise.serverName,'n',BS_ENTERPRISE_TEXT_MAX);
    }
    check(!BSProfileDocumentValid(&round),"bound document valid");
    check(!BSProfileSerialize(&round,text,sizeof(text),&length) && !BSProfileParse(text,length,&d) &&
          !memcmp(&d,&round,sizeof(d)),"bound document round trips");
    check(!BSProfileRender(&round,"/private/var/db/bigsurf-wifi-service-root-x",0,config,sizeof(config)),"bound document renders");
    round.entries[0].enterprise.identity[0]=0x1f;check(BSProfileDocumentValid(&round)<0,"control byte in identity refused");
    round.entries[0].enterprise.identity[0]='i';round.entries[1].network.mode=BS_PROFILE_MODE_EAP_WPA3+1;
    check(BSProfileDocumentValid(&round)<0,"unknown mode refused");
    round.entries[1].network.mode=1;check(BSProfileDocumentValid(&round)<0,"personal profile with 802.1X fields refused");
}
int main(void) {
    testEnterprise();
    struct BSProfileDocument d,round;char text[BS_PROFILE_METADATA_MAX+1],config[BS_SERVICE_CONFIG_MAX];size_t length;
    const char *empty="bigsurf-profiles 2 1\n";
    check(!BSProfileParse(empty,strlen(empty),&d) && !d.count && !d.legacy && d.generation==1,"explicit zero-profile store");
    check(!BSProfileSerialize(&d,text,sizeof(text),&length) && length==strlen(empty) && !strcmp(text,empty),"empty canonical serialization");
    check(!BSProfileRender(&d,"/private/service",1,config,sizeof(config)) && strstr(config,"update_config=0\n") && !strstr(config,"network={"),"empty store renders usable globals-only config");
    struct BSServiceProfiles old;
    check(BSServiceParse("",0,&old)<0,"legacy empty parser behavior unchanged");
    memset(&old,0,sizeof(old));check(BSServiceRender(&old,"/private/service",config,sizeof(config))<0,"legacy empty renderer behavior unchanged");
    const char *legacy="# prior format\nnetwork stable wpa2 00FF225C 1 -3\nnetwork plain open 61 0 1\n";
    check(!BSProfileParse(legacy,strlen(legacy),&d) && d.legacy && !d.generation && d.count==2,"legacy migration input accepted");
    check(!strcmp(d.entries[0].network.id,"stable") && !strcmp(d.entries[0].credentialId,"stable") &&
          !strcmp(d.entries[0].network.ssid,"00ff225c") && !d.entries[1].credentialId[0],"migration retains old secret filenames and exact SSID bytes");
    check(BSProfileSerialize(&d,text,sizeof(text),&length)<0 && !length && !text[0],"legacy requires explicit generation before serialization");
    d.legacy=0;d.generation=1;
    check(!BSProfileSerialize(&d,text,sizeof(text),&length) && !BSProfileParse(text,length,&round) && !memcmp(&d,&round,sizeof(d)),"migration canonical roundtrip");
    strcpy(d.entries[0].credentialId,"revision-new");
    check(!BSProfileRender(&d,"/private/service",1,config,sizeof(config)) && strstr(config,"id_str=\"stable\"\n") &&
          strstr(config,"psk=ext:revision-new\n") && strstr(config,"disabled=1\n"),"stable identity differs from credential revision and activation is gated");
    check(!BSProfileRender(&d,"/private/service",0,config,sizeof(config)) && !strstr(config,"disabled=1\n"),"optional legacy activation rendering");
    d.generation=UINT64_MAX;
    check(!BSProfileSerialize(&d,text,sizeof(text),&length) && !BSProfileParse(text,length,&round) && round.generation==UINT64_MAX,"maximum generation exact roundtrip");
    const char *bad[]={"", "# comments only\n", "bigsurf-profiles 1 1\n", "bigsurf-profiles 2 0\n", "bigsurf-profiles 2 -1\n",
        "bigsurf-profiles 2 +1\n", "bigsurf-profiles 2 18446744073709551616\n", "bigsurf-profiles 2 1x\n",
        "bigsurf-profiles 2 1 extra\n", "bigsurf-profiles 2 1\nbigsurf-profiles 2 2\n",
        "bigsurf-profiles 2 1\nnetwork a open 61 0 1\n", "network a open 61 0 1\nbigsurf-profiles 2 1\n",
        "bigsurf-profiles 2 1\nprofile a open 61 0 0 credential\n", "bigsurf-profiles 2 1\nprofile a wpa2 61 0 0 ../bad\n",
        "bigsurf-profiles 2 1\nprofile ../a open 61 0 0 -\n", "bigsurf-profiles 2 1\nprofile a unknown 61 0 0 c\n",
        "bigsurf-profiles 2 1\nprofile a open 0 0 0 -\n", "bigsurf-profiles 2 1\nprofile a open zz 0 0 -\n",
        "bigsurf-profiles 2 1\nprofile a open 61 2 0 -\n", "bigsurf-profiles 2 1\nprofile a open 61 0 1000 -\n",
        "bigsurf-profiles 2 1\nprofile a open 61 0 +1 -\n", "bigsurf-profiles 2 1\nprofile a open 61 0 - -\n",
        "bigsurf-profiles 2 1\nprofile a open 61 0 0\n", "bigsurf-profiles 2 1\nprofile a open 61 0 0 - extra\n",
        "bigsurf-profiles 2 1\nprofile a open 61 0 0 -\nprofile a open 62 0 0 -\n",
        "bigsurf-profiles 2 1\nprofile a open FF 0 0 -\nprofile b open ff 0 0 -\n",
        "bigsurf-profiles 2 1\nprofile a wpa2 61 0 0 same\nprofile b wpa2 62 0 0 same\n",
        "bigsurf-profiles 2 1\nprofile a wpa2 61 0 0 Home\nprofile b wpa2 62 0 0 home\n",
        "network Home wpa2 61 0 0\nnetwork home wpa2 62 0 0\n",NULL};
    for(unsigned i=0;bad[i];++i)parseBad(bad[i]);
    const char *separate="bigsurf-profiles 2 1\nprofile Home wpa2 61 0 0 first\nprofile home wpa2 62 0 0 second\n";
    check(!BSProfileParse(separate,strlen(separate),&d) && d.count==2,"v2 stable id_str remains case-sensitive with distinct credential files");
    strcpy(d.entries[1].credentialId,"FIRST");
    check(BSProfileDocumentValid(&d)<0 && BSProfileSerialize(&d,text,sizeof(text),&length)<0 &&
          BSProfileRender(&d,"/private/service",1,config,sizeof(config))<0,"structured credential aliases rejected by validation, serialization and rendering");
    check(BSProfileCredentialIdEqual("Home","hOME") && !BSProfileCredentialIdEqual("Home","Other") &&
          !BSProfileCredentialIdEqual(NULL,"Home") && !BSProfileCredentialIdEqual("../Home","../Home"),"credential filename comparison is explicit validated ASCII folding");
    char unterminated[65];memset(unterminated,'A',sizeof(unterminated));
    check(!BSProfileCredentialIdEqual(unterminated,unterminated),"unterminated credential IDs fail comparison safely");
    const char nul[]="bigsurf-profiles 2 1\n\0suffix";
    check(BSProfileParse(nul,sizeof(nul)-1,&d)<0,"embedded NUL metadata rejected");
    check(BSProfileParse(NULL,1,&d)<0 && BSProfileParse(empty,strlen(empty),NULL)<0,"null input/output rejected");
    char huge[BS_PROFILE_METADATA_MAX+1];memset(huge,'x',sizeof(huge));
    check(BSProfileParse(huge,sizeof(huge),&d)<0,"oversize metadata rejected");
    memset(&d,0,sizeof(d));d.generation=1;d.count=32;
    for(unsigned i=0;i<d.count;++i) {
        struct BSSavedProfile *p=d.entries+i;
        memset(p->network.id,'i',64);snprintf(p->network.id,4,"%03u",i);p->network.id[3]='i';
        memset(p->credentialId,'c',64);snprintf(p->credentialId,4,"%03u",i);p->credentialId[3]='c';
        memset(p->network.ssid,'f',64);snprintf(p->network.ssid,3,"%02x",i);p->network.ssid[2]='f';
        p->network.mode=i%5+1;p->network.hidden=i&1;p->network.priority=i&1?-999:999;
    }
    check(!BSProfileSerialize(&d,text,sizeof(text),&length) && length<=BS_PROFILE_METADATA_MAX &&
          !BSProfileParse(text,length,&round) && round.count==32 && !memcmp(&d,&round,sizeof(d)),"32 maximum-width profiles fit bounded metadata and preserve binary SSIDs");
    size_t n=strlen(text);strcpy(text+n,"profile overflow open 00 0 0 -\n");
    check(BSProfileParse(text,strlen(text),&round)<0,"33rd profile rejected");
    check(BSProfileSerialize(&d,text,8,&length)<0 && !text[0] && !length,"serializer truncation clears output");
    check(BSProfileRender(&d,"/private/service",1,config,8)<0 && !config[0],"config truncation clears output");
    check(BSProfileRender(&d,"/private/service",2,config,sizeof(config))<0,"invalid activation flag rejected");
    /* Broker join policy rendering. */
    char automatic[BS_SERVICE_CONFIG_MAX],reference[BS_SERVICE_CONFIG_MAX];
    check(!BSProfileRenderJoin(&d,"/private/service",BS_PROFILE_JOIN_AUTOMATIC,NULL,automatic,sizeof(automatic)) &&
          !BSProfileRender(&d,"/private/service",0,reference,sizeof(reference)) && !strcmp(automatic,reference) &&
          !strstr(automatic,"disabled=1"),"automatic join equals enabled reference rendering");
    check(!BSProfileRenderJoin(&d,"/private/service",BS_PROFILE_JOIN_NONE,NULL,config,sizeof(config)) &&
          !BSProfileRender(&d,"/private/service",1,reference,sizeof(reference)) && !strcmp(config,reference),
          "no-join rendering equals all-disabled rendering");
    check(!BSProfileRenderJoin(&d,"/private/service",BS_PROFILE_JOIN_SELECTED,d.entries[5].network.id,config,sizeof(config)),
          "selected rendering accepts an existing profile");
    unsigned disabled=0;for(const char *q=config;(q=strstr(q,"disabled=1"));++q)++disabled;
    char marker[96];snprintf(marker,sizeof(marker),"id_str=\"%s\"",d.entries[5].network.id);
    const char *selected=strstr(config,marker),*end=selected?strchr(selected,'}'):NULL,*flag=selected?strstr(selected,"disabled=1"):NULL;
    check(disabled==31 && selected && end && (!flag || flag>end),"only the selected profile is enabled");
    check(BSProfileRenderJoin(&d,"/private/service",BS_PROFILE_JOIN_SELECTED,"missing",config,sizeof(config))<0 && !config[0] &&
          BSProfileRenderJoin(&d,"/private/service",BS_PROFILE_JOIN_SELECTED,NULL,config,sizeof(config))<0 &&
          BSProfileRenderJoin(&d,"/private/service",BS_PROFILE_JOIN_NONE,d.entries[0].network.id,config,sizeof(config))<0 &&
          BSProfileRenderJoin(&d,"/private/service",3,NULL,config,sizeof(config))<0,"invalid join policies rejected");
    memset(d.entries[0].network.id,'x',sizeof(d.entries[0].network.id));
    check(BSProfileDocumentValid(&d)<0,"unterminated structured ID rejected without overread");
    printf("PASS ProfileFormatTests checks=%u\n",checks);return 0;
}
