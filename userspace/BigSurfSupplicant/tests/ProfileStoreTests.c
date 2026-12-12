/* SPDX-License-Identifier: BSD-3-Clause */
#include "../ProfileStore.h"
#include "../SecretStore.h"
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/acl.h>
#include <membership.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
static void check(int yes,const char *why) {
    ++checks;if(!yes){fprintf(stderr,"FAIL %s (errno=%d)\n",why,errno);exit(1);}
}
static const char *fixtureBase;
struct Fixture { char root[128];struct BSProfileStore store; };
struct Fault { enum BSProfileBoundary first,second;unsigned seen[32];int crash; };
static int fault(void *context,enum BSProfileBoundary point) {
    struct Fault *f=context;check(point>0 && point<32,"bounded fault point");++f->seen[point];
    if(point==f->first || point==f->second) {
        if(f->crash)_exit(86);
        return 1;
    }
    return 0;
}
static void writeFile(int directory,const char *name,const char *text) {
    int fd=openat(directory,name,O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW|O_CLOEXEC,0600);
    check(fd>=0 && !fchmod(fd,0600),"write isolated fixture file");
    size_t n=strlen(text);check(write(fd,text,n)==(ssize_t)n && !fsync(fd) && !close(fd),"fixture file complete");
}
static unsigned fileCount(int directory) {
    int fd=openat(directory,".",O_RDONLY|O_DIRECTORY|O_CLOEXEC);check(fd>=0,"enumerate owned fixture");
    DIR *d=fdopendir(fd);check(d!=NULL,"fixture directory stream");
    unsigned count=0;struct dirent *entry;
    while((entry=readdir(d)))if(strcmp(entry->d_name,".") && strcmp(entry->d_name,".."))++count;
    closedir(d);return count;
}
static void emptyDirectory(int directory) {
    int fd=openat(directory,".",O_RDONLY|O_DIRECTORY|O_CLOEXEC);check(fd>=0,"open isolated cleanup directory");
    DIR *d=fdopendir(fd);check(d!=NULL,"isolated cleanup stream");struct dirent *entry;
    while((entry=readdir(d)))if(strcmp(entry->d_name,".") && strcmp(entry->d_name,".."))
        check(!unlinkat(directory,entry->d_name,0),"remove only fixture files");
    closedir(d);
}
static void start(struct Fixture *f,int initialize) {
    check(snprintf(f->root,sizeof(f->root),"%s/case.XXXXXX",fixtureBase)>0,"fixture path constructed");
    check(mkdtemp(f->root)!=NULL && !chmod(f->root,0700),"create owned temporary root");
    char path[160];snprintf(path,sizeof(path),"%s/credentials",f->root);check(!mkdir(path,0700),"create isolated credentials");
    check(BSProfileStoreOpen(f->root,&f->store)==BS_PROFILE_OK,"open native private store");
    if(initialize) {
        struct BSProfileChange c={.kind=BS_PROFILE_INITIALIZE};struct BSProfileOutcome o;
        check(BSProfileStoreApply(&f->store,&c,NULL,NULL,&o)==BS_PROFILE_OK &&
              o.commitState==BS_PROFILE_COMMITTED && o.generation==1,"explicit first initialization");
    }
}
static void stop(struct Fixture *f) {
    BSProfileStoreSetFault(&f->store,NULL,NULL);
    emptyDirectory(f->store.credentials);check(!unlinkat(f->store.directory,"credentials",AT_REMOVEDIR),"remove isolated credentials directory");
    emptyDirectory(f->store.directory);BSProfileStoreClose(&f->store);
    check(!rmdir(f->root),"remove only owned fixture root");
}
static struct BSProfileDocument load(struct Fixture *f) {
    struct BSProfileDocument d;check(BSProfileStoreLoad(&f->store,&d)==BS_PROFILE_OK,"load validates canonical metadata and live secrets");return d;
}
static struct BSProfileOutcome create(struct Fixture *f,unsigned mode,const char *ssid) {
    struct BSProfileDocument d=load(f);struct BSProfileOutcome o;
    struct BSProfileChange c={.kind=BS_PROFILE_CREATE,.expectedGeneration=d.generation};
    c.profile.mode=mode;strcpy(c.profile.ssid,ssid);
    if(mode){c.secret=(const unsigned char *)"original-password";c.secretLength=17;}
    check(BSProfileStoreApply(&f->store,&c,NULL,NULL,&o)==BS_PROFILE_OK && o.commitState==BS_PROFILE_COMMITTED && o.profileId[0],"create profile transaction");
    return o;
}
static int secretEquals(struct Fixture *f,const char *id,const char *expected) {
    unsigned char bytes[BS_SECRET_MAX];size_t n=sizeof(bytes);
    int yes=!BSSecretRead(f->store.credentials,id,bytes,&n) && n==strlen(expected) && !memcmp(bytes,expected,n);
    BSSecretClear(bytes,sizeof(bytes));return yes;
}
struct Publish { struct Fixture *fixture;unsigned called;int veto; };
static int publish(void *context,const struct BSProfileDocument *old,const struct BSProfileDocument *next) {
    struct Publish *p=context;++p->called;
    /* Do not call the store recursively. Check the old file directly. */
    int fd=openat(p->fixture->store.directory,"profiles.conf",O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    char text[BS_PROFILE_METADATA_MAX+1];ssize_t n=fd>=0?read(fd,text,sizeof(text)):-1;
    check(n>0,"old canonical file still present at callback");close(fd);
    struct BSProfileDocument visible;check(!BSProfileParse(text,(size_t)n,&visible) &&
        visible.generation==old->generation && next->generation==old->generation+1,"prepublication callback immediately precedes publication");
    return p->veto;
}
static void ordinary(void) {
    struct Fixture f;start(&f,0);
    struct BSProfileDocument d;
    check(BSProfileStoreLoad(&f.store,&d)==BS_PROFILE_ABSENT,"missing metadata is not silently empty");
    struct BSProfileChange c={.kind=BS_PROFILE_CREATE};struct BSProfileOutcome o;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_ABSENT,"uninitialized save rejected");
    c.kind=BS_PROFILE_INITIALIZE;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_OK,"initialize zero profiles");
    d=load(&f);check(!d.count && d.generation==1,"zero profiles survive canonical load");
    struct BSProfileStore second;
    check(BSProfileStoreOpen(f.root,&second)==BS_PROFILE_BUSY,"second writer excluded by native lock");
    o=create(&f,1,"00ff225c");d=load(&f);
    char id[65],oldSecret[65];strcpy(id,o.profileId);strcpy(oldSecret,d.entries[0].credentialId);
    check(strcmp(id,oldSecret) && !strcmp(id,d.entries[0].network.id) && secretEquals(&f,oldSecret,"original-password"),"stable profile identity differs from COW secret");
    memset(&c,0,sizeof(c));c.kind=BS_PROFILE_PRIORITY;c.expectedGeneration=d.generation;c.profileId=id;c.priority=-999;
    struct Publish p={.fixture=&f};
    check(BSProfileStoreApply(&f.store,&c,publish,&p,&o)==BS_PROFILE_OK && p.called==1,"priority published through final callback");
    d=load(&f);check(d.entries[0].network.priority==-999 && !strcmp(d.entries[0].credentialId,oldSecret) && !o.retirement.count,"priority does not rotate credential");
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_CONFLICT && o.commitState==BS_PROFILE_NOT_COMMITTED,"stale generation rejected under store lock");
    c.kind=BS_PROFILE_REPLACE_SECRET;c.expectedGeneration=d.generation;c.secret=(const unsigned char *)"replacement-password";c.secretLength=20;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_OK && o.retirement.count==1,"credential replacement issues retirement only after commit");
    d=load(&f);check(!strcmp(d.entries[0].network.id,id) && strcmp(d.entries[0].credentialId,oldSecret) &&
        secretEquals(&f,d.entries[0].credentialId,"replacement-password") && secretEquals(&f,oldSecret,"original-password"),"replacement retains old live-runtime secret without fallback");
    struct BSProfileRetirement forged=o.retirement;strcpy(forged.credentialIds[0],d.entries[0].credentialId);
    check(BSProfileStoreRetire(&f.store,&forged,d.generation)==BS_PROFILE_INVALID && fileCount(f.store.credentials)==2,"current canonical reference never retired even with forged token");
    for(char *q=forged.credentialIds[0];*q;++q)if(*q>='a' && *q<='z')*q=(char)(*q+'A'-'a');
    check(BSProfileStoreRetire(&f.store,&forged,d.generation)==BS_PROFILE_INVALID && fileCount(f.store.credentials)==2 &&
          secretEquals(&f,d.entries[0].credentialId,"replacement-password"),"case alias of a live credential cannot be retired on any host filesystem");
    check(BSProfileStoreRetire(&f.store,&o.retirement,d.generation-1)==BS_PROFILE_INVALID,"runtime applied-generation acknowledgment required");
    check(BSProfileStoreRetire(&f.store,&o.retirement,d.generation)==BS_PROFILE_OK && fileCount(f.store.credentials)==1,"explicit post-runtime retirement removes only obsolete secret");
    check(BSProfileStoreRetire(&f.store,&o.retirement,d.generation)==BS_PROFILE_OK,"retirement idempotent");
    memset(&c,0,sizeof(c));c.kind=BS_PROFILE_REPLACE;c.expectedGeneration=d.generation;c.profileId=id;c.profile.mode=0;strcpy(c.profile.ssid,"00ff225c");
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_OK,"protected to open replacement");
    d=load(&f);check(!d.entries[0].credentialId[0] && !strcmp(d.entries[0].network.id,id),"mode replacement preserves identity and removes secret reference");
    check(BSProfileStoreRetire(&f.store,&o.retirement,d.generation)==BS_PROFILE_OK && !fileCount(f.store.credentials),"retire old protected credential");
    c.kind=BS_PROFILE_FORGET;c.expectedGeneration=d.generation;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_OK,"forget last profile");
    d=load(&f);check(!d.count,"last forget persists usable empty store");
    create(&f,0,"00");d=load(&f);check(d.count==1 && !d.entries[0].network.mode && !fileCount(f.store.credentials),"first save after empty remains usable without secrets for open network");
    stop(&f);
}
static void failure(enum BSProfileBoundary point) {
    struct Fixture f;start(&f,1);create(&f,1,"0061ff");struct BSProfileDocument old=load(&f);
    char id[65],credential[65];strcpy(id,old.entries[0].network.id);strcpy(credential,old.entries[0].credentialId);
    struct BSProfileChange c={.kind=BS_PROFILE_REPLACE_SECRET,.expectedGeneration=old.generation,.profileId=id,
        .secret=(const unsigned char *)"replacement-password",.secretLength=20};
    struct Fault faultState={.first=point};BSProfileStoreSetFault(&f.store,fault,&faultState);
    struct BSProfileOutcome o;int result=BSProfileStoreApply(&f.store,&c,NULL,NULL,&o);
    check(faultState.seen[point]>0,"requested production disk boundary exercised");BSProfileStoreSetFault(&f.store,NULL,NULL);
    struct BSProfileDocument current=load(&f);
    if(point==BS_PROFILE_AFTER_DIRECTORY_SYNC) {
        check(result==BS_PROFILE_IO && o.commitState==BS_PROFILE_COMMITTED && current.generation==old.generation+1 && o.retirement.count==1,"failure after confirmed sync remains committed, never rolled back");
        check(BSProfileStoreRetire(&f.store,&o.retirement,current.generation)==BS_PROFILE_OK,"postcommit error retains usable retirement result");
    } else if(point==BS_PROFILE_AFTER_RENAME || point==BS_PROFILE_METADATA_DIRECTORY_SYNC) {
        check(result==BS_PROFILE_UNCERTAIN && o.commitState==BS_PROFILE_PERSISTENCE_INDETERMINATE && !o.retirement.count && f.store.uncertain,"published but unsynced metadata is indeterminate");
        check(current.generation==old.generation+1 && fileCount(f.store.credentials)==2 && secretEquals(&f,credential,"original-password"),"uncertain publication retains both old and newly referenced secrets");
        check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_UNCERTAIN,"uncertain store blocks subsequent mutations");
        struct BSProfileRetirement r={.instance=f.store.instance,.generation=current.generation,.count=1};strcpy(r.credentialIds[0],credential);
        check(BSProfileStoreRetire(&f.store,&r,current.generation)==BS_PROFILE_UNCERTAIN,"uncertain store cannot collect any old reference");
        for(enum BSProfileBoundary recover=BS_PROFILE_RECOVER_SECRET_SYNC;recover<=BS_PROFILE_RECOVER_METADATA_SYNC;++recover) {
            memset(&faultState,0,sizeof(faultState));faultState.first=recover;BSProfileStoreSetFault(&f.store,fault,&faultState);
            check(BSProfileStoreRecover(&f.store)==BS_PROFILE_IO && f.store.uncertain && faultState.seen[recover],"failed recovery sync keeps uncertain latch");
        }
        BSProfileStoreSetFault(&f.store,NULL,NULL);
        check(BSProfileStoreRecover(&f.store)==BS_PROFILE_OK && !f.store.uncertain && fileCount(f.store.credentials)==2,"recovery validates/resyncs canonical state without orphan collection");
    } else {
        check(result!=BS_PROFILE_OK && o.commitState==BS_PROFILE_NOT_COMMITTED && current.generation==old.generation &&
            !strcmp(current.entries[0].credentialId,credential) && fileCount(f.store.credentials)==1,"prepublication failure leaves exact old canonical reference and no newly live secret");
    }
    stop(&f);
}
static void cleanupFailures(void) {
    for(unsigned sync=0;sync<2;++sync) {
        struct Fixture f;start(&f,1);create(&f,1,"61");struct BSProfileDocument d=load(&f);
        struct BSProfileChange c={.kind=BS_PROFILE_REPLACE_SECRET,.expectedGeneration=d.generation,.profileId=d.entries[0].network.id,
            .secret=(const unsigned char *)"replacement-password",.secretLength=20};
        struct Fault state={.first=BS_PROFILE_METADATA_RENAME,.second=sync?BS_PROFILE_ABORT_DIRECTORY_SYNC:BS_PROFILE_ABORT_UNLINK};
        BSProfileStoreSetFault(&f.store,fault,&state);struct BSProfileOutcome o;
        check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_IO && o.commitState==BS_PROFILE_NOT_COMMITTED && o.orphanCleanupPending && state.seen[state.second],"failed abort cleanup reports orphan without touching live reference");
        BSProfileStoreSetFault(&f.store,NULL,NULL);struct BSProfileDocument current=load(&f);
        check(current.generation==d.generation && secretEquals(&f,current.entries[0].credentialId,"original-password"),"cleanup error preserves canonical credential");stop(&f);
    }
    for(enum BSProfileBoundary point=BS_PROFILE_RETIRE_UNLINK;point<=BS_PROFILE_RETIRE_DIRECTORY_SYNC;++point) {
        struct Fixture f;start(&f,1);create(&f,1,"61");struct BSProfileDocument d=load(&f);
        struct BSProfileChange c={.kind=BS_PROFILE_REPLACE_SECRET,.expectedGeneration=d.generation,.profileId=d.entries[0].network.id,
            .secret=(const unsigned char *)"replacement-password",.secretLength=20};struct BSProfileOutcome o;
        check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_OK,"stage retirement fixture");d=load(&f);
        struct Fault state={.first=point};BSProfileStoreSetFault(&f.store,fault,&state);
        check(BSProfileStoreRetire(&f.store,&o.retirement,d.generation)==BS_PROFILE_IO && state.seen[point],"retirement fault reported without rolling back metadata");
        BSProfileStoreSetFault(&f.store,NULL,NULL);
        check(secretEquals(&f,d.entries[0].credentialId,"replacement-password") &&
            BSProfileStoreRetire(&f.store,&o.retirement,d.generation)==BS_PROFILE_OK && fileCount(f.store.credentials)==1,"retirement retry safe after unlink or directory-sync failure");stop(&f);
    }
}
static void legacyAndValidation(void) {
    struct Fixture f;start(&f,0);
    check(!BSSecretWrite(f.store.credentials,"legacy",(const unsigned char *)"original-password",17),"legacy secret fixture");
    struct BSProfileChange c={.kind=BS_PROFILE_INITIALIZE};struct BSProfileOutcome o;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_INVALID_STORE,"missing metadata with stray secrets cannot silently initialize");
    writeFile(f.store.directory,"profiles.conf","network legacy wpa2 00ff 1 30\n");
    struct BSProfileDocument d=load(&f);check(d.legacy && !d.generation,"native legacy load");
    c.kind=BS_PROFILE_MIGRATE;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_OK && o.generation==1 && !o.retirement.count,"explicit v1 migration commits generation one without rotating secrets");
    d=load(&f);check(!d.legacy && !strcmp(d.entries[0].network.id,"legacy") && !strcmp(d.entries[0].credentialId,"legacy") && fileCount(f.store.credentials)==1,"migration preserves legacy authentication reference");
    c.kind=BS_PROFILE_PRIORITY;c.expectedGeneration=d.generation;c.profileId="legacy";c.priority=7;
    struct Publish p={.fixture=&f,.veto=1};
    check(BSProfileStoreApply(&f.store,&c,publish,&p,&o)==BS_PROFILE_VETOED && p.called==1 && o.commitState==BS_PROFILE_NOT_COMMITTED,"final authorization veto aborts staged transaction");
    check(load(&f).generation==d.generation,"veto leaves canonical unchanged");
    d.generation=UINT64_MAX;char text[BS_PROFILE_METADATA_MAX+1];size_t length;
    check(!BSProfileSerialize(&d,text,sizeof(text),&length),"maximum generation fixture");writeFile(f.store.directory,"profiles.conf",text);
    c.expectedGeneration=UINT64_MAX;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_INVALID && o.commitState==BS_PROFILE_NOT_COMMITTED && load(&f).generation==UINT64_MAX,"generation overflow rejected before publication");
    check(!fchmodat(f.store.directory,"profiles.conf",0644,0) && BSProfileStoreLoad(&f.store,&d)==BS_PROFILE_INVALID_STORE,"nonprivate canonical file fails closed");
    check(!fchmodat(f.store.directory,"profiles.conf",0600,0),"restore fixture metadata mode");
    check(!linkat(f.store.directory,"profiles.conf",f.store.directory,"linked",0) && BSProfileStoreLoad(&f.store,&d)==BS_PROFILE_INVALID_STORE,"hardlinked canonical file fails closed");
    check(!unlinkat(f.store.directory,"linked",0),"remove isolated hardlink");
    check(!renameat(f.store.directory,"profiles.conf",f.store.directory,"saved") && !symlinkat("saved",f.store.directory,"profiles.conf") &&
        BSProfileStoreLoad(&f.store,&d)==BS_PROFILE_INVALID_STORE,"symlinked canonical file fails closed");
    check(!unlinkat(f.store.directory,"profiles.conf",0) && !renameat(f.store.directory,"saved",f.store.directory,"profiles.conf"),"restore fixture metadata");
    check(!fchmod(f.store.credentials,0750) && BSProfileStoreLoad(&f.store,&d)==BS_PROFILE_INVALID_STORE,"changed directory privacy fails closed");
    check(!fchmod(f.store.credentials,0700),"restore isolated credential mode");
    acl_t acl=acl_init(1);acl_entry_t entry;acl_permset_t permissions;uuid_t uuid;
    check(acl && !mbr_uid_to_uuid(geteuid(),uuid) && !acl_create_entry(&acl,&entry) && !acl_set_tag_type(entry,ACL_EXTENDED_ALLOW) &&
        !acl_set_qualifier(entry,uuid) && !acl_get_permset(entry,&permissions) && !acl_add_perm(permissions,ACL_READ_DATA) &&
        !acl_set_fd_np(f.store.directory,acl,ACL_TYPE_EXTENDED),"install isolated root granting ACL");
    check(BSProfileStoreLoad(&f.store,&d)==BS_PROFILE_INVALID_STORE,"granting root ACL rejected even on retained descriptor");
    acl_t clear=acl_init(0);check(clear && !acl_set_fd_np(f.store.directory,clear,ACL_TYPE_EXTENDED),"restore isolated root ACL");acl_free(clear);acl_free(acl);
    check(!unlinkat(f.store.credentials,"legacy",0) && BSProfileStoreLoad(&f.store,&d)==BS_PROFILE_INVALID_STORE,"missing live credential fails closed");stop(&f);
}
static void caseAliases(void) {
    struct Fixture f;start(&f,0);
    check(!BSSecretWrite(f.store.credentials,"Home",(const unsigned char *)"original-password",17),"case alias single-inode fixture");
    const char *metadata[]={
        "network Home wpa2 61 0 0\nnetwork home wpa2 62 0 0\n",
        "bigsurf-profiles 2 1\nprofile first wpa2 61 0 0 Home\nprofile second wpa2 62 0 0 home\n"};
    for(unsigned i=0;i<2;++i) {
        writeFile(f.store.directory,"profiles.conf",metadata[i]);
        struct BSProfileDocument d;
        check(BSProfileStoreLoad(&f.store,&d)==BS_PROFILE_INVALID_STORE,"legacy/v2 credential case aliases rejected without depending on filesystem case sensitivity");
        struct BSProfileChange c={.kind=BS_PROFILE_MIGRATE,.expectedGeneration=i};struct BSProfileOutcome o;
        struct Fault trace={0};BSProfileStoreSetFault(&f.store,fault,&trace);
        check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_INVALID_STORE &&
            o.commitState==BS_PROFILE_NOT_COMMITTED && !trace.seen[BS_PROFILE_METADATA_CREATE],"case aliases cannot enter migration or publish a retirement obligation");
        BSProfileStoreSetFault(&f.store,NULL,NULL);
        check(fileCount(f.store.credentials)==1 && secretEquals(&f,"Home","original-password"),"rejected aliases leave only original secret intact");
    }
    stop(&f);
}
static void inputValidation(void) {
    struct Fixture f;start(&f,1);create(&f,1,"00ff");struct BSProfileDocument d=load(&f);
    struct BSProfileOutcome o;
    struct BSProfileChange c={.kind=BS_PROFILE_CREATE,.expectedGeneration=d.generation};
    c.profile.mode=1;strcpy(c.profile.ssid,"00FF");c.secret=(const unsigned char *)"original-password";c.secretLength=17;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_INVALID,"duplicate binary SSID rejected regardless of hex case");
    strcpy(c.profile.ssid,"0102");c.secret=(const unsigned char *)"short";c.secretLength=5;
    struct Fault trace={0};BSProfileStoreSetFault(&f.store,fault,&trace);
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_INVALID && !trace.seen[BS_PROFILE_SECRET_CREATE] &&
          !trace.seen[BS_PROFILE_METADATA_CREATE],"credential validation fails before any disk staging");
    BSProfileStoreSetFault(&f.store,NULL,NULL);
    c.profile.mode=0;c.secretLength=5;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_INVALID,"open profile cannot retain supplied secret");
    c.secretLength=0;memset(c.profile.ssid,'x',sizeof(c.profile.ssid));
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_INVALID,"unterminated structured SSID rejected");
    c.kind=BS_PROFILE_PRIORITY;c.profileId=d.entries[0].network.id;c.priority=1000;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_INVALID,"out of range persisted priority rejected");
    c.priority=1;c.secretLength=1;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_INVALID,"metadata-only operation cannot smuggle secret mutation");
    c.secretLength=0;c.profileId="missing";
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_NOT_FOUND,"unknown stable ID rejected");
    c.kind=BS_PROFILE_MIGRATE;c.profileId=NULL;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_INVALID,"already-versioned store cannot be remigrated");
    c.kind=999;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_INVALID,"unknown mutation rejected");
    check(load(&f).generation==d.generation && fileCount(f.store.credentials)==1,"invalid operations leave original store untouched");
    memset(&c,0,sizeof(c));c.kind=BS_PROFILE_FORGET;c.expectedGeneration=d.generation;c.profileId=d.entries[0].network.id;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_OK && o.retirement.count==1,"forget last protected profile creates retirement obligation");
    d=load(&f);check(!d.count && fileCount(f.store.credentials)==1,"final forget keeps runtime-held secret until explicit retirement");
    struct BSProfileRetirement token=o.retirement;
    check(BSProfileStoreRetire(&f.store,&token,d.generation)==BS_PROFILE_OK && !fileCount(f.store.credentials),"final protected credential retired only after caller confirms runtime generation");
    BSProfileStoreClose(&f.store);
    check(BSProfileStoreOpen(f.root,&f.store)==BS_PROFILE_OK && BSProfileStoreRetire(&f.store,&token,d.generation)==BS_PROFILE_INVALID,"retirement tokens invalid across reopen/restart");
    stop(&f);
}
static void limitsAndCrash(void) {
    struct Fixture f;start(&f,1);
    for(unsigned i=0;i<32;++i){char ssid[3];snprintf(ssid,sizeof(ssid),"%02x",i);create(&f,0,ssid);}
    struct BSProfileDocument d=load(&f);struct BSProfileChange c={.kind=BS_PROFILE_CREATE,.expectedGeneration=d.generation};strcpy(c.profile.ssid,"ffff");
    struct BSProfileOutcome o;check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_INVALID && load(&f).count==32,"profile count limit enforced in production transaction");stop(&f);
    const enum BSProfileBoundary crashes[]={BS_PROFILE_METADATA_RENAME,BS_PROFILE_AFTER_RENAME};
    for(unsigned i=0;i<2;++i) {
        start(&f,1);create(&f,1,"00ff");d=load(&f);
        memset(&c,0,sizeof(c));c.kind=BS_PROFILE_REPLACE_SECRET;c.expectedGeneration=d.generation;c.profileId=d.entries[0].network.id;c.secret=(const unsigned char *)"replacement-password";c.secretLength=20;
        struct Fault state={.first=crashes[i],.crash=1};BSProfileStoreSetFault(&f.store,fault,&state);
        pid_t child=fork();check(child>=0,"fork isolated crash fixture");
        if(!child){BSProfileStoreApply(&f.store,&c,NULL,NULL,&o);_exit(87);}
        int status;check(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==86,"crash at actual publication boundary");
        BSProfileStoreSetFault(&f.store,NULL,NULL);struct BSProfileDocument visible=load(&f);
        check(visible.generation==d.generation+i && fileCount(f.store.credentials)==2 &&
            secretEquals(&f,d.entries[0].credentialId,"original-password"),"crash leaves old/new canonical whole and all potentially live secret references retained");
        check(BSProfileStoreRecover(&f.store)==BS_PROFILE_OK,"restart-style validation/resync accepts complete canonical state");stop(&f);
    }
}
/* 802.1X: the CA and client identity are companions of the credential
 * revision; they follow it through replacement, retirement and aborts. */
static const char storePem[]="-----BEGIN CERTIFICATE-----\nMIIBfixture\n-----END CERTIFICATE-----\n";
static int companion(struct Fixture *f,const char *credential,const char *suffix,const void *bytes,size_t length) {
    char name[65];if(BSEnterpriseCompanion(credential,suffix,name))return -1;
    int fd=openat(f->store.credentials,name,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return 0;
    unsigned char buffer[BS_ENTERPRISE_FILE_MAX+1];ssize_t n=read(fd,buffer,sizeof(buffer));
    int ok=BSPrivateFileValid(fd,0600) && n==(ssize_t)length && !memcmp(buffer,bytes,length);
    close(fd);return ok?1:-1;
}
static void enterprise(void) {
    struct Fixture f;start(&f,1);
    unsigned char client[600];memset(client,0,sizeof(client));client[0]=0x30;client[1]=0x82;client[300]=0x55;
    struct BSProfileDocument d=load(&f);struct BSProfileOutcome o;
    struct BSProfileChange c={.kind=BS_PROFILE_CREATE,.expectedGeneration=d.generation};
    c.profile.mode=BS_PROFILE_MODE_EAP_WPA3;strcpy(c.profile.ssid,"636f7270");
    c.enterprise.method=BS_EAP_TLS;c.enterprise.ca=BS_EAP_CA_FILE;strcpy(c.enterprise.identity,"host/laptop");
    strcpy(c.enterprise.serverName,"radius.corp.example");
    c.secret=(const unsigned char *)"p12-passphrase";c.secretLength=14;
    c.ca=(const unsigned char *)storePem;c.caLength=sizeof(storePem)-1;
    /* Binary PKCS#12 with NUL bytes is stored as given. */
    c.client=client;c.clientLength=sizeof(client);
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_OK && o.commitState==BS_PROFILE_COMMITTED,"create EAP-TLS profile");
    d=load(&f);check(d.count==1 && d.entries[0].enterprise.method==BS_EAP_TLS &&
                     !strcmp(d.entries[0].enterprise.identity,"host/laptop"),"enterprise metadata persists");
    char first[65];strcpy(first,d.entries[0].credentialId);
    check(secretEquals(&f,first,"p12-passphrase") && companion(&f,first,"ca",storePem,sizeof(storePem)-1)==1 &&
          companion(&f,first,"key",client,sizeof(client))==1 && fileCount(f.store.credentials)==3,"revision has secret, CA and identity");
    /* A missing CA refused unless validation is explicitly off. */
    c.expectedGeneration=d.generation;c.caLength=0;c.ca=NULL;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_INVALID && o.commitState==BS_PROFILE_NOT_COMMITTED,"CA=file without anchors refused");
    c.ca=(const unsigned char *)storePem;c.caLength=sizeof(storePem)-1;
    /* A new passphrase keeps the files under the new revision. */
    struct BSProfileChange r={.kind=BS_PROFILE_REPLACE_SECRET,.expectedGeneration=d.generation,.profileId=d.entries[0].network.id};
    r.secret=(const unsigned char *)"new-passphrase";r.secretLength=14;
    check(BSProfileStoreApply(&f.store,&r,NULL,NULL,&o)==BS_PROFILE_OK && o.retirement.count==1 &&
          !strcmp(o.retirement.credentialIds[0],first),"replace passphrase");
    d=load(&f);char second[65];strcpy(second,d.entries[0].credentialId);
    check(strcmp(first,second) && secretEquals(&f,second,"new-passphrase") &&
          companion(&f,second,"ca",storePem,sizeof(storePem)-1)==1 && companion(&f,second,"key",client,sizeof(client))==1,
          "companions copied to the new revision");
    check(BSProfileStoreRetire(&f.store,&o.retirement,d.generation)==BS_PROFILE_OK && fileCount(f.store.credentials)==3 &&
          !companion(&f,first,"ca",NULL,0) && !companion(&f,first,"key",NULL,0),"retirement removes the old revision's companions");
    /* An abort after the companions were written leaves nothing behind. */
    struct Fault x={.first=BS_PROFILE_METADATA_CREATE};BSProfileStoreSetFault(&f.store,fault,&x);
    c.kind=BS_PROFILE_REPLACE;c.profileId=d.entries[0].network.id;c.expectedGeneration=d.generation;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_IO && !o.orphanCleanupPending &&
          fileCount(f.store.credentials)==3,"aborted replacement removes its companions");
    BSProfileStoreSetFault(&f.store,NULL,NULL);
    /* Switch to PEAP with system roots: no companions remain after retirement. */
    c.enterprise.method=BS_EAP_PEAP;c.enterprise.phase2=BS_EAP_PHASE2_MSCHAPV2;c.enterprise.ca=BS_EAP_CA_SYSTEM;
    c.ca=NULL;c.caLength=0;c.client=NULL;c.clientLength=0;c.secret=(const unsigned char *)"peap-password";c.secretLength=13;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_OK,"replace with PEAP");
    d=load(&f);check(BSProfileStoreRetire(&f.store,&o.retirement,d.generation)==BS_PROFILE_OK &&
                     fileCount(f.store.credentials)==1,"PEAP revision is the password only");
    /* A missing companion makes the store invalid, not silently insecure. */
    c.enterprise.ca=BS_EAP_CA_FILE;c.ca=(const unsigned char *)storePem;c.caLength=sizeof(storePem)-1;c.expectedGeneration=d.generation;
    check(BSProfileStoreApply(&f.store,&c,NULL,NULL,&o)==BS_PROFILE_OK,"replace with PEAP and CA file");
    d=load(&f);char name[65];check(!BSEnterpriseCompanion(d.entries[0].credentialId,"ca",name) &&
                                   !unlinkat(f.store.credentials,name,0),"remove CA behind the store");
    struct BSProfileDocument broken;check(BSProfileStoreLoad(&f.store,&broken)==BS_PROFILE_INVALID_STORE,"missing CA invalidates the store");
    writeFile(f.store.credentials,name,"not a certificate");
    check(BSProfileStoreLoad(&f.store,&broken)==BS_PROFILE_INVALID_STORE,"corrupt CA invalidates the store");
    stop(&f);
}
int main(int argc,char **argv) {
    if(geteuid()==0){fputs("Run profile store fixtures without root\n",stderr);return 1;}
    check(argc==2 && strlen(argv[1])<100,"private fixture parent argument required");
    int parent=BSSecretOpen(argv[1]);check(parent>=0,"fixture parent has production-safe ancestors (not world-writable /tmp)");close(parent);
    fixtureBase=argv[1];
    ordinary();
    const enum BSProfileBoundary failures[]={BS_PROFILE_READ_OPEN,BS_PROFILE_READ_DATA,
        BS_PROFILE_SECRET_CREATE,BS_PROFILE_SECRET_WRITE,BS_PROFILE_SECRET_FILE_SYNC,BS_PROFILE_SECRET_CLOSE,BS_PROFILE_SECRET_DIRECTORY_SYNC,
        BS_PROFILE_METADATA_CREATE,BS_PROFILE_METADATA_WRITE,BS_PROFILE_METADATA_FILE_SYNC,BS_PROFILE_METADATA_CLOSE,
        BS_PROFILE_BEFORE_PUBLISH,BS_PROFILE_METADATA_RENAME,BS_PROFILE_AFTER_RENAME,BS_PROFILE_METADATA_DIRECTORY_SYNC,BS_PROFILE_AFTER_DIRECTORY_SYNC};
    for(unsigned i=0;i<sizeof(failures)/sizeof(failures[0]);++i)failure(failures[i]);
    enterprise();
    cleanupFailures();legacyAndValidation();caseAliases();inputValidation();limitsAndCrash();
    printf("PASS ProfileStoreTests checks=%u\n",checks);return 0;
}
