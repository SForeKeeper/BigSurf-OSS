/* SPDX-License-Identifier: BSD-3-Clause */
#include "ServiceConfig.h"
#include "SecretStore.h"
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <ctype.h>
static int idvalid(const char *id) {
    size_t n=strlen(id);if(!n || n>64)return 0;
    for(size_t i=0;i<n;++i)if(!((id[i]>='a' && id[i]<='z') || (id[i]>='A' && id[i]<='Z') ||
        (id[i]>='0' && id[i]<='9') || id[i]=='-' || id[i]=='_'))return 0;
    return 1;
}
int BSServiceRootValid(const char *root) {
    /* Darwin sockaddr_un.sun_path is 104 bytes, including terminating NUL.
     * Reserve runtime/control/ plus a 15-byte interface name. */
    if(!root || root[0]!='/' || strlen(root)>104-1-17-15)return 0;
    for(const char *p=root;*p;++p)if((unsigned char)*p<32 || (unsigned char)*p>=127 ||
        *p=='#' || *p=='"' || *p=='\\')return 0;
    return 1;
}
int BSServiceInterfaceValid(const char *name) {
    if(!name || strncmp(name,"en",2) || !name[2] || strlen(name)>15)return 0;
    for(const char *p=name+2;*p;++p)if(*p<'0' || *p>'9')return 0;
    return 1;
}
int BSServiceValidateCredential(unsigned mode,const unsigned char *bytes,size_t length) {
    if(mode>5)return -1;
    if(!mode)return length?-1:0;
    if(!bytes || !length || length>BS_SECRET_MAX || memchr(bytes,0,length))return -1;
    if(mode==1 && length==64) {
        for(size_t i=0;i<length;++i)if(!((bytes[i]>='0' && bytes[i]<='9') ||
            (bytes[i]>='a' && bytes[i]<='f') || (bytes[i]>='A' && bytes[i]<='F')))return -1;
    } else if((mode==1 || mode==3 || mode==5) && (length<8 || length>63))return -1;
    return 0;
}
int BSServiceParse(const char *text,size_t length,struct BSServiceProfiles *profiles) {
    if(!profiles)return -1;memset(profiles,0,sizeof(*profiles));
    if(!text || !length || length>8192 || memchr(text,0,length))return -1;
    size_t position=0;
    while(position<length) {
        size_t start=position;while(position<length && text[position]!='\n')++position;
        size_t size=position-start;if(position<length)++position;
        if(size>255)return -1;
        char line[256];memcpy(line,text+start,size);line[size]=0;
        char *save=NULL,*token=strtok_r(line," \t\r",&save);
        if(!token || token[0]=='#')continue;
        if(strcmp(token,"network") || profiles->count==BS_SERVICE_NETWORKS)return -1;
        char *fields[5];for(unsigned i=0;i<5;++i){fields[i]=strtok_r(NULL," \t\r",&save);if(!fields[i])return -1;}
        if(strtok_r(NULL," \t\r",&save) || !idvalid(fields[0]))return -1;
        struct BSServiceProfile *p=profiles->entries+profiles->count;
        const char *modes[]={"open","wpa2","sae","transition","sae-h2e","transition-h2e"};
        for(p->mode=0;p->mode<6 && strcmp(fields[1],modes[p->mode]);++p->mode){}
        size_t ssid=strlen(fields[2]);if(p->mode==6 || !ssid || ssid>64 || (ssid&1))return -1;
        for(size_t i=0;i<ssid;++i) {
            unsigned char c=(unsigned char)fields[2][i];if(!isxdigit(c))return -1;p->ssid[i]=(char)tolower(c);
        }
        if(strcmp(fields[3],"0") && strcmp(fields[3],"1"))return -1;
        p->hidden=(unsigned)(fields[3][0]-'0');
        const char *number=fields[4];if(*number=='-')++number;if(!*number || strlen(number)>3)return -1;
        for(const char *q=number;*q;++q)if(*q<'0' || *q>'9')return -1;
        p->priority=atoi(fields[4]);memcpy(p->id,fields[0],strlen(fields[0])+1);
        for(unsigned i=0;i<profiles->count;++i)if(!strcmp(profiles->entries[i].id,p->id) ||
            !strcmp(profiles->entries[i].ssid,p->ssid))return -1;
        ++profiles->count;
    }
    return profiles->count?0:-1;
}
/* bgscan_simple scans every 30 s below -70 dBm (the kernel's beacon
 * signal reaches it through signal_monitor) and every 300 s above it; an
 * AKM list names the FT variant beside each AKM, used only when the AP
 * offers it. wpa_bss_update_scan_res uses the scan trigger time to keep
 * a held but unheard BSS out of this scan's selection (last_update_idx). */
#define BS_SERVICE_ROAMING "ignore_old_scan_res=1\nbgscan=\"simple:30:-70:300\"\n"
static int append(char **cursor,size_t *remaining,const char *format,...) {
    va_list args;va_start(args,format);int n=vsnprintf(*cursor,*remaining,format,args);va_end(args);
    if(n<0 || (size_t)n>=*remaining)return -1;*cursor+=n;*remaining-=(size_t)n;return 0;
}
int BSServiceRender(const struct BSServiceProfiles *profiles,const char *root,char *text,size_t capacity) {
    if(!profiles || !profiles->count || profiles->count>BS_SERVICE_NETWORKS || !BSServiceRootValid(root) || !text || !capacity)return -1;
    char *p=text;size_t left=capacity;
    if(append(&p,&left,"update_config=0\nctrl_interface=%s/runtime/control\next_password_backend=bigsurf:%s/credentials\nsae_pwe=2\n"
                    BS_SERVICE_ROAMING,root,root))return -1;
    const char *akm[]={"NONE","WPA-PSK WPA-PSK-SHA256 FT-PSK","SAE FT-SAE","WPA-PSK WPA-PSK-SHA256 SAE FT-PSK FT-SAE",
                       "SAE FT-SAE","WPA-PSK WPA-PSK-SHA256 SAE FT-PSK FT-SAE"};
    for(unsigned i=0;i<profiles->count;++i) {
        const struct BSServiceProfile *n=profiles->entries+i;
        if(n->mode>5 || append(&p,&left,"network={\n ssid=%s\n id_str=\"%s\"\n scan_ssid=%u\n priority=%d\n key_mgmt=%s\n",n->ssid,n->id,n->hidden,n->priority,akm[n->mode]))return -1;
        if(n->mode && append(&p,&left," proto=RSN\n pairwise=CCMP\n group=CCMP\n ieee80211w=%u\n psk=ext:%s\n",n->mode==2 || n->mode==4?2:1,n->id))return -1;
        if(n->mode>=4 && append(&p,&left," sae_pwe=1\n"))return -1;
        // Hostap applies this policy to a selected MLD with a capable driver.
        if(n->mode>=2 && append(&p,&left," beacon_prot=1\n"))return -1;
        if(append(&p,&left,"}\n"))return -1;
    }
    return 0;
}

static const char *profileModes[]={"open","wpa2","sae","transition","sae-h2e","transition-h2e","eap-wpa2","eap-wpa3"};
static const char *eapMethods[]={NULL,"peap","ttls","tls"},*eapPhase2[]={"-","mschapv2","pap"};
static const char *eapTrust[]={"none","file","system"};
static int boundedIdentifier(const char *id) {
    size_t n=strnlen(id,65);
    if(!n || n==65)return 0;
    return idvalid(id);
}
int BSProfileModeEnterprise(unsigned mode) {
    return mode==BS_PROFILE_MODE_EAP_WPA2 || mode==BS_PROFILE_MODE_EAP_WPA3;
}
/* EAP identities are UTF-8 text in practice; refuse only what cannot be text
 * (control bytes, DEL) so nothing can break a rendered or logged line. */
static int eapText(const char *text,int required) {
    size_t n=strnlen(text,BS_ENTERPRISE_TEXT_MAX+1);
    if(n>BS_ENTERPRISE_TEXT_MAX || (required && !n))return 0;
    for(size_t i=0;i<n;++i)if((unsigned char)text[i]<0x20 || (unsigned char)text[i]==0x7f)return 0;
    return 1;
}
static int serverNameValid(const char *name) {
    size_t n=strnlen(name,BS_ENTERPRISE_TEXT_MAX+1);
    if(n>BS_ENTERPRISE_TEXT_MAX)return 0;
    for(size_t i=0;i<n;++i)if(!((name[i]>='a' && name[i]<='z') || (name[i]>='A' && name[i]<='Z') ||
        (name[i]>='0' && name[i]<='9') || name[i]=='-' || name[i]=='.'))return 0;
    return !n || (name[0]!='.' && name[n-1]!='.' && !strstr(name,".."));
}
int BSEnterpriseValid(const struct BSEnterpriseProfile *e) {
    if(!e || e->method<BS_EAP_PEAP || e->method>BS_EAP_TLS || e->phase2>BS_EAP_PHASE2_PAP ||
       e->ca>BS_EAP_CA_SYSTEM || !eapText(e->identity,1) || !eapText(e->anonymous,0) ||
       !serverNameValid(e->serverName))return -1;
    if(e->method==BS_EAP_PEAP && e->phase2!=BS_EAP_PHASE2_MSCHAPV2)return -1;
    if(e->method==BS_EAP_TTLS && e->phase2==BS_EAP_PHASE2_NONE)return -1;
    if(e->method==BS_EAP_TLS && (e->phase2 || e->anonymous[0]))return -1;
    if(e->ca==BS_EAP_CA_SYSTEM && !e->serverName[0])return -1;
    if(e->ca==BS_EAP_CA_NONE && (e->serverName[0] || e->phase2==BS_EAP_PHASE2_PAP))return -1;
    return 0;
}
static int pemCertificates(const unsigned char *bytes,size_t length) {
    static const char begin[]="-----BEGIN CERTIFICATE-----";
    if(!bytes || length<sizeof(begin)-1 || length>BS_ENTERPRISE_FILE_MAX || memchr(bytes,0,length))return 0;
    size_t start=0;while(start<length && (bytes[start]==' ' || bytes[start]=='\r' || bytes[start]=='\n' || bytes[start]=='\t'))++start;
    return length-start>=sizeof(begin)-1 && !memcmp(bytes+start,begin,sizeof(begin)-1);
}
int BSEnterpriseValidateCredentials(const struct BSEnterpriseProfile *e,
                                    const unsigned char *secret,size_t secretLength,
                                    const unsigned char *ca,size_t caLength,
                                    const unsigned char *client,size_t clientLength) {
    if(BSEnterpriseValid(e) || !secret || !secretLength || secretLength>BS_SECRET_MAX ||
       memchr(secret,0,secretLength))return -1;
    if((e->ca==BS_EAP_CA_FILE)!=(caLength!=0) || (caLength && !pemCertificates(ca,caLength)))return -1;
    /* A PKCS#12 PFX is a DER SEQUENCE; OpenSSL in the supplicant parses it. */
    if((e->method==BS_EAP_TLS)!=(clientLength!=0) ||
       (clientLength && (!client || clientLength<16 || clientLength>BS_ENTERPRISE_FILE_MAX || client[0]!=0x30)))return -1;
    return 0;
}
int BSEnterpriseCompanion(const char *credentialId,const char *suffix,char name[65]) {
    if(name)name[0]=0;
    if(!credentialId || !suffix || !name || !boundedIdentifier(credentialId))return -1;
    int n=snprintf(name,65,"%s-%s",credentialId,suffix);
    if(n<0 || n>64 || !idvalid(name)){name[0]=0;return -1;}
    return 0;
}
static int enterpriseZero(const struct BSEnterpriseProfile *e) {
    const unsigned char *p=(const unsigned char *)e;
    for(size_t i=0;i<sizeof(*e);++i)if(p[i])return 0;
    return 1;
}
static void hexText(const char *text,char *out) {
    static const char digits[]="0123456789abcdef";size_t i=0;
    for(;text[i];++i){out[2*i]=digits[(unsigned char)text[i]>>4];out[2*i+1]=digits[(unsigned char)text[i]&15];}
    out[2*i]=0;
}
static int unhexText(const char *hex,char *out,size_t capacity) {
    size_t n=strlen(hex);
    if((n&1) || n/2>=capacity)return -1;
    for(size_t i=0;i<n;i+=2) {
        if(!isxdigit((unsigned char)hex[i]) || !isxdigit((unsigned char)hex[i+1]))return -1;
        char pair[3]={hex[i],hex[i+1],0};out[i/2]=(char)strtoul(pair,NULL,16);
        if(!out[i/2])return -1;
    }
    out[n/2]=0;return 0;
}
static int lookup(const char *const *names,unsigned count,const char *name,unsigned *value) {
    for(unsigned i=0;i<count;++i)if(names[i] && !strcmp(names[i],name)){*value=i;return 0;}
    return -1;
}
int BSProfileCredentialIdEqual(const char *a,const char *b) {
    if(!a || !b || !boundedIdentifier(a) || !boundedIdentifier(b))return 0;
    for(size_t i=0;;++i) {
        unsigned char x=(unsigned char)a[i],y=(unsigned char)b[i];
        if(x>='A' && x<='Z')x=(unsigned char)(x+'a'-'A');
        if(y>='A' && y<='Z')y=(unsigned char)(y+'a'-'A');
        if(x!=y)return 0;
        if(!x)return 1;
    }
}
static int ssidValid(const char *ssid) {
    size_t n=strnlen(ssid,65);
    if(!n || n==65 || (n&1))return 0;
    for(size_t i=0;i<n;++i)if(!isxdigit((unsigned char)ssid[i]))return 0;
    return 1;
}
int BSProfileDocumentValid(const struct BSProfileDocument *d) {
    if(!d || d->count>BS_SERVICE_NETWORKS || d->legacy>1 ||
       (d->legacy ? d->generation!=0 || !d->count : d->generation==0))return -1;
    for(unsigned i=0;i<d->count;++i) {
        const struct BSSavedProfile *p=d->entries+i;
        const struct BSServiceProfile *n=&p->network;
        if(!boundedIdentifier(n->id) || !ssidValid(n->ssid) || n->mode>BS_PROFILE_MODE_LAST ||
           n->hidden>1 || n->priority < -999 || n->priority>999 ||
           (n->mode ? !boundedIdentifier(p->credentialId) : p->credentialId[0]!=0))return -1;
        if(BSProfileModeEnterprise(n->mode) ? d->legacy || BSEnterpriseValid(&p->enterprise) ||
           strlen(p->credentialId)>64-4 : !enterpriseZero(&p->enterprise))return -1;
        for(unsigned j=0;j<i;++j) {
            const struct BSSavedProfile *other=d->entries+j;
            if(!strcmp(n->id,other->network.id) || !strcasecmp(n->ssid,other->network.ssid) ||
               (n->mode && other->network.mode && BSProfileCredentialIdEqual(p->credentialId,other->credentialId)))return -1;
        }
    }
    return 0;
}
static int generationNumber(const char *text,uint64_t *value) {
    uint64_t n=0;
    if(!text || !*text)return -1;
    for(const unsigned char *p=(const unsigned char *)text;*p;++p) {
        if(*p<'0' || *p>'9' || n>(UINT64_MAX-(unsigned)(*p-'0'))/10)return -1;
        n=n*10+(unsigned)(*p-'0');
    }
    if(!n)return -1;
    *value=n;return 0;
}
static int parseSaved(char **fields,struct BSSavedProfile *p) {
    struct BSServiceProfile *n=&p->network;
    if(!boundedIdentifier(fields[1]) || !ssidValid(fields[3]))return -1;
    for(n->mode=0;n->mode<=BS_PROFILE_MODE_LAST && strcmp(fields[2],profileModes[n->mode]);++n->mode){}
    if(n->mode>BS_PROFILE_MODE_LAST || (strcmp(fields[4],"0") && strcmp(fields[4],"1")))return -1;
    const char *number=fields[5];if(*number=='-')++number;
    if(!*number || strlen(number)>3)return -1;
    for(const char *q=number;*q;++q)if(*q<'0' || *q>'9')return -1;
    n->priority=atoi(fields[5]);n->hidden=(unsigned)(fields[4][0]-'0');
    strcpy(n->id,fields[1]);
    for(size_t i=0;fields[3][i];++i)n->ssid[i]=(char)tolower((unsigned char)fields[3][i]);
    if(n->mode) {
        if(!boundedIdentifier(fields[6]))return -1;
        strcpy(p->credentialId,fields[6]);
    } else if(strcmp(fields[6],"-"))return -1;
    return 0;
}
/* eap ID METHOD PHASE2 CA IDENTITY_HEX ANONYMOUS_HEX|- SERVER|- */
static int parseEnterprise(char **fields,struct BSProfileDocument *d) {
    int index=-1;
    for(unsigned i=0;i<d->count;++i)if(!strcmp(d->entries[i].network.id,fields[1]))index=(int)i;
    if(index<0)return -1;
    struct BSSavedProfile *p=d->entries+index;
    struct BSEnterpriseProfile e;memset(&e,0,sizeof(e));
    if(!BSProfileModeEnterprise(p->network.mode) || !enterpriseZero(&p->enterprise) ||
       lookup(eapMethods,4,fields[2],&e.method) || lookup(eapPhase2,3,fields[3],&e.phase2) ||
       lookup(eapTrust,3,fields[4],&e.ca) || unhexText(fields[5],e.identity,sizeof(e.identity)))return -1;
    if(strcmp(fields[6],"-") && (unhexText(fields[6],e.anonymous,sizeof(e.anonymous)) || !e.anonymous[0]))return -1;
    if(strcmp(fields[7],"-")) {
        if(strlen(fields[7])>BS_ENTERPRISE_TEXT_MAX || !fields[7][0])return -1;
        strcpy(e.serverName,fields[7]);
    }
    if(BSEnterpriseValid(&e))return -1;
    p->enterprise=e;return 0;
}
int BSProfileParse(const char *text,size_t length,struct BSProfileDocument *document) {
    if(!document)return -1;
    memset(document,0,sizeof(*document));
    if(!text || !length || length>BS_PROFILE_METADATA_MAX || memchr(text,0,length))return -1;
    struct BSProfileDocument parsed;memset(&parsed,0,sizeof(parsed));
    size_t position=0;int header=0,version=0;
    while(position<length) {
        size_t start=position;while(position<length && text[position]!='\n')++position;
        size_t size=position-start;if(position<length)++position;
        if(size>511)return -1;
        char line[512];memcpy(line,text+start,size);line[size]=0;
        char *save=NULL,*fields[9];unsigned count=0;
        char *token=strtok_r(line," \t\r",&save);
        if(!token || token[0]=='#')continue;
        if(!header && strcmp(token,"bigsurf-profiles")) {
            struct BSServiceProfiles legacy;
            if(BSServiceParse(text,length,&legacy))return -1;
            parsed.legacy=1;parsed.count=legacy.count;
            for(unsigned i=0;i<legacy.count;++i) {
                parsed.entries[i].network=legacy.entries[i];
                if(legacy.entries[i].mode)strcpy(parsed.entries[i].credentialId,legacy.entries[i].id);
            }
            if(BSProfileDocumentValid(&parsed))return -1;
            *document=parsed;return 0;
        }
        do {
            if(count==9)return -1;
            fields[count++]=token;
        } while((token=strtok_r(NULL," \t\r",&save)));
        if(!header) {
            if(count!=3 || (strcmp(fields[1],"2") && strcmp(fields[1],"3")) ||
               generationNumber(fields[2],&parsed.generation))return -1;
            header=1;version=fields[1][0]-'0';
        } else if(count==8 && !strcmp(fields[0],"eap")) {
            if(version<3 || parseEnterprise(fields,&parsed))return -1;
        } else {
            if(count!=7 || strcmp(fields[0],"profile") || parsed.count==BS_SERVICE_NETWORKS ||
               parseSaved(fields,parsed.entries+parsed.count))return -1;
            if(version<3 && BSProfileModeEnterprise(parsed.entries[parsed.count].network.mode))return -1;
            ++parsed.count;
        }
    }
    /* Validity also requires every enterprise profile to have had its eap line. */
    if(!header || BSProfileDocumentValid(&parsed))return -1;
    *document=parsed;return 0;
}
int BSProfileSerialize(const struct BSProfileDocument *d,char *text,size_t capacity,size_t *length) {
    if(length)*length=0;
    if(text && capacity)text[0]=0;
    if(!text || !capacity || !length || BSProfileDocumentValid(d) || d->legacy)return -1;
    char *p=text;size_t left=capacity;
    unsigned version=2;
    for(unsigned i=0;i<d->count;++i)if(BSProfileModeEnterprise(d->entries[i].network.mode))version=3;
    if(append(&p,&left,"bigsurf-profiles %u %llu\n",version,(unsigned long long)d->generation))goto failed;
    for(unsigned i=0;i<d->count;++i) {
        const struct BSSavedProfile *s=d->entries+i;
        const struct BSServiceProfile *n=&s->network;
        char ssid[65]={0};
        for(size_t j=0;n->ssid[j];++j)ssid[j]=(char)tolower((unsigned char)n->ssid[j]);
        if(append(&p,&left,"profile %s %s %s %u %d %s\n",n->id,profileModes[n->mode],
                  ssid,n->hidden,n->priority,n->mode?s->credentialId:"-"))goto failed;
        if(!BSProfileModeEnterprise(n->mode))continue;
        const struct BSEnterpriseProfile *e=&s->enterprise;
        char identity[2*BS_ENTERPRISE_TEXT_MAX+1],anonymous[2*BS_ENTERPRISE_TEXT_MAX+1];
        hexText(e->identity,identity);hexText(e->anonymous,anonymous);
        if(append(&p,&left,"eap %s %s %s %s %s %s %s\n",n->id,eapMethods[e->method],eapPhase2[e->phase2],
                  eapTrust[e->ca],identity,anonymous[0]?anonymous:"-",e->serverName[0]?e->serverName:"-"))goto failed;
    }
    *length=(size_t)(p-text);
    if(*length<=BS_PROFILE_METADATA_MAX)return 0;
failed:
    text[0]=0;*length=0;return -1;
}
static int renderProfiles(const struct BSProfileDocument *d,const char *root,unsigned join,
                          const char *selected,char *text,size_t capacity);
int BSProfileRender(const struct BSProfileDocument *d,const char *root,int disabled,char *text,size_t capacity) {
    if(text && capacity)text[0]=0;
    if(disabled!=0 && disabled!=1)return -1;
    return renderProfiles(d,root,disabled?BS_PROFILE_JOIN_NONE:BS_PROFILE_JOIN_AUTOMATIC,NULL,text,capacity);
}
int BSProfileRenderJoin(const struct BSProfileDocument *d,const char *root,unsigned join,
                        const char *selected,char *text,size_t capacity) {
    if(text && capacity)text[0]=0;
    if(join>BS_PROFILE_JOIN_SELECTED || (join==BS_PROFILE_JOIN_SELECTED)!=(selected!=NULL))return -1;
    if(selected) {
        unsigned found=0;
        if(!d || BSProfileDocumentValid(d))return -1;
        for(unsigned i=0;i<d->count;++i)if(!strcmp(d->entries[i].network.id,selected))found=1;
        if(!found)return -1;
    }
    return renderProfiles(d,root,join,selected,text,capacity);
}
/* Text values are rendered as upstream hex strings, so no identity byte can
 * end a quoted value or a line. The password and PKCS#12 passphrase are
 * ext: references resolved by the bigsurf ext_password backend; file
 * payloads are paths into the root-only credential directory. */
static int renderEnterprise(char **p,size_t *left,const struct BSSavedProfile *s,const char *root) {
    const struct BSEnterpriseProfile *e=&s->enterprise;
    static const char *method[]={NULL,"PEAP","TTLS","TLS"},*inner[]={NULL,"auth=MSCHAPV2","auth=PAP"};
    char identity[2*BS_ENTERPRISE_TEXT_MAX+1],anonymous[2*BS_ENTERPRISE_TEXT_MAX+1],name[65];
    hexText(e->identity,identity);hexText(e->anonymous,anonymous);
    if(append(p,left," proto=RSN\n pairwise=CCMP\n group=CCMP\n ieee80211w=%u\n proactive_key_caching=1\n"
              " eap=%s\n identity=%s\n",s->network.mode==BS_PROFILE_MODE_EAP_WPA3?2:1,method[e->method],identity))return -1;
    if(e->anonymous[0] && append(p,left," anonymous_identity=%s\n",anonymous))return -1;
    if(e->method==BS_EAP_TLS) {
        if(BSEnterpriseCompanion(s->credentialId,"key",name) ||
           append(p,left," private_key=\"%s/credentials/%s\"\n private_key_passwd=\"ext:%s\"\n",root,name,s->credentialId))return -1;
    } else if(append(p,left," password=ext:%s\n phase2=\"%s\"\n",s->credentialId,inner[e->phase2]))return -1;
    if(e->ca==BS_EAP_CA_FILE) {
        if(BSEnterpriseCompanion(s->credentialId,"ca",name) ||
           append(p,left," ca_cert=\"%s/credentials/%s\"\n",root,name))return -1;
    } else if(e->ca==BS_EAP_CA_SYSTEM && append(p,left," ca_cert=\"%s\"\n",BS_ENTERPRISE_SYSTEM_ROOTS))return -1;
    if(e->serverName[0] && append(p,left," domain_suffix_match=\"%s\"\n",e->serverName))return -1;
    return 0;
}
static int renderProfiles(const struct BSProfileDocument *d,const char *root,unsigned join,
                          const char *selected,char *text,size_t capacity) {
    if(text && capacity)text[0]=0;
    if(!text || !capacity || BSProfileDocumentValid(d) || !BSServiceRootValid(root))return -1;
    char *p=text;size_t left=capacity;
    if(append(&p,&left,"update_config=0\nctrl_interface=%s/runtime/control\next_password_backend=bigsurf:%s/credentials\nsae_pwe=2\n"
                    BS_SERVICE_ROAMING,root,root))goto failed;
    const char *akm[]={"NONE","WPA-PSK WPA-PSK-SHA256 FT-PSK","SAE FT-SAE","WPA-PSK WPA-PSK-SHA256 SAE FT-PSK FT-SAE",
                       "SAE FT-SAE","WPA-PSK WPA-PSK-SHA256 SAE FT-PSK FT-SAE",
                       "WPA-EAP WPA-EAP-SHA256 FT-EAP","WPA-EAP WPA-EAP-SHA256 FT-EAP"};
    for(unsigned i=0;i<d->count;++i) {
        const struct BSSavedProfile *s=d->entries+i;const struct BSServiceProfile *n=&s->network;
        if(append(&p,&left,"network={\n ssid=%s\n id_str=\"%s\"\n scan_ssid=%u\n priority=%d\n key_mgmt=%s\n",n->ssid,n->id,n->hidden,n->priority,akm[n->mode]))goto failed;
        const int disabled=join==BS_PROFILE_JOIN_NONE ||
            (join==BS_PROFILE_JOIN_SELECTED && strcmp(n->id,selected));
        if(disabled && append(&p,&left," disabled=1\n"))goto failed;
        if(BSProfileModeEnterprise(n->mode)) {
            if(renderEnterprise(&p,&left,s,root))goto failed;
        } else {
            if(n->mode && append(&p,&left," proto=RSN\n pairwise=CCMP\n group=CCMP\n ieee80211w=%u\n psk=ext:%s\n",n->mode==2 || n->mode==4?2:1,s->credentialId))goto failed;
            if(n->mode>=4 && append(&p,&left," sae_pwe=1\n"))goto failed;
            if(n->mode>=2 && append(&p,&left," beacon_prot=1\n"))goto failed;
        }
        if(append(&p,&left,"}\n"))goto failed;
    }
    return 0;
failed:
    text[0]=0;return -1;
}
