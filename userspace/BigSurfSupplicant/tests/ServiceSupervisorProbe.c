/* SPDX-License-Identifier: BSD-3-Clause */
/* Harmless offline child for ServiceSupervisorTests; never packaged. It is
 * installed as <root>/bin/wpa_supplicant inside a private test root, records
 * what it inherited, then behaves according to <root>/runtime/probe.mode.
 * It touches no network, radio, launchd or system configuration. */
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
extern char **environ;

int main(int argc,char **argv) {
    /* Inventory descriptors before this process opens anything itself. */
    int inventory[64],openCount=0,lockFD=-1,lockShared=0,lockExclusive=0;
    const int limit=getdtablesize();
    for(int fd=0;fd<limit;++fd)if(fcntl(fd,F_GETFD)>=0 && openCount<64)inventory[openCount++]=fd;
    const char *runtime=getenv("TMPDIR");
    if(!runtime || strlen(runtime)<9 || strlen(runtime)>200 || strcmp(runtime+strlen(runtime)-8,"/runtime"))return 90;
    char root[256],path[300];snprintf(root,sizeof(root),"%.*s",(int)(strlen(runtime)-8),runtime);

    snprintf(path,sizeof(path),"%s/service.lock",runtime);struct stat wanted;
    if(!stat(path,&wanted))for(int i=0;i<openCount;++i) {
        struct stat actual;int fd=inventory[i];
        if(fd>2 && !fstat(fd,&actual) && actual.st_dev==wanted.st_dev && actual.st_ino==wanted.st_ino &&
           !(fcntl(fd,F_GETFD)&FD_CLOEXEC))lockFD=fd;
    }
    /* Same open file description as the parent's lock: re-asserting succeeds,
     * while a fresh description must be refused because the lock is held. */
    if(lockFD>=0)lockShared=!flock(lockFD,LOCK_EX|LOCK_NB);
    int fresh=open(path,O_RDWR|O_CLOEXEC|O_NOFOLLOW);
    if(fresh>=0){lockExclusive=flock(fresh,LOCK_EX|LOCK_NB)<0 && errno==EWOULDBLOCK;close(fresh);}

    char executable[300],config[300];
    snprintf(executable,sizeof(executable),"%s/bin/wpa_supplicant",root);
    snprintf(config,sizeof(config),"%s/runtime/station.conf",root);
    int args=argc==8 && !strcmp(argv[0],executable) && !strcmp(argv[1],"-D") && !strcmp(argv[2],"bigsurf") &&
        !strcmp(argv[3],"-i") && !strcmp(argv[4],"en7") && !strcmp(argv[5],"-c") && !strcmp(argv[6],config) &&
        !strcmp(argv[7],"-q") && !argv[8];
    char tmpdir[300];snprintf(tmpdir,sizeof(tmpdir),"TMPDIR=%s",runtime);
    int count=0;while(environ[count])++count;
    int environment=count==3 && !strcmp(environ[0],"PATH=/usr/bin:/bin") && !strcmp(environ[1],"LANG=C") &&
        !strcmp(environ[2],tmpdir);
    struct rlimit core;int cores=!getrlimit(RLIMIT_CORE,&core) && !core.rlim_cur && !core.rlim_max;
    mode_t mask=umask(0077);
    sigset_t blocked;int maskEmpty=!sigprocmask(SIG_SETMASK,NULL,&blocked);
    unsigned nonDefault=0;
    for(int sig=1;sig<NSIG;++sig) {
        if(sigismember(&blocked,sig))maskEmpty=0;
        struct sigaction action;
        if(sig!=SIGKILL && sig!=SIGSTOP && (sigaction(sig,NULL,&action) || action.sa_handler!=SIG_DFL))nonDefault|=1U<<sig;
    }
    char mode[32]={0};snprintf(path,sizeof(path),"%s/probe.mode",runtime);
    int modeFD=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(modeFD>=0){ssize_t n=read(modeFD,mode,sizeof(mode)-1);close(modeFD);if(n<0)mode[0]=0;mode[strcspn(mode,"\r\n")]=0;}

    char report[1024];int used=snprintf(report,sizeof(report),
        "pid %d\nppid %d\nargs %d\nenv %d\ncore %d\numask %o\nmask %d\nnondefault %x\nlockfd %d\nshared %d\nexclusive %d\nmode %s\nfds",
        getpid(),getppid(),args,environment,cores,(unsigned)mask,maskEmpty,nonDefault,lockFD,lockShared,lockExclusive,mode);
    for(int i=0;i<openCount && used<(int)sizeof(report)-16;++i)used+=snprintf(report+used,sizeof(report)-(size_t)used," %d",inventory[i]);
    for(int fd=0;fd<=2 && used<(int)sizeof(report)-64;++fd) {
        struct stat s;if(fstat(fd,&s)){s.st_dev=0;s.st_ino=0;}
        used+=snprintf(report+used,sizeof(report)-(size_t)used,"\nstdio%d %lld:%llu",fd,(long long)s.st_dev,(unsigned long long)s.st_ino);
    }
    used+=snprintf(report+used,sizeof(report)-(size_t)used,"\nend\n");
    /* Publish atomically so the harness never parses a partial report. */
    char temporary[300],final[300];
    snprintf(temporary,sizeof(temporary),"%s/probe.report.%d",runtime,getpid());
    snprintf(final,sizeof(final),"%s/probe.report",runtime);
    int out=open(temporary,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
    if(out<0)return 92;
    int written=write(out,report,(size_t)used)==used;
    if(close(out) || !written || rename(temporary,final)){unlink(temporary);return 93;}

    if(!strcmp(mode,"streams")) {
        if(write(STDOUT_FILENO,"child stdout\n",13)!=13 || write(STDERR_FILENO,"child stderr\n",13)!=13)return 97;
        for(;;)pause();
    }
    if(!strcmp(mode,"exit"))return 0;
    if(!strcmp(mode,"crash"))_exit(42);
    if(!strcmp(mode,"selfterm")){kill(getpid(),SIGTERM);for(;;)pause();}
    if(!strcmp(mode,"ignore")) {
        struct sigaction action;memset(&action,0,sizeof(action));action.sa_handler=SIG_IGN;
        sigemptyset(&action.sa_mask);if(sigaction(SIGTERM,&action,NULL))return 94;
        /* Acknowledge only after SIG_IGN is installed. */
        snprintf(path,sizeof(path),"%s/probe.ignoring",runtime);
        int ack=open(path,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);if(ack<0)return 95;close(ack);
        for(;;)pause();
    }
    if(!strcmp(mode,"hold"))for(;;)pause();
    return 96;
}
