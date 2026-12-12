/* SPDX-License-Identifier: BSD-3-Clause */
#include "ProfileStore.h"
#include "SecretStore.h"
#include <sys/stat.h>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int boundary(struct BSProfileStore *s,enum BSProfileBoundary point) {
    return s->fault && s->fault(s->faultContext,point);
}
static void randomId(char *text,const char *prefix) {
    unsigned char random[16];arc4random_buf(random,sizeof(random));
    size_t n=strlen(prefix);strcpy(text,prefix);
    for(unsigned i=0;i<sizeof(random);++i)snprintf(text+n+2*i,3,"%02x",random[i]);
}
static int sameDirectory(int a,int b) {
    struct stat x,y;
    return !fstat(a,&x) && !fstat(b,&y) && x.st_dev==y.st_dev && x.st_ino==y.st_ino;
}
static int pathsValid(struct BSProfileStore *s) {
    if(!s || s->directory<0 || s->credentials<0 || s->lock<0 || !s->instance)return 0;
    int root=BSSecretOpen(s->root);if(root<0)return 0;
    char path[PATH_MAX];int n=snprintf(path,sizeof(path),"%s/credentials",s->root);
    int credentials=n>0 && (size_t)n<sizeof(path)?BSSecretOpen(path):-1;
    int ok=credentials>=0 && sameDirectory(root,s->directory) &&
        sameDirectory(credentials,s->credentials) && BSPrivateFileValid(s->lock,0600);
    close(root);if(credentials>=0)close(credentials);return ok;
}
void BSProfileStoreClose(struct BSProfileStore *s) {
    if(!s)return;
    if(s->lock>=0)close(s->lock);
    if(s->credentials>=0)close(s->credentials);
    if(s->directory>=0)close(s->directory);
    memset(s,0,sizeof(*s));s->directory=s->credentials=s->lock=-1;
}
int BSProfileStoreOpen(const char *root,struct BSProfileStore *s) {
    if(!s)return BS_PROFILE_INVALID;
    memset(s,0,sizeof(*s));s->directory=s->credentials=s->lock=-1;
    if(!root || strnlen(root,PATH_MAX)>PATH_MAX-13)return BS_PROFILE_INVALID;
    s->directory=BSSecretOpen(root);if(s->directory<0)return BS_PROFILE_INVALID_STORE;
    strcpy(s->root,root);
    char path[PATH_MAX];snprintf(path,sizeof(path),"%s/credentials",root);
    s->credentials=BSSecretOpen(path);
    if(s->credentials<0){BSProfileStoreClose(s);return BS_PROFILE_INVALID_STORE;}
    s->lock=openat(s->directory,"profiles.lock",O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK,0600);
    if(s->lock<0 || !BSPrivateFileValid(s->lock,0600)) {
        BSProfileStoreClose(s);return BS_PROFILE_INVALID_STORE;
    }
    if(flock(s->lock,LOCK_EX|LOCK_NB)) {
        int result=errno==EWOULDBLOCK?BS_PROFILE_BUSY:BS_PROFILE_IO;
        BSProfileStoreClose(s);return result;
    }
    do {arc4random_buf(&s->instance,sizeof(s->instance));} while(!s->instance);
    if(!pathsValid(s)){BSProfileStoreClose(s);return BS_PROFILE_INVALID_STORE;}
    return BS_PROFILE_OK;
}
void BSProfileStoreSetFault(struct BSProfileStore *s,BSProfileFault fault,void *context) {
    s->fault=fault;s->faultContext=context;
}
/* Reads a whole private companion file (0600, effective owner, one link). */
static int readPrivate(int directory,const char *name,unsigned char *bytes,size_t capacity,size_t *length) {
    *length=0;
    int fd=openat(directory,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return -1;
    int ok=BSPrivateFileValid(fd,0600);size_t used=0;
    while(ok && used<=capacity) {
        unsigned char extra;
        ssize_t n=used<capacity?read(fd,bytes+used,capacity-used):read(fd,&extra,1);
        if(n<0 && errno==EINTR)continue;
        if(n<0){ok=0;break;}
        if(!n)break;
        if(used==capacity){ok=0;break;} /* larger than the bound */
        used+=(size_t)n;
    }
    if(close(fd))ok=0;
    if(!ok){BSSecretClear(bytes,capacity);return -1;}
    *length=used;return 0;
}
struct Companions {
    unsigned char ca[BS_ENTERPRISE_FILE_MAX], client[BS_ENTERPRISE_FILE_MAX];
    size_t caLength, clientLength;
};
static int readCompanions(struct BSProfileStore *s,const struct BSSavedProfile *p,struct Companions *c) {
    char name[65];c->caLength=c->clientLength=0;
    if(p->enterprise.ca==BS_EAP_CA_FILE && (BSEnterpriseCompanion(p->credentialId,"ca",name) ||
       readPrivate(s->credentials,name,c->ca,sizeof(c->ca),&c->caLength)))return -1;
    if(p->enterprise.method==BS_EAP_TLS && (BSEnterpriseCompanion(p->credentialId,"key",name) ||
       readPrivate(s->credentials,name,c->client,sizeof(c->client),&c->clientLength)))return -1;
    return 0;
}
static int validateCredentials(struct BSProfileStore *s,const struct BSProfileDocument *d) {
    unsigned char bytes[BS_SECRET_MAX];int result=BS_PROFILE_OK;
    struct Companions *companions=NULL;
    for(unsigned i=0;i<d->count;++i) {
        const struct BSSavedProfile *p=d->entries+i;if(!p->network.mode)continue;
        size_t length=sizeof(bytes);
        if(BSSecretRead(s->credentials,p->credentialId,bytes,&length))result=BS_PROFILE_INVALID_STORE;
        else if(BSProfileModeEnterprise(p->network.mode)) {
            if(!companions && !(companions=malloc(sizeof(*companions))))result=BS_PROFILE_IO;
            else if(readCompanions(s,p,companions) ||
                    BSEnterpriseValidateCredentials(&p->enterprise,bytes,length,companions->ca,companions->caLength,
                                                    companions->client,companions->clientLength))result=BS_PROFILE_INVALID_STORE;
        } else if(BSServiceValidateCredential(p->network.mode,bytes,length))result=BS_PROFILE_INVALID_STORE;
        BSSecretClear(bytes,sizeof(bytes));
        if(result)break;
    }
    if(companions){BSSecretClear(companions,sizeof(*companions));free(companions);}
    BSSecretClear(bytes,sizeof(bytes));return result;
}
int BSProfileStoreLoad(struct BSProfileStore *s,struct BSProfileDocument *d) {
    if(!d)return BS_PROFILE_INVALID;
    memset(d,0,sizeof(*d));
    if(!pathsValid(s))return BS_PROFILE_INVALID_STORE;
    if(boundary(s,BS_PROFILE_READ_OPEN))return BS_PROFILE_IO;
    int fd=openat(s->directory,"profiles.conf",O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return errno==ENOENT?BS_PROFILE_ABSENT:BS_PROFILE_INVALID_STORE;
    char text[BS_PROFILE_METADATA_MAX+1];size_t used=0;
    int result=BSPrivateFileValid(fd,0600)?BS_PROFILE_OK:BS_PROFILE_INVALID_STORE;
    while(!result && used<sizeof(text)) {
        if(boundary(s,BS_PROFILE_READ_DATA)){result=BS_PROFILE_IO;break;}
        ssize_t n=read(fd,text+used,sizeof(text)-used);
        if(n<0 && errno==EINTR)continue;
        if(n<0){result=BS_PROFILE_IO;break;}
        if(!n)break;
        used+=(size_t)n;
    }
    if(!result && !BSPrivateFileValid(fd,0600))result=BS_PROFILE_INVALID_STORE;
    if(close(fd) && !result)result=BS_PROFILE_IO;
    if(!result && BSProfileParse(text,used,d))result=BS_PROFILE_INVALID_STORE;
    if(!result)result=validateCredentials(s,d);
    if(result)memset(d,0,sizeof(*d));
    return result;
}
static int credentialDirectoryEmpty(struct BSProfileStore *s) {
    int fd=openat(s->credentials,".",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(fd<0)return 0;
    DIR *directory=fdopendir(fd);if(!directory){close(fd);return 0;}
    int empty=1;struct dirent *entry;errno=0;
    while((entry=readdir(directory))) {
        if(strcmp(entry->d_name,".") && strcmp(entry->d_name,"..")){empty=0;break;}
        errno=0;
    }
    if(!entry && errno)empty=0;
    if(closedir(directory))empty=0;
    return empty;
}
/* Exclusively creates a new inode. The final credential name itself can be
 * staged because metadata does not reference it until its directory is synced.
 * Never overwrites a secret, including an astronomically unlikely ID collision. */
static int newFile(struct BSProfileStore *s,int directory,const char *name,
                   const void *bytes,size_t length,int secret,int *created) {
    enum BSProfileBoundary create=secret?BS_PROFILE_SECRET_CREATE:BS_PROFILE_METADATA_CREATE;
    enum BSProfileBoundary writePoint=secret?BS_PROFILE_SECRET_WRITE:BS_PROFILE_METADATA_WRITE;
    enum BSProfileBoundary syncPoint=secret?BS_PROFILE_SECRET_FILE_SYNC:BS_PROFILE_METADATA_FILE_SYNC;
    enum BSProfileBoundary closePoint=secret?BS_PROFILE_SECRET_CLOSE:BS_PROFILE_METADATA_CLOSE;
    *created=0;
    if(boundary(s,create))return BS_PROFILE_IO;
    int fd=openat(directory,name,O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
    if(fd<0)return BS_PROFILE_IO;
    *created=1;
    int ok=!fchmod(fd,0600) && BSPrivateFileValid(fd,0600);
    size_t written=0;
    while(ok && written<length) {
        if(boundary(s,writePoint)){ok=0;break;}
        ssize_t n=write(fd,(const unsigned char *)bytes+written,length-written);
        if(n<0 && errno==EINTR)continue;
        if(n<=0){ok=0;break;}
        written+=(size_t)n;
    }
    /* fd is our own O_EXCL creation, validated private above. */
    if(ok)ok=!boundary(s,syncPoint) && !fsync(fd);
    if(close(fd))ok=0;
    if(boundary(s,closePoint))ok=0;
    return ok?BS_PROFILE_OK:BS_PROFILE_IO;
}
static int removePrivate(struct BSProfileStore *s,int directory,const char *name,
                         enum BSProfileBoundary unlinkPoint,int absentOK) {
    int fd=openat(directory,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return absentOK && errno==ENOENT?0:-1;
    int ok=BSPrivateFileValid(fd,0600);if(close(fd))ok=0;
    if(!ok || boundary(s,unlinkPoint))return -1;
    return unlinkat(directory,name,0);
}
static int findProfile(const struct BSProfileDocument *d,const char *id) {
    if(!id || strnlen(id,65)==65)return -1;
    for(unsigned i=0;i<d->count;++i)if(!strcmp(d->entries[i].network.id,id))return (int)i;
    return -1;
}
static int references(const struct BSProfileDocument *d,const char *credential) {
    for(unsigned i=0;i<d->count;++i)
        if(d->entries[i].network.mode && BSProfileCredentialIdEqual(d->entries[i].credentialId,credential))return 1;
    return 0;
}
static int candidate(const struct BSProfileDocument *old,const struct BSProfileChange *c,
                     struct BSProfileDocument *next,int *hasSecret,char *changedId) {
    *next=*old;*hasSecret=0;changedId[0]=0;
    if(c->kind<BS_PROFILE_INITIALIZE || c->kind>BS_PROFILE_FORGET ||
       old->generation==UINT64_MAX)return BS_PROFILE_INVALID;
    if(c->expectedGeneration!=old->generation)return BS_PROFILE_CONFLICT;
    next->generation=old->generation+1;next->legacy=0;
    if(c->kind==BS_PROFILE_INITIALIZE)return BS_PROFILE_INVALID; /* handled for absent stores only */
    if(c->kind==BS_PROFILE_MIGRATE) {
        if(!old->legacy || c->secretLength)return BS_PROFILE_INVALID;
        return BS_PROFILE_OK;
    }
    int index=findProfile(old,c->profileId);
    if(c->kind==BS_PROFILE_CREATE) {
        if(old->count==BS_SERVICE_NETWORKS || c->profileId)return BS_PROFILE_INVALID;
        index=(int)next->count++;
        memset(next->entries+index,0,sizeof(next->entries[index]));
        next->entries[index].network=c->profile;
        if(BSProfileModeEnterprise(c->profile.mode))next->entries[index].enterprise=c->enterprise;
        randomId(next->entries[index].network.id,"p-");
    } else if(index<0)return BS_PROFILE_NOT_FOUND;
    struct BSSavedProfile *p=next->entries+index;
    strcpy(changedId,p->network.id);
    if(c->kind==BS_PROFILE_REPLACE) {
        char id[65];strcpy(id,p->network.id);p->network=c->profile;strcpy(p->network.id,id);
        memset(&p->enterprise,0,sizeof(p->enterprise));
        if(BSProfileModeEnterprise(c->profile.mode))p->enterprise=c->enterprise;
    }
    if(c->kind==BS_PROFILE_CREATE || c->kind==BS_PROFILE_REPLACE || c->kind==BS_PROFILE_REPLACE_SECRET) {
        if(c->kind==BS_PROFILE_REPLACE_SECRET && !p->network.mode)return BS_PROFILE_INVALID;
        if(c->kind==BS_PROFILE_REPLACE_SECRET && (c->caLength || c->clientLength))return BS_PROFILE_INVALID;
        if(BSProfileModeEnterprise(p->network.mode)) {
            /* REPLACE_SECRET payloads are the old revision's, checked at Load. */
            if(c->kind==BS_PROFILE_REPLACE_SECRET) {
                if(!c->secret || !c->secretLength || c->secretLength>BS_SECRET_MAX ||
                   memchr(c->secret,0,c->secretLength))return BS_PROFILE_INVALID;
            } else if(BSEnterpriseValidateCredentials(&p->enterprise,c->secret,c->secretLength,
                                                      c->ca,c->caLength,c->client,c->clientLength))return BS_PROFILE_INVALID;
        } else if(c->caLength || c->clientLength ||
                  BSServiceValidateCredential(p->network.mode,c->secret,c->secretLength))return BS_PROFILE_INVALID;
        if(p->network.mode){randomId(p->credentialId,"c-");*hasSecret=1;}
        else memset(p->credentialId,0,sizeof(p->credentialId));
    } else if(c->secretLength)return BS_PROFILE_INVALID;
    if(c->kind==BS_PROFILE_PRIORITY)p->network.priority=c->priority;
    if(c->kind==BS_PROFILE_FORGET) {
        memmove(p,p+1,(next->count-(unsigned)index-1)*sizeof(*p));
        memset(next->entries+--next->count,0,sizeof(*p));
    }
    return BSProfileDocumentValid(next)?BS_PROFILE_INVALID:BS_PROFILE_OK;
}
static int finish(struct BSProfileOutcome *outcome,int result) {
    outcome->result=(unsigned)result;return result;
}
int BSProfileStoreApply(struct BSProfileStore *s,const struct BSProfileChange *c,
    BSProfileBeforePublish beforePublish,void *context,struct BSProfileOutcome *outcome) {
    if(!outcome)return BS_PROFILE_INVALID;
    memset(outcome,0,sizeof(*outcome));
    if(!s || !c)return finish(outcome,BS_PROFILE_INVALID);
    if(s->uncertain) {
        outcome->commitState=BS_PROFILE_PERSISTENCE_INDETERMINATE;
        return finish(outcome,BS_PROFILE_UNCERTAIN);
    }
    struct BSProfileDocument old,next;
    int result=BSProfileStoreLoad(s,&old),hasSecret=0;
    char changedId[65]={0},credential[65]={0},temporary[65]={0};
    if(result==BS_PROFILE_ABSENT && c->kind==BS_PROFILE_INITIALIZE) {
        if(c->expectedGeneration)return finish(outcome,BS_PROFILE_CONFLICT);
        if(c->secretLength || !credentialDirectoryEmpty(s))return finish(outcome,BS_PROFILE_INVALID_STORE);
        memset(&old,0,sizeof(old));memset(&next,0,sizeof(next));next.generation=1;result=0;
    } else if(!result)result=candidate(&old,c,&next,&hasSecret,changedId);
    if(result)return finish(outcome,result);
    char text[BS_PROFILE_METADATA_MAX+1];size_t length=0;
    if(BSProfileSerialize(&next,text,sizeof(text),&length))return finish(outcome,BS_PROFILE_INVALID);
    int secretCreated=0,metadataCreated=0,caCreated=0,clientCreated=0;
    char caName[65]={0},clientName[65]={0};
    struct Companions *copied=NULL;
    if(hasSecret) {
        int index=findProfile(&next,changedId);strcpy(credential,next.entries[index].credentialId);
        const struct BSSavedProfile *saved=next.entries+index;
        const unsigned char *ca=c->ca,*client=c->client;size_t caLength=c->caLength,clientLength=c->clientLength;
        if(BSProfileModeEnterprise(saved->network.mode) && c->kind==BS_PROFILE_REPLACE_SECRET) {
            /* A new revision of the password keeps the profile's files. */
            const int previous=findProfile(&old,changedId);
            if(previous<0 || !(copied=malloc(sizeof(*copied))) || readCompanions(s,old.entries+previous,copied)) {
                result=copied?BS_PROFILE_INVALID_STORE:BS_PROFILE_IO;goto abort;
            }
            ca=copied->ca;caLength=copied->caLength;client=copied->client;clientLength=copied->clientLength;
        }
        result=newFile(s,s->credentials,credential,c->secret,c->secretLength,1,&secretCreated);
        if(!result && BSProfileModeEnterprise(saved->network.mode)) {
            if(caLength && (BSEnterpriseCompanion(credential,"ca",caName) ||
               (result=newFile(s,s->credentials,caName,ca,caLength,1,&caCreated))))result=BS_PROFILE_IO;
            if(!result && clientLength && (BSEnterpriseCompanion(credential,"key",clientName) ||
               (result=newFile(s,s->credentials,clientName,client,clientLength,1,&clientCreated))))result=BS_PROFILE_IO;
        }
        if(!result && (boundary(s,BS_PROFILE_SECRET_DIRECTORY_SYNC) || fsync(s->credentials)))result=BS_PROFILE_IO;
        if(result)goto abort;
    }
    if(copied){BSSecretClear(copied,sizeof(*copied));free(copied);copied=NULL;}
    randomId(temporary,".profiles-");
    result=newFile(s,s->directory,temporary,text,length,0,&metadataCreated);
    if(result)goto abort;
    if(!pathsValid(s)){result=BS_PROFILE_INVALID_STORE;goto abort;}
    /* No staging, reads or directory synchronization after this callback. */
    if(boundary(s,BS_PROFILE_BEFORE_PUBLISH) ||
       (beforePublish && beforePublish(context,&old,&next))) {result=BS_PROFILE_VETOED;goto abort;}
    if(boundary(s,BS_PROFILE_METADATA_RENAME) || renameat(s->directory,temporary,s->directory,"profiles.conf")) {
        result=BS_PROFILE_IO;goto abort;
    }
    metadataCreated=0;
    outcome->commitState=BS_PROFILE_PERSISTENCE_INDETERMINATE;
    outcome->generation=next.generation;strcpy(outcome->profileId,changedId);
    if(boundary(s,BS_PROFILE_AFTER_RENAME) || boundary(s,BS_PROFILE_METADATA_DIRECTORY_SYNC) || fsync(s->directory)) {
        s->uncertain=1;return finish(outcome,BS_PROFILE_UNCERTAIN);
    }
    outcome->commitState=BS_PROFILE_COMMITTED;
    outcome->retirement.instance=s->instance;outcome->retirement.generation=next.generation;
    for(unsigned i=0;i<old.count;++i) {
        const struct BSSavedProfile *p=old.entries+i;
        if(p->network.mode && !references(&next,p->credentialId))
            strcpy(outcome->retirement.credentialIds[outcome->retirement.count++],p->credentialId);
    }
    return finish(outcome,boundary(s,BS_PROFILE_AFTER_DIRECTORY_SYNC)?BS_PROFILE_IO:BS_PROFILE_OK);
abort:
    if(copied){BSSecretClear(copied,sizeof(*copied));free(copied);copied=NULL;}
    if((metadataCreated || secretCreated || caCreated || clientCreated) && !pathsValid(s)) {
        outcome->orphanCleanupPending=1;return finish(outcome,result);
    }
    if(metadataCreated && removePrivate(s,s->directory,temporary,BS_PROFILE_ABORT_UNLINK,1))outcome->orphanCleanupPending=1;
    if(caCreated && removePrivate(s,s->credentials,caName,BS_PROFILE_ABORT_UNLINK,1))outcome->orphanCleanupPending=1;
    if(clientCreated && removePrivate(s,s->credentials,clientName,BS_PROFILE_ABORT_UNLINK,1))outcome->orphanCleanupPending=1;
    if(secretCreated) {
        if(removePrivate(s,s->credentials,credential,BS_PROFILE_ABORT_UNLINK,1))outcome->orphanCleanupPending=1;
        if(boundary(s,BS_PROFILE_ABORT_DIRECTORY_SYNC) || fsync(s->credentials))outcome->orphanCleanupPending=1;
    }
    if(metadataCreated && (boundary(s,BS_PROFILE_ABORT_DIRECTORY_SYNC) || fsync(s->directory)))outcome->orphanCleanupPending=1;
    return finish(outcome,result);
}
int BSProfileStoreRecover(struct BSProfileStore *s) {
    struct BSProfileDocument current;int result=BSProfileStoreLoad(s,&current);
    if(result)return result;
    if(boundary(s,BS_PROFILE_RECOVER_SECRET_SYNC) || fsync(s->credentials) ||
       boundary(s,BS_PROFILE_RECOVER_METADATA_SYNC) || fsync(s->directory))return BS_PROFILE_IO;
    result=BSProfileStoreLoad(s,&current);
    if(!result)s->uncertain=0;
    return result;
}
int BSProfileStoreRetire(struct BSProfileStore *s,const struct BSProfileRetirement *r,uint64_t appliedGeneration) {
    if(!s || !r || r->count>BS_SERVICE_NETWORKS || !r->instance || r->instance!=s->instance ||
       !r->generation || r->generation!=appliedGeneration)return BS_PROFILE_INVALID;
    if(s->uncertain)return BS_PROFILE_UNCERTAIN;
    struct BSProfileDocument current;int result=BSProfileStoreLoad(s,&current);
    if(result)return result;
    if(current.generation!=r->generation)return BS_PROFILE_CONFLICT;
    /* Validate the entire batch before any unlink, including malicious tokens.
     * The store layer never trusts a token as proof a credential is obsolete. */
    for(unsigned i=0;i<r->count;++i) {
        const char *id=r->credentialIds[i];size_t n=strnlen(id,65);
        if(!n || n==65 || references(&current,id))return BS_PROFILE_INVALID;
        for(size_t j=0;j<n;++j)if(!((id[j]>='a' && id[j]<='z') || (id[j]>='A' && id[j]<='Z') ||
            (id[j]>='0' && id[j]<='9') || id[j]=='-' || id[j]=='_'))return BS_PROFILE_INVALID;
    }
    for(unsigned i=0;i<r->count;++i) {
        /* Companions of an enterprise revision; a legacy ID (a profile name)
         * may be too long to have any, or name another live credential. */
        int failed=0;
        for(unsigned k=0;k<2 && !failed;++k) {
            char name[65];
            if(!BSEnterpriseCompanion(r->credentialIds[i],k?"key":"ca",name) && !references(&current,name) &&
               removePrivate(s,s->credentials,name,BS_PROFILE_RETIRE_UNLINK,1))failed=1;
        }
        if(failed || removePrivate(s,s->credentials,r->credentialIds[i],BS_PROFILE_RETIRE_UNLINK,1)) {result=BS_PROFILE_IO;break;}
    }
    if(boundary(s,BS_PROFILE_RETIRE_DIRECTORY_SYNC) || fsync(s->credentials))result=BS_PROFILE_IO;
    return result;
}
/* -------- per-installation profile-handle key -------- */
#define HANDLE_KEY_FILE "profile-handles.key"
/* 1 valid key read, 0 absent, -1 present but not acceptable. */
static int readHandleKey(int directory,unsigned char key[BS_PROFILE_HANDLE_KEY_BYTES]) {
    int fd=openat(directory,HANDLE_KEY_FILE,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return errno==ENOENT?0:-1;
    unsigned char buffer[BS_PROFILE_HANDLE_KEY_BYTES+1];size_t used=0;
    int ok=BSPrivateFileValid(fd,0600);
    while(ok && used<sizeof(buffer)) {
        ssize_t n=read(fd,buffer+used,sizeof(buffer)-used);
        if(n<0 && errno==EINTR)continue;
        if(n<0){ok=0;break;}
        if(!n)break;
        used+=(size_t)n;
    }
    ok=ok && used==BS_PROFILE_HANDLE_KEY_BYTES && BSPrivateFileValid(fd,0600);
    if(close(fd))ok=0;
    if(ok)memcpy(key,buffer,BS_PROFILE_HANDLE_KEY_BYTES);
    BSSecretClear(buffer,sizeof(buffer));
    return ok?1:-1;
}
int BSProfileStoreHandleKey(struct BSProfileStore *s,unsigned char key[BS_PROFILE_HANDLE_KEY_BYTES]) {
    if(!s || !key)return BS_PROFILE_INVALID;
    BSSecretClear(key,BS_PROFILE_HANDLE_KEY_BYTES);
    if(!pathsValid(s))return BS_PROFILE_INVALID_STORE;
    int found=readHandleKey(s->directory,key);
    if(found>0)return BS_PROFILE_OK;
    if(found<0)return BS_PROFILE_INVALID_STORE;
    /* First start: publish a fresh random key exclusively. The held
     * profiles.lock serializes creators; RENAME_EXCL never replaces a key. */
    unsigned char fresh[BS_PROFILE_HANDLE_KEY_BYTES];arc4random_buf(fresh,sizeof(fresh));
    char temporary[48];randomId(temporary,".profiles-key-");
    int created=0,result=newFile(s,s->directory,temporary,fresh,sizeof(fresh),0,&created);
    BSSecretClear(fresh,sizeof(fresh));
    if(!result && renameatx_np(s->directory,temporary,s->directory,HANDLE_KEY_FILE,RENAME_EXCL))result=BS_PROFILE_IO;
    if(result) {
        if(created)(void)unlinkat(s->directory,temporary,0);
        return BS_PROFILE_IO;
    }
    if(fsync(s->directory))return BS_PROFILE_IO;
    /* Read back through the same policy as an existing key. */
    return readHandleKey(s->directory,key)>0?BS_PROFILE_OK:BS_PROFILE_INVALID_STORE;
}
