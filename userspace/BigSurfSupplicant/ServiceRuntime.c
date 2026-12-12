/* SPDX-License-Identifier: BSD-3-Clause */
#include "ServiceRuntime.h"
#include "ProfileStore.h"
#include "SecretStore.h"
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <dirent.h>
#include <spawn.h>
#include <signal.h>

static int binaryOK(const char *root) {
    char path[160];snprintf(path,sizeof(path),"%s/bin",root);
    int dir=BSSecretOpen(path);if(dir<0)return 0;
    int fd=openat(dir,"wpa_supplicant",O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    int ok=fd>=0 && BSPrivateFileValid(fd,0700);if(fd>=0)close(fd);close(dir);return ok;
}
static int writeConfig(int directory,const char *text) {
    int old=openat(directory,"station.conf",O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(old>=0){int ok=BSPrivateFileValid(old,0600);close(old);if(!ok)return -1;}
    else if(errno!=ENOENT)return -1;
    unsigned char random[16];arc4random_buf(random,sizeof(random));char temporary[38]=".cfg-";
    for(unsigned i=0;i<16;++i)snprintf(temporary+5+i*2,3,"%02x",random[i]);
    int fd=openat(directory,temporary,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);if(fd<0)return -1;
    int ok=!fchmod(fd,0600);size_t written=0,length=strlen(text);
    while(ok && written<length) {
        ssize_t n=write(fd,text+written,length-written);if(n<0 && errno==EINTR)continue;
        if(n<=0){ok=0;break;}written+=(size_t)n;
    }
    if(ok)ok=!fsync(fd);if(close(fd))ok=0;
    if(ok)ok=!renameat(directory,temporary,directory,"station.conf");
    if(!ok)unlinkat(directory,temporary,0);if(ok)ok=!fsync(directory);return ok?0:-1;
}
int BSServiceWriteConfig(const struct BSServiceRuntime *runtime,const char *text) {
    if(!runtime || runtime->lock<0 || !text || strlen(text)>=BS_SERVICE_CONFIG_MAX ||
       !BSServiceRootValid(runtime->root) || strstr(text,"psk=\"") || strstr(text,"password="))return -1;
    char path[160];snprintf(path,sizeof(path),"%s/runtime",runtime->root);
    int state=BSSecretOpen(path);if(state<0)return -1;
    int result=writeConfig(state,text);close(state);return result;
}
static int controlDirectory(const char *root,int state) {
    if(mkdirat(state,"control",0700) && errno!=EEXIST)return -1;
    int fd=openat(state,"control",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);if(fd<0)return -1;
    struct stat s;int ok=!fstat(fd,&s) && s.st_uid==geteuid() &&
        ((s.st_mode&07777)==0700 || (s.st_mode&07777)==0770);
    /* Upstream chmods its control directory to 0770; its private 0700 parent
     * remains the access boundary. Restore 0700 while validating a restart. */
    if(ok)ok=!fchmod(fd,0700);
    DIR *entries=ok?fdopendir(fd):NULL;
    if(!entries){close(fd);return -1;}
    struct dirent *entry;errno=0;
    while((entry=readdir(entries))) {
        if(!strcmp(entry->d_name,".") || !strcmp(entry->d_name,".."))continue;
        if(!BSServiceInterfaceValid(entry->d_name) || fstatat(fd,entry->d_name,&s,AT_SYMLINK_NOFOLLOW) ||
           !S_ISSOCK(s.st_mode) || s.st_uid!=geteuid() || s.st_nlink!=1){ok=0;break;}
        errno=0;
    }
    if(!entry && errno)ok=0;closedir(entries);
    char path[160];snprintf(path,sizeof(path),"%s/runtime/control",root);
    fd=ok?BSSecretOpen(path):-1;if(fd<0)return -1;close(fd);return 0;
}
void BSServiceClose(struct BSServiceRuntime *runtime) {
    if(runtime->lock>=0)close(runtime->lock);runtime->lock=-1;
}
int BSServicePrepare(const char *root,struct BSServiceRuntime *runtime) {
    int rootDirectory=-1,state=-1,lock=-1,ok=0;
    struct BSProfileStore profiles={.directory=-1,.credentials=-1,.lock=-1};
    struct BSProfileDocument document;
    char text[BS_SERVICE_CONFIG_MAX];
    runtime->lock=-1;runtime->requiresDirectedScan=0;runtime->root[0]=0;
    if(!BSServiceRootValid(root))return -1;
    struct rlimit cores={0,0};if(setrlimit(RLIMIT_CORE,&cores))return -1;
    rootDirectory=BSSecretOpen(root);if(rootDirectory<0)goto cleanup;
    if(mkdirat(rootDirectory,"runtime",0700) && errno!=EEXIST)goto cleanup;
    char runtimePath[160];snprintf(runtimePath,sizeof(runtimePath),"%s/runtime",root);
    state=BSSecretOpen(runtimePath);if(state<0)goto cleanup;
    lock=openat(state,"service.lock",O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK,0600);
    if(lock<0 || !BSPrivateFileValid(lock,0600) || flock(lock,LOCK_EX|LOCK_NB))goto cleanup;

    /* The instance lock is established before the profile store opens or reads
     * canonical metadata and credentials. The profile lock is temporary and is
     * released while the instance lock remains held. */
    if(BSProfileStoreOpen(root,&profiles)!=BS_PROFILE_OK)goto cleanup;
    if(BSProfileStoreLoad(&profiles,&document)!=BS_PROFILE_OK)goto cleanup;
    for(unsigned i=0;i<document.count;++i)
        if(document.entries[i].network.hidden)runtime->requiresDirectedScan=1;
    if(BSProfileRender(&document,root,0,text,sizeof(text)) || !binaryOK(root) ||
       controlDirectory(root,state) || writeConfig(state,text))goto cleanup;
    ok=1;
cleanup:
    BSProfileStoreClose(&profiles);
    if(rootDirectory>=0)close(rootDirectory);
    if(state>=0)close(state);
    if(!ok) {
        if(lock>=0)close(lock);
        runtime->requiresDirectedScan=0;
        return -1;
    }
    runtime->lock=lock;strcpy(runtime->root,root);return 0;
}
static int spawnFailed(int error) {errno=error;return -1;}
int BSServiceSpawn(struct BSServiceRuntime *runtime,const char *interfaceName,pid_t *child) {
    if(child)*child=0;
    if(!runtime || !child || runtime->lock<=STDERR_FILENO || !BSServiceInterfaceValid(interfaceName) ||
       !BSServiceRootValid(runtime->root))return spawnFailed(EINVAL);
    /* Prepare established the process-wide core limit; refuse to start a
     * credential-handling child if anything raised it since. */
    struct rlimit cores;
    if(getrlimit(RLIMIT_CORE,&cores) || cores.rlim_cur || cores.rlim_max)return spawnFailed(EPERM);
    if(!binaryOK(runtime->root))return spawnFailed(EACCES);
    char executable[160],config[160],temporary[192],runtimePath[160];
    snprintf(executable,sizeof(executable),"%s/bin/wpa_supplicant",runtime->root);
    snprintf(config,sizeof(config),"%s/runtime/station.conf",runtime->root);
    snprintf(temporary,sizeof(temporary),"TMPDIR=%s/runtime",runtime->root);
    snprintf(runtimePath,sizeof(runtimePath),"%s/runtime",runtime->root);
    int state=BSSecretOpen(runtimePath);if(state<0)return spawnFailed(EACCES);
    int configFD=openat(state,"station.conf",O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    int configOK=configFD>=0 && BSPrivateFileValid(configFD,0600);
    if(configFD>=0)close(configFD);close(state);if(!configOK)return spawnFailed(EACCES);
    /* Re-asserting LOCK_EX on our own open file description is a no-op while the
     * lock is held and fails if the descriptor no longer owns the instance. */
    if(!BSPrivateFileValid(runtime->lock,0600) || flock(runtime->lock,LOCK_EX|LOCK_NB))return spawnFailed(EBADF);

    posix_spawn_file_actions_t actions;posix_spawnattr_t attributes;
    int actionsReady=0,attributesReady=0,error=0;
    if((error=posix_spawn_file_actions_init(&actions)))goto done;
    actionsReady=1;
    /* CLOEXEC_DEFAULT closes every descriptor not named here. Standard streams
     * are inherited when open (launchd supplies them) or replaced by /dev/null;
     * the service lock is the only other descriptor and keeps its number. */
    for(int fd=STDIN_FILENO;fd<=STDERR_FILENO && !error;++fd)
        error=fcntl(fd,F_GETFD)>=0?posix_spawn_file_actions_addinherit_np(&actions,fd):
            posix_spawn_file_actions_addopen(&actions,fd,"/dev/null",fd?O_WRONLY:O_RDONLY,0);
    /* launchd routes stderr to the existing WiFi log; hostap diagnostics use
     * line-buffered stdout. Keep both on that log without enabling debug. */
    if(!error)error=posix_spawn_file_actions_adddup2(&actions,STDERR_FILENO,STDOUT_FILENO);
    if(!error)error=posix_spawn_file_actions_addinherit_np(&actions,runtime->lock);
    if(error)goto done;
    if((error=posix_spawnattr_init(&attributes)))goto done;
    attributesReady=1;
    /* The supervisor may block or handle SIGTERM/SIGCHLD/SIGPIPE; the child
     * starts with an empty mask and every catchable signal at SIG_DFL. The
     * child stays in the daemon's process group so launchd's job teardown also
     * reaches it if the supervisor dies. */
    sigset_t empty,defaults;sigemptyset(&empty);sigfillset(&defaults);
    short flags=POSIX_SPAWN_CLOEXEC_DEFAULT|POSIX_SPAWN_SETSIGMASK|POSIX_SPAWN_SETSIGDEF;
    if((error=posix_spawnattr_setflags(&attributes,flags)) || (error=posix_spawnattr_setsigmask(&attributes,&empty)) ||
       (error=posix_spawnattr_setsigdefault(&attributes,&defaults)))goto done;
    /* Must stay identical to BSServiceExec's vector and environment. */
    char *arguments[]={executable,"-D","bigsurf","-i",(char *)interfaceName,"-c",config,"-q",NULL};
    char *environment[]={"PATH=/usr/bin:/bin","LANG=C",temporary,NULL};
    /* posix_spawn has no umask attribute; the child inherits the process
     * umask. The service policy is 0077 process-wide (as BSServiceExec sets for
     * its image), so this is set and left in place rather than toggled, which
     * would race other threads creating files. */
    umask(0077);
    pid_t spawned=0;
    if((error=posix_spawn(&spawned,executable,&actions,&attributes,arguments,environment)))goto done;
    *child=spawned;
done:
    if(attributesReady)posix_spawnattr_destroy(&attributes);
    if(actionsReady)posix_spawn_file_actions_destroy(&actions);
    return error?spawnFailed(error):0;
}
int BSServiceExec(struct BSServiceRuntime *runtime,const char *interfaceName) {
    if(runtime->lock<0 || !BSServiceInterfaceValid(interfaceName) || !binaryOK(runtime->root))return -1;
    char executable[160],config[160],temporary[192];
    snprintf(executable,sizeof(executable),"%s/bin/wpa_supplicant",runtime->root);
    snprintf(config,sizeof(config),"%s/runtime/station.conf",runtime->root);
    snprintf(temporary,sizeof(temporary),"TMPDIR=%s/runtime",runtime->root);
    /* Foreground exec preserves launchd's PID and direct SIGTERM delivery.
     * One intentionally inherited fd holds the instance lock. */
    const int limit=getdtablesize();if(limit<0)return -1;
    for(int fd=3;fd<limit;++fd)if(fd!=runtime->lock) {
        int flags=fcntl(fd,F_GETFD);
        if(flags<0){if(errno==EBADF)continue;return -1;}
        if(fcntl(fd,F_SETFD,flags|FD_CLOEXEC))return -1;
    }
    if(fcntl(runtime->lock,F_SETFD,0))return -1;
    char *args[]={executable,"-D","bigsurf","-i",(char *)interfaceName,"-c",config,"-q",NULL};
    char *environment[]={"PATH=/usr/bin:/bin","LANG=C",temporary,NULL};
    umask(0077);execve(executable,args,environment);
    fcntl(runtime->lock,F_SETFD,FD_CLOEXEC);return -1;
}
