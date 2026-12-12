/* SPDX-License-Identifier: BSD-3-Clause */
#include "../ServiceRuntime.h"
#include "../ProfileStore.h"
#include "../SecretStore.h"
#include <sys/stat.h>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
static char fixture[128];
static void check(int yes,const char *why) {
    ++checks;if(!yes){fprintf(stderr,"FAIL %s\n",why);exit(1);}
}
static void writeFile(const char *path,const char *text,mode_t mode) {
    int fd=open(path,O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW|O_CLOEXEC,mode);
    check(fd>=0 && !fchmod(fd,mode),"create private runtime fixture file");
    size_t length=strlen(text);check(write(fd,text,length)==(ssize_t)length && !close(fd),"write runtime fixture file");
}
static void makeRoot(char root[128]) {
    check(snprintf(root,128,"%s/case.XXXXXX",fixture)>0,"construct runtime fixture path");
    check(mkdtemp(root)!=NULL && !chmod(root,0700),"create private runtime fixture");
    char path[160];snprintf(path,sizeof(path),"%s/credentials",root);check(!mkdir(path,0700),"create credentials fixture");
    snprintf(path,sizeof(path),"%s/bin",root);check(!mkdir(path,0700),"create binary fixture");
    snprintf(path,sizeof(path),"%s/bin/wpa_supplicant",root);writeFile(path,"not executed\n",0700);
}
static void prepare(struct BSServiceRuntime *runtime,const char *root,int expected,const char *why) {
    check((BSServicePrepare(root,runtime)==0)==expected,why);
}
static void checkLockReleased(const char *root) {
    char path[160];snprintf(path,sizeof(path),"%s/runtime/service.lock",root);
    int fd=open(path,O_RDWR|O_CLOEXEC|O_NOFOLLOW);check(fd>=0,"open service lock after rejected prepare");
    check(!flock(fd,LOCK_EX|LOCK_NB),"failed startup releases service instance lock");close(fd);
}
static void cleanup(const char *root) {
    char path[160];
    snprintf(path,sizeof(path),"%s/credentials",root);
    DIR *credentials=opendir(path);check(credentials!=NULL,"open private fixture credentials for cleanup");
    struct dirent *entry;
    while((entry=readdir(credentials)))if(strcmp(entry->d_name,".") && strcmp(entry->d_name,"..")) {
        char file[200];snprintf(file,sizeof(file),"%s/%s",path,entry->d_name);check(!unlink(file),"remove owned fixture credential");
    }
    closedir(credentials);
    snprintf(path,sizeof(path),"%s/runtime/control",root);rmdir(path);
    snprintf(path,sizeof(path),"%s/runtime/station.conf",root);unlink(path);
    snprintf(path,sizeof(path),"%s/runtime/service.lock",root);unlink(path);
    snprintf(path,sizeof(path),"%s/runtime",root);rmdir(path);
    snprintf(path,sizeof(path),"%s/profiles.conf",root);unlink(path);
    snprintf(path,sizeof(path),"%s/profiles.lock",root);unlink(path);
    snprintf(path,sizeof(path),"%s/credentials",root);rmdir(path);
    snprintf(path,sizeof(path),"%s/bin/wpa_supplicant",root);unlink(path);
    snprintf(path,sizeof(path),"%s/bin",root);rmdir(path);
    check(!rmdir(root),"remove isolated runtime fixture");
}
static void createV2(const char *root,int empty,char credentialId[65]) {
    struct BSProfileStore store={.directory=-1,.credentials=-1,.lock=-1};
    check(BSProfileStoreOpen(root,&store)==BS_PROFILE_OK,"open fixture profile store");
    struct BSProfileChange change={.kind=BS_PROFILE_INITIALIZE};struct BSProfileOutcome outcome;
    check(BSProfileStoreApply(&store,&change,NULL,NULL,&outcome)==BS_PROFILE_OK,"initialize explicit v2 fixture");
    if(!empty) {
        struct BSProfileDocument document;check(BSProfileStoreLoad(&store,&document)==BS_PROFILE_OK,"load empty fixture before create");
        memset(&change,0,sizeof(change));change.kind=BS_PROFILE_CREATE;change.expectedGeneration=document.generation;
        change.profile.mode=1;strcpy(change.profile.ssid,"6c6162");
        change.secret=(const unsigned char *)"test-passphrase";change.secretLength=15;
        check(BSProfileStoreApply(&store,&change,NULL,NULL,&outcome)==BS_PROFILE_OK,"create protected v2 fixture profile");
        struct BSProfileDocument saved;check(BSProfileStoreLoad(&store,&saved)==BS_PROFILE_OK,"reload v2 fixture profile");
        strcpy(credentialId,saved.entries[0].credentialId);
        check(strcmp(credentialId,saved.entries[0].network.id)!=0,"fixture uses distinct credential revision");
    }
    BSProfileStoreClose(&store);
}
static void testV2AndEmpty(void) {
    char root[128],credential[65]={0};makeRoot(root);createV2(root,0,credential);
    struct BSServiceRuntime runtime;prepare(&runtime,root,1,"v2 profile startup succeeds");
    check(runtime.lock>=0 && !runtime.requiresDirectedScan,"runtime holds instance lock after validated startup");
    char path[160],text[BS_SERVICE_CONFIG_MAX];snprintf(path,sizeof(path),"%s/runtime/station.conf",root);
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);check(fd>=0,"read rendered startup config");
    ssize_t length=read(fd,text,sizeof(text)-1);close(fd);check(length>0,"read complete startup config");text[length]=0;
    char reference[96];snprintf(reference,sizeof(reference),"psk=ext:%s\n",credential);
    check(strstr(text,reference)!=NULL && !strstr(text,"test-passphrase"),"startup renders distinct credential revision without secret bytes");
    BSServiceClose(&runtime);checkLockReleased(root);cleanup(root);

    memset(credential,0,sizeof(credential));makeRoot(root);createV2(root,1,credential);
    prepare(&runtime,root,1,"explicit empty v2 store starts idle");
    snprintf(path,sizeof(path),"%s/runtime/station.conf",root);fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    check(fd>=0,"empty-store config exists");length=read(fd,text,sizeof(text)-1);close(fd);check(length>0,"empty-store config readable");text[length]=0;
    check(strstr(text,"update_config=0\n") && !strstr(text,"network={"),"zero-profile store renders globals-only idle config");
    BSServiceClose(&runtime);checkLockReleased(root);cleanup(root);
}
static void testLegacyAndInvalid(void) {
    char root[128];makeRoot(root);char path[160];snprintf(path,sizeof(path),"%s/credentials/legacy",root);
    writeFile(path,"legacy-password",0600);
    snprintf(path,sizeof(path),"%s/profiles.conf",root);writeFile(path,"network legacy wpa2 6c6162 0 0\n",0600);
    struct BSServiceRuntime runtime;prepare(&runtime,root,1,"valid legacy store starts without implicit migration");
    snprintf(path,sizeof(path),"%s/runtime/station.conf",root);int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    char text[BS_SERVICE_CONFIG_MAX];ssize_t length=read(fd,text,sizeof(text)-1);close(fd);check(length>0,"legacy rendered config readable");text[length]=0;
    check(strstr(text,"id_str=\"legacy\"\n") && strstr(text,"psk=ext:legacy\n"),"legacy format retains stable and credential references");
    BSServiceClose(&runtime);checkLockReleased(root);cleanup(root);

    makeRoot(root);snprintf(path,sizeof(path),"%s/profiles.conf",root);writeFile(path,"bigsurf-profiles 2 1\nprofile broken open 6c61 0 +1 -\n",0600);
    prepare(&runtime,root,0,"invalid v2 metadata rejects startup");checkLockReleased(root);cleanup(root);

    makeRoot(root);prepare(&runtime,root,0,"missing metadata is not silently initialized");checkLockReleased(root);cleanup(root);
}
static void testStoreLockFailureCleanup(void) {
    char root[128];makeRoot(root);char path[160];snprintf(path,sizeof(path),"%s/profiles.conf",root);
    createV2(root,1,(char[65]){0});
    snprintf(path,sizeof(path),"%s/profiles.lock",root);int profileLock=open(path,O_RDWR|O_CLOEXEC|O_NOFOLLOW);
    check(profileLock>=0 && !flock(profileLock,LOCK_EX|LOCK_NB),"hold profile store lock for contention fixture");
    struct BSServiceRuntime runtime;prepare(&runtime,root,0,"profile lock contention rejects startup");
    close(profileLock);checkLockReleased(root);cleanup(root);
}
int main(int argc,char **argv) {
    check(geteuid()!=0,"runtime fixture must run without root");
    check(argc==2 && strlen(argv[1])<100,"private runtime fixture parent required");
    snprintf(fixture,sizeof(fixture),"%s",argv[1]);
    testV2AndEmpty();testLegacyAndInvalid();testStoreLockFailureCleanup();
    printf("PASS ServiceRuntimeTests checks=%u\n",checks);return 0;
}
