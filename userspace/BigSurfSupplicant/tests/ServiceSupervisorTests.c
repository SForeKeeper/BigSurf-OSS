/* SPDX-License-Identifier: BSD-3-Clause */
/* Host tests for BSServiceSpawn and the single-child supervisor. Each case
 * uses a fresh owner-private service root below the fixture parent given on
 * the command line, with the compiled harmless ServiceSupervisorProbe
 * installed as bin/wpa_supplicant. Real child processes; no root, radio,
 * launchd, network service or system configuration. */
#include "../ServiceRuntime.h"
#include "../ServiceSupervisor.h"
#include "../ProfileStore.h"
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <libproc.h>
#include <pthread.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdatomic.h>

#define WAIT_MS 10000U
static unsigned checks,spawned;
static char fixture[128],probe[256];
/* On failure, SIGKILL and reap this harness's own (still unreaped, hence
 * PID-safe) children so a failing run never leaves probes behind. */
static void killChildren(void) {
    pid_t pids[64];int n=proc_listchildpids(getpid(),pids,sizeof(pids));
    for(int i=0;i<n && i<64;++i){int status;kill(pids[i],SIGKILL);waitpid(pids[i],&status,0);}
}
static void check(int yes,const char *why) {
    ++checks;if(!yes){fprintf(stderr,"FAIL %s (errno=%d)\n",why,errno);killChildren();exit(1);}
}
static uint64_t nowMs(void) {return clock_gettime_nsec_np(CLOCK_MONOTONIC)/1000000U;}
static void sleepMs(unsigned ms) {struct timespec t={ms/1000U,(long)(ms%1000U)*1000000L};while(nanosleep(&t,&t) && errno==EINTR);}
static int childCount(void) {pid_t pids[64];int n=proc_listchildpids(getpid(),pids,sizeof(pids));check(n>=0,"list child processes");return n;}

/* ---- fixture roots ---- */
static void writeText(const char *path,const char *text) {
    int fd=open(path,O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW|O_CLOEXEC,0600);
    check(fd>=0 && !fchmod(fd,0600),"create private harness file");
    size_t length=strlen(text);check(write(fd,text,length)==(ssize_t)length && !close(fd),"write private harness file");
}
static void installProbe(const char *to) {
    int input=open(probe,O_RDONLY|O_NOFOLLOW|O_CLOEXEC),output=open(to,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0700);
    check(input>=0 && output>=0,"open compiled probe and fixed binary path");char bytes[16384];ssize_t count;
    while((count=read(input,bytes,sizeof(bytes)))>0)check(write(output,bytes,(size_t)count)==count,"copy probe");
    check(count==0 && !fchmod(output,0700) && !close(input) && !close(output),"install probe as private 0700 binary");
}
static void makeRoot(char root[128]) {
    check(snprintf(root,128,"%s/r.XXXXXX",fixture)<128 && mkdtemp(root) && !chmod(root,0700),"create private service root");
    check(BSServiceRootValid(root),"fixture root satisfies production root policy");
    char path[192];snprintf(path,sizeof(path),"%s/credentials",root);check(!mkdir(path,0700),"create credentials directory");
    snprintf(path,sizeof(path),"%s/bin",root);check(!mkdir(path,0700),"create binary directory");
    snprintf(path,sizeof(path),"%s/bin/wpa_supplicant",root);installProbe(path);
    struct BSProfileStore store={.directory=-1,.credentials=-1,.lock=-1};
    check(BSProfileStoreOpen(root,&store)==BS_PROFILE_OK,"open empty profile store");
    struct BSProfileChange change={.kind=BS_PROFILE_INITIALIZE};struct BSProfileOutcome outcome;
    check(BSProfileStoreApply(&store,&change,NULL,NULL,&outcome)==BS_PROFILE_OK,"initialize explicit empty profile store");
    BSProfileStoreClose(&store);
}
static void removeTree(int parent,const char *name) {
    int fd=openat(parent,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);check(fd>=0,"open fixture directory for cleanup");
    DIR *entries=fdopendir(fd);check(entries!=NULL,"list fixture directory");struct dirent *entry;
    while((entry=readdir(entries))) {
        if(!strcmp(entry->d_name,".") || !strcmp(entry->d_name,".."))continue;
        struct stat s;check(!fstatat(fd,entry->d_name,&s,AT_SYMLINK_NOFOLLOW),"stat fixture entry");
        if(S_ISDIR(s.st_mode))removeTree(fd,entry->d_name);
        else check(!unlinkat(fd,entry->d_name,0),"remove fixture file");
    }
    closedir(entries);check(!unlinkat(parent,name,AT_REMOVEDIR),"remove fixture directory");
}
static void removeRoot(const char *root) {
    int parent=open(fixture,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);check(parent>=0,"open fixture parent");
    removeTree(parent,strrchr(root,'/')+1);close(parent);
}
static void prepare(const char *root,struct BSServiceRuntime *runtime) {
    check(!BSServicePrepare(root,runtime) && runtime->lock>STDERR_FILENO,"production Prepare succeeds on fixture root");
}
static void setMode(const char *root,const char *mode) {
    char path[192];snprintf(path,sizeof(path),"%s/runtime/probe.mode",root);writeText(path,mode);
    snprintf(path,sizeof(path),"%s/runtime/probe.report",root);check(!unlink(path) || errno==ENOENT,"clear stale probe report");
    snprintf(path,sizeof(path),"%s/runtime/probe.ignoring",root);check(!unlink(path) || errno==ENOENT,"clear stale probe acknowledgement");
}
static int waitFile(const char *root,const char *name) {
    char path[192];snprintf(path,sizeof(path),"%s/runtime/%s",root,name);
    for(uint64_t end=nowMs()+WAIT_MS;nowMs()<end;sleepMs(1))if(!access(path,F_OK))return 1;
    return 0;
}
static int lockBusy(const char *root) {
    char path[192];snprintf(path,sizeof(path),"%s/runtime/service.lock",root);
    int fd=open(path,O_RDWR|O_CLOEXEC|O_NOFOLLOW);check(fd>=0,"open service lock for ownership probe");
    int busy=flock(fd,LOCK_EX|LOCK_NB)<0;int saved=errno;close(fd);
    check(!busy || saved==EWOULDBLOCK,"lock probe fails only by contention");return busy;
}
static int waitState(struct BSServiceSupervisor *s,int wanted) {
    int state=-1;
    for(uint64_t end=nowMs()+WAIT_MS;nowMs()<end;sleepMs(1)){state=BSServiceSupervisorPoll(s);if(state==wanted || state<0)break;}
    return state;
}
static struct BSServiceChildResult result(struct BSServiceSupervisor *s) {
    struct BSServiceChildResult r;check(!BSServiceSupervisorResult(s,&r),"result available once EXITED");return r;
}
static pid_t start(struct BSServiceSupervisor *s,struct BSServiceRuntime *runtime) {
    check(!BSServiceSupervisorStart(s,runtime,"en7"),"start the single supplicant child");++spawned;
    pid_t pid=BSServiceSupervisorPid(s);check(pid>0 && pid!=getpid(),"supervisor reports a distinct child PID");
    return pid;
}

/* ---- probe report ---- */
static char reportText[2048];
static void loadReport(const char *root) {
    check(waitFile(root,"probe.report"),"child published its inheritance report");
    char path[192];snprintf(path,sizeof(path),"%s/runtime/probe.report",root);
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);check(fd>=0,"open child report");
    ssize_t n=read(fd,reportText,sizeof(reportText)-1);close(fd);check(n>0,"read child report");reportText[n]=0;
    check(strstr(reportText,"\nend\n")!=NULL,"report is complete");
}
static const char *field(const char *key) {
    static char value[256];char needle[40];snprintf(needle,sizeof(needle),"%s ",key);
    for(const char *line=reportText;*line;) {
        const char *end=strchr(line,'\n');if(!end)break;
        if(!strncmp(line,needle,strlen(needle))){size_t n=(size_t)(end-line)-strlen(needle);
            if(n>=sizeof(value))n=sizeof(value)-1;memcpy(value,line+strlen(needle),n);value[n]=0;return value;}
        line=end+1;
    }
    fprintf(stderr,"REPORT missing %s:\n%s",key,reportText);check(0,"report field present");return "";
}
static void identity(int fd,char out[64]) {
    struct stat s;if(fstat(fd,&s)){s.st_dev=0;s.st_ino=0;}snprintf(out,64,"%lld:%llu",(long long)s.st_dev,(unsigned long long)s.st_ino);
}
static void verifyReport(pid_t pid,int lock,const char *mode,const char *stdin0) {
    char expected[64];
    snprintf(expected,sizeof(expected),"%d",pid);check(!strcmp(field("pid"),expected),"report PID equals supervisor PID");
    snprintf(expected,sizeof(expected),"%d",getpid());check(!strcmp(field("ppid"),expected),"child parent is the supervisor process");
    check(!strcmp(field("args"),"1"),"exact production argv including argv[0] and config path");
    check(!strcmp(field("env"),"1"),"environment is exactly PATH, LANG and TMPDIR");
    check(!strcmp(field("core"),"1"),"core dumps disabled in child");
    check(!strcmp(field("umask"),"77"),"child umask is 0077");
    check(!strcmp(field("mask"),"1"),"child signal mask is empty");
    check(!strcmp(field("nondefault"),"0"),"every catchable signal is SIG_DFL in child");
    snprintf(expected,sizeof(expected),"%d",lock);check(!strcmp(field("lockfd"),expected),"lock inherited at the parent descriptor number");
    check(!strcmp(field("shared"),"1"),"child shares the parent's lock open file description");
    check(!strcmp(field("exclusive"),"1"),"instance lock is held while child runs");
    check(!strcmp(field("mode"),mode),"probe ran the requested mode");
    snprintf(expected,sizeof(expected),"0 1 2 %d",lock);
    if(strcmp(field("fds"),expected))fprintf(stderr,"fds expected '%s' got '%s'\n",expected,field("fds"));
    check(!strcmp(field("fds"),expected),"child holds only stdio and the service lock");
    char own[64];
    if(stdin0)check(!strcmp(field("stdio0"),stdin0),"stdin identity as expected");
    else{identity(0,own);check(!strcmp(field("stdio0"),own),"stdin inherited from supervisor");}
    identity(2,own);check(!strcmp(field("stdio1"),own),"stdout shares supervisor stderr log");
    identity(2,own);check(!strcmp(field("stdio2"),own),"stderr inherited from supervisor");
}

/* ---- cases ---- */
static void caught(int signal) {(void)signal;}
static void testIsolationLockAndStop(void) {
    char root[128];makeRoot(root);struct BSServiceRuntime runtime;prepare(root,&runtime);setMode(root,"hold");
    /* Hostile embedding state that must not leak into the child. */
    check(!setenv("BIGSURF_TEST_SENTINEL","must-not-survive",1) && !setenv("OPENSSL_CONF","/nonexistent",1),"set leak sentinels");
    int canary=open("/dev/null",O_RDONLY);check(canary>=0 && !(fcntl(canary,F_GETFD)&FD_CLOEXEC),"open inheritable canary descriptor");
    int highCanary=dup2(canary,60);check(highCanary==60,"place inheritable canary at a high descriptor");
    int cloexec=open("/dev/null",O_RDONLY|O_CLOEXEC);check(cloexec>=0,"open close-on-exec canary");
    struct sigaction ignore,handler,oldTerm,oldHup,oldPipe,oldUsr1;memset(&ignore,0,sizeof(ignore));ignore.sa_handler=SIG_IGN;
    memset(&handler,0,sizeof(handler));handler.sa_handler=caught;handler.sa_flags=SA_RESTART;
    check(!sigaction(SIGTERM,&ignore,&oldTerm) && !sigaction(SIGHUP,&ignore,&oldHup) && !sigaction(SIGPIPE,&ignore,&oldPipe) &&
          !sigaction(SIGUSR1,&handler,&oldUsr1),"install supervisor-side signal dispositions");
    sigset_t block,oldMask;sigemptyset(&block);sigaddset(&block,SIGTERM);sigaddset(&block,SIGHUP);sigaddset(&block,SIGUSR2);
    check(!pthread_sigmask(SIG_BLOCK,&block,&oldMask),"block signals in the supervisor thread");
    umask(022);
    struct BSServiceSupervisor s;BSServiceSupervisorInit(&s);
    check(BSServiceSupervisorPid(&s)==0 && BSServiceSupervisorPoll(&s)==BS_SERVICE_SUPERVISOR_IDLE,"fresh supervisor is idle");
    pid_t pid=start(&s,&runtime);
    mode_t after=umask(0077);check(after==0077,"Spawn leaves the documented process umask 0077");
    check(!pthread_sigmask(SIG_SETMASK,&oldMask,NULL) && !sigaction(SIGTERM,&oldTerm,NULL) && !sigaction(SIGHUP,&oldHup,NULL) &&
          !sigaction(SIGPIPE,&oldPipe,NULL) && !sigaction(SIGUSR1,&oldUsr1,NULL),"restore harness signal state");
    close(canary);close(highCanary);close(cloexec);unsetenv("BIGSURF_TEST_SENTINEL");unsetenv("OPENSSL_CONF");
    loadReport(root);verifyReport(pid,runtime.lock,"hold",NULL);

    errno=0;check(BSServiceSupervisorStart(&s,&runtime,"en7")<0 && errno==EBUSY,"duplicate start rejected with EBUSY");
    check(BSServiceSupervisorPid(&s)==pid && childCount()==1,"duplicate start leaves exactly the original child");
    struct BSServiceRuntime second;check(BSServicePrepare(root,&second)<0,"second service instance is refused while child runs");
    check(lockBusy(root),"lock busy while parent and child share it");
    BSServiceClose(&runtime);check(runtime.lock<0 && lockBusy(root),"child keeps the lock after the parent closes its descriptor");
    check(BSServiceSupervisorPoll(&s)==BS_SERVICE_SUPERVISOR_RUNNING,"closing the runtime does not stop the child");

    int state=BSServiceSupervisorStop(&s,5000);
    check(state==BS_SERVICE_SUPERVISOR_STOPPING || state==BS_SERVICE_SUPERVISOR_EXITED,"first stop sends SIGTERM without blocking");
    int64_t first=BSServiceSupervisorNextDeadline(&s);
    state=BSServiceSupervisorStop(&s,60000);
    int64_t again=BSServiceSupervisorNextDeadline(&s);
    check(state>=BS_SERVICE_SUPERVISOR_STOPPING && again<=first,"repeated stop is harmless and never extends the deadline");
    check(waitState(&s,BS_SERVICE_SUPERVISOR_EXITED)==BS_SERVICE_SUPERVISOR_EXITED,"SIGTERM child reaped");
    struct BSServiceChildResult r=result(&s);
    check(r.outcome==BS_SERVICE_CHILD_SIGNALED && r.value==SIGTERM && r.stopRequested && !r.killed && r.pid==pid,
          "graceful stop reports SIGTERM with no escalation");
    check(!lockBusy(root) && childCount()==0,"lock released and no child remains after reap");
    check(BSServiceSupervisorStop(&s,0)==BS_SERVICE_SUPERVISOR_EXITED && !BSServiceSupervisorShutdown(&s,0,0) &&
          BSServiceSupervisorPid(&s)==0 && BSServiceSupervisorNextDeadline(&s)==-1,"stop and shutdown after reap are idempotent no-ops");
    removeRoot(root);
}
static void testParentKeepsLockAndExplicitRestart(void) {
    char root[128];makeRoot(root);struct BSServiceRuntime runtime;prepare(root,&runtime);setMode(root,"exit");
    struct BSServiceSupervisor s;BSServiceSupervisorInit(&s);pid_t pid=start(&s,&runtime);
    check(waitState(&s,BS_SERVICE_SUPERVISOR_EXITED)==BS_SERVICE_SUPERVISOR_EXITED,"normal exit reaped");
    loadReport(root);verifyReport(pid,runtime.lock,"exit",NULL);
    struct BSServiceChildResult r=result(&s);
    check(r.outcome==BS_SERVICE_CHILD_EXITED && r.value==0 && !r.stopRequested && !r.killed,"normal exit status reported");
    check(lockBusy(root),"parent still holds the instance lock after the child exits");
    for(unsigned i=0;i<200;++i)check(BSServiceSupervisorPoll(&s)==BS_SERVICE_SUPERVISOR_EXITED,"no automatic restart");
    check(childCount()==0,"no replacement child was spawned");
    setMode(root,"exit");pid_t next=start(&s,&runtime);check(next!=pid,"explicit restart after reap spawns a new child");
    errno=0;check(BSServiceSupervisorResult(&s,&r)<0 && errno==EAGAIN,"restart clears the previous result");
    check(waitState(&s,BS_SERVICE_SUPERVISOR_EXITED)==BS_SERVICE_SUPERVISOR_EXITED,"restarted child reaped");
    loadReport(root);verifyReport(next,runtime.lock,"exit",NULL);
    BSServiceClose(&runtime);check(!lockBusy(root),"lock released after final owner closes");removeRoot(root);
}
static void testCrashReporting(void) {
    char root[128];makeRoot(root);struct BSServiceRuntime runtime;prepare(root,&runtime);
    struct BSServiceSupervisor s;BSServiceSupervisorInit(&s);
    setMode(root,"crash");start(&s,&runtime);
    check(waitState(&s,BS_SERVICE_SUPERVISOR_EXITED)==BS_SERVICE_SUPERVISOR_EXITED,"crashed child reaped");
    struct BSServiceChildResult r=result(&s);
    check(r.outcome==BS_SERVICE_CHILD_EXITED && r.value==42 && !r.stopRequested && !r.killed,"unexpected exit status reported to caller");
    sleepMs(50);check(BSServiceSupervisorPoll(&s)==BS_SERVICE_SUPERVISOR_EXITED && childCount()==0,"crash does not trigger a restart");
    setMode(root,"selfterm");start(&s,&runtime);
    check(waitState(&s,BS_SERVICE_SUPERVISOR_EXITED)==BS_SERVICE_SUPERVISOR_EXITED,"self-signalled child reaped");
    r=result(&s);check(r.outcome==BS_SERVICE_CHILD_SIGNALED && r.value==SIGTERM && !r.stopRequested,"unrequested signal death reported");
    check(childCount()==0,"no restart after signal death");
    BSServiceClose(&runtime);removeRoot(root);
}
static unsigned raceExited,raceTerm,raceKill,raceKillSent,raceUnsignalled;
static void testReapRaces(void) {
    char root[128];makeRoot(root);struct BSServiceRuntime runtime;prepare(root,&runtime);
    struct BSServiceSupervisor s;BSServiceSupervisorInit(&s);
    for(unsigned i=0;i<80;++i) {
        /* 0: SIGTERM and immediate SIGKILL during exec; 1: SIGTERM only;
         * 2: stop while the child is exiting; 3: child already a zombie, so
         * Stop must reap it instead of signalling. */
        unsigned variant=i%4;setMode(root,"crash");pid_t pid=start(&s,&runtime);
        if(variant>=2)check(waitFile(root,"probe.report"),"crashing child reached exit path");
        if(variant==3)sleepMs(50);
        int state=BSServiceSupervisorStop(&s,variant==0?0U:1000U);
        check(state==BS_SERVICE_SUPERVISOR_STOPPING || state==BS_SERVICE_SUPERVISOR_EXITED,"stop racing a crashing child is safe");
        check(waitState(&s,BS_SERVICE_SUPERVISOR_EXITED)==BS_SERVICE_SUPERVISOR_EXITED,"racing child reaped");
        struct BSServiceChildResult r=result(&s);check(r.pid==pid,"race result belongs to this child");
        if(r.outcome==BS_SERVICE_CHILD_EXITED && r.value==42)++raceExited;
        else if(r.outcome==BS_SERVICE_CHILD_SIGNALED && r.value==SIGTERM)++raceTerm;
        else if(r.outcome==BS_SERVICE_CHILD_SIGNALED && r.value==SIGKILL && r.killed)++raceKill;
        else check(0,"race outcome is exit 42, SIGTERM or escalated SIGKILL");
        if(r.killed)++raceKillSent;
        if(!r.stopRequested){++raceUnsignalled;check(r.outcome==BS_SERVICE_CHILD_EXITED && !r.killed,"unsignalled child reaped with its own status");}
        if(variant==3)check(!r.stopRequested && !r.killed && r.outcome==BS_SERVICE_CHILD_EXITED,"zombie is reaped by Stop, never signalled");
        if(variant==1)check(!r.killed,"no escalation inside the grace period");
        check(childCount()==0 && BSServiceSupervisorPid(&s)==0,"no child or PID retained after racing reap");
    }
    check(raceUnsignalled>=20,"exited-before-stop path covered");
    BSServiceClose(&runtime);removeRoot(root);
}
static void testBoundedEscalation(void) {
    char root[128];makeRoot(root);struct BSServiceRuntime runtime;prepare(root,&runtime);setMode(root,"ignore");
    struct BSServiceSupervisor s;BSServiceSupervisorInit(&s);start(&s,&runtime);
    check(waitFile(root,"probe.ignoring"),"child installed SIG_IGN for SIGTERM");
    uint64_t begin=nowMs();
    check(BSServiceSupervisorStop(&s,200)==BS_SERVICE_SUPERVISOR_STOPPING,"stop starts escalation without blocking");
    int64_t deadline=BSServiceSupervisorNextDeadline(&s);check(deadline>0 && deadline<=200,"deadline reported for timer arming");
    sleepMs(50);check(BSServiceSupervisorPoll(&s)==BS_SERVICE_SUPERVISOR_STOPPING,"child ignoring SIGTERM survives the grace period");
    check(waitState(&s,BS_SERVICE_SUPERVISOR_EXITED)==BS_SERVICE_SUPERVISOR_EXITED,"SIGKILL escalation reaps the child");
    uint64_t elapsed=nowMs()-begin;check(elapsed>=200 && elapsed<3000,"escalation waits for grace and is bounded");
    struct BSServiceChildResult r=result(&s);
    check(r.outcome==BS_SERVICE_CHILD_SIGNALED && r.value==SIGKILL && r.killed && r.stopRequested,"escalated stop reports SIGKILL");
    check(childCount()==0,"no child after escalation");BSServiceClose(&runtime);removeRoot(root);
}
static void testBlockingShutdown(void) {
    char root[128];makeRoot(root);struct BSServiceRuntime runtime;prepare(root,&runtime);
    struct BSServiceSupervisor s;BSServiceSupervisorInit(&s);
    check(!BSServiceSupervisorShutdown(&s,0,0),"shutdown of an idle supervisor is a no-op");
    setMode(root,"ignore");start(&s,&runtime);check(waitFile(root,"probe.ignoring"),"resistant child ready");
    uint64_t begin=nowMs();check(!BSServiceSupervisorShutdown(&s,100,3000),"bounded shutdown reaps a SIGTERM-ignoring child");
    uint64_t elapsed=nowMs()-begin;check(elapsed>=100 && elapsed<3100,"shutdown time bounded by grace+reap");
    struct BSServiceChildResult r=result(&s);check(r.value==SIGKILL && r.killed,"shutdown escalated");

    setMode(root,"hold");start(&s,&runtime);check(waitFile(root,"probe.report"),"cooperative child ready");
    begin=nowMs();check(!BSServiceSupervisorShutdown(&s,5000,1000),"shutdown of a cooperative child");
    check(nowMs()-begin<4000,"cooperative shutdown does not wait for the grace period");
    r=result(&s);check(r.value==SIGTERM && !r.killed,"cooperative shutdown without escalation");

    /* reap=0: SIGKILL is sent but the child cannot have been reaped yet, which
     * models a child stuck in the kernel. It must stay owned and unreaped. */
    setMode(root,"ignore");pid_t pid=start(&s,&runtime);check(waitFile(root,"probe.ignoring"),"resistant child ready again");
    errno=0;check(BSServiceSupervisorShutdown(&s,0,0)<0 && errno==ETIMEDOUT,"unreaped child after SIGKILL reports ETIMEDOUT");
    check(BSServiceSupervisorPid(&s)==pid && BSServiceSupervisorNextDeadline(&s)==-1,"timed-out child stays owned; no second escalation timer");
    check(waitState(&s,BS_SERVICE_SUPERVISOR_EXITED)==BS_SERVICE_SUPERVISOR_EXITED,"later poll reaps the killed child");
    r=result(&s);check(r.value==SIGKILL && r.killed && r.pid==pid,"late reap reports SIGKILL");
    check(childCount()==0,"no child after shutdown tests");BSServiceClose(&runtime);removeRoot(root);
}
static void testLostChildNeverSignalled(void) {
    char root[128];makeRoot(root);struct BSServiceRuntime runtime;prepare(root,&runtime);setMode(root,"hold");
    struct BSServiceSupervisor s;BSServiceSupervisorInit(&s);pid_t pid=start(&s,&runtime);loadReport(root);
    /* Contract violation: someone else reaps the child. */
    int status;check(!kill(pid,SIGKILL) && waitpid(pid,&status,0)==pid,"foreign reaper collects the child");
    check(BSServiceSupervisorStop(&s,0)==BS_SERVICE_SUPERVISOR_EXITED,"stop detects the foreign reap before signalling");
    struct BSServiceChildResult r=result(&s);
    check(r.outcome==BS_SERVICE_CHILD_LOST && !r.stopRequested && !r.killed && BSServiceSupervisorPid(&s)==0,
          "lost child reported and its PID is never signalled");
    BSServiceClose(&runtime);removeRoot(root);
}
static void testAutoReapRefused(void) {
    char root[128];makeRoot(root);struct BSServiceRuntime runtime;prepare(root,&runtime);setMode(root,"exit");
    struct BSServiceSupervisor s;BSServiceSupervisorInit(&s);struct sigaction action,old;
    memset(&action,0,sizeof(action));action.sa_handler=SIG_IGN;check(!sigaction(SIGCHLD,&action,&old),"set SIGCHLD SIG_IGN");
    errno=0;check(BSServiceSupervisorStart(&s,&runtime,"en7")<0 && errno==ENOTSUP,"auto-reaping SIGCHLD disposition refused");
    action.sa_handler=SIG_DFL;action.sa_flags=SA_NOCLDWAIT;check(!sigaction(SIGCHLD,&action,NULL),"set SA_NOCLDWAIT");
    errno=0;check(BSServiceSupervisorStart(&s,&runtime,"en7")<0 && errno==ENOTSUP,"SA_NOCLDWAIT refused");
    check(!sigaction(SIGCHLD,&old,NULL),"restore SIGCHLD");
    check(childCount()==0 && BSServiceSupervisorPoll(&s)==BS_SERVICE_SUPERVISOR_IDLE,"refused start spawned nothing");
    BSServiceClose(&runtime);removeRoot(root);
}
static void testSpawnValidation(void) {
    char root[128];makeRoot(root);struct BSServiceRuntime runtime;prepare(root,&runtime);setMode(root,"exit");pid_t pid=1;
    errno=0;check(BSServiceSpawn(NULL,"en7",&pid)<0 && errno==EINVAL && pid==0,"NULL runtime rejected");
    errno=0;check(BSServiceSpawn(&runtime,"en7x",&pid)<0 && errno==EINVAL,"invalid interface rejected");
    errno=0;check(BSServiceSpawn(&runtime,"wl0",&pid)<0 && errno==EINVAL,"non-en interface rejected");
    char path[192];snprintf(path,sizeof(path),"%s/bin/wpa_supplicant",root);
    check(!chmod(path,0755),"loosen binary mode");errno=0;
    check(BSServiceSpawn(&runtime,"en7",&pid)<0 && errno==EACCES,"non-private binary rejected");check(!chmod(path,0700),"restore binary mode");
    snprintf(path,sizeof(path),"%s/runtime/station.conf",root);
    check(!chmod(path,0644),"loosen config mode");errno=0;
    check(BSServiceSpawn(&runtime,"en7",&pid)<0 && errno==EACCES,"non-private config rejected");check(!chmod(path,0600),"restore config mode");
    snprintf(path,sizeof(path),"%s/runtime/service.lock",root);int other=open(path,O_RDWR|O_CLOEXEC|O_NOFOLLOW);
    check(other>=0 && !flock(runtime.lock,LOCK_UN) && !flock(other,LOCK_EX|LOCK_NB),"another description takes the instance lock");
    errno=0;check(BSServiceSpawn(&runtime,"en7",&pid)<0 && errno==EBADF,"runtime that lost the instance lock rejected");
    check(!flock(other,LOCK_UN) && !close(other) && !flock(runtime.lock,LOCK_EX|LOCK_NB),"restore instance lock");
    struct BSServiceRuntime closed=runtime;closed.lock=-1;errno=0;
    check(BSServiceSpawn(&closed,"en7",&pid)<0 && errno==EINVAL,"closed runtime rejected");
    check(childCount()==0,"rejected spawns create no child");
    /* Closed stdin is replaced by /dev/null instead of failing or leaking. */
    struct BSServiceSupervisor s;BSServiceSupervisorInit(&s);char devnull[64];
    int null=open("/dev/null",O_RDONLY|O_CLOEXEC);check(null>=0,"open /dev/null");identity(null,devnull);close(null);
    int saved=fcntl(STDIN_FILENO,F_DUPFD_CLOEXEC,10);check(saved>=0 && !close(STDIN_FILENO),"close supervisor stdin");
    int started=BSServiceSupervisorStart(&s,&runtime,"en7");
    check(dup2(saved,STDIN_FILENO)==STDIN_FILENO && !close(saved),"restore supervisor stdin");
    check(!started,"spawn with closed stdin");++spawned;pid=BSServiceSupervisorPid(&s);
    check(waitState(&s,BS_SERVICE_SUPERVISOR_EXITED)==BS_SERVICE_SUPERVISOR_EXITED,"closed-stdin child reaped");
    loadReport(root);verifyReport(pid,runtime.lock,"exit",devnull);
    BSServiceClose(&runtime);removeRoot(root);
}
static int controlPipe[2];static atomic_int controlReleased;
static struct BSServiceSupervisor *handoff;static int handoffResult=-1;static uint64_t handoffElapsed;
static void *stalledControlWorker(void *unused) {(void)unused;char byte;while(read(controlPipe[0],&byte,1)<0 && errno==EINTR){}controlReleased=1;return NULL;}
static void *lifecycleWorker(void *unused) {
    (void)unused;uint64_t begin=nowMs();handoffResult=BSServiceSupervisorShutdown(handoff,2000,2000);handoffElapsed=nowMs()-begin;return NULL;
}
static void testLifecycleIndependentOfControlWorker(void) {
    char root[128];makeRoot(root);struct BSServiceRuntime runtime;prepare(root,&runtime);setMode(root,"ignore");
    struct BSServiceSupervisor s;BSServiceSupervisorInit(&s);start(&s,&runtime);check(waitFile(root,"probe.ignoring"),"resistant child ready");
    pthread_t control,lifecycle;check(!pipe(controlPipe),"create stalled control channel");
    check(!pthread_create(&control,NULL,stalledControlWorker,NULL),"start stalled control worker");
    handoff=&s;check(!pthread_create(&lifecycle,NULL,lifecycleWorker,NULL),"hand supervisor to lifecycle thread");
    check(!pthread_join(lifecycle,NULL),"join lifecycle thread");
    check(!handoffResult && handoffElapsed<6000 && !controlReleased,"shutdown completes while control worker is stalled");
    struct BSServiceChildResult r=result(&s);check(r.value==SIGKILL && r.killed,"lifecycle thread escalated");
    check(write(controlPipe[1],"x",1)==1 && !pthread_join(control,NULL) && controlReleased,"release control worker");
    close(controlPipe[0]);close(controlPipe[1]);BSServiceClose(&runtime);removeRoot(root);
}
static void testChildLogRouting(void) {
    char root[128];makeRoot(root);struct BSServiceRuntime runtime;prepare(root,&runtime);setMode(root,"streams");
    char path[192];snprintf(path,sizeof(path),"%s/runtime/child.log",root);
    int log=open(path,O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    int savedOut=dup(STDOUT_FILENO),savedErr=dup(STDERR_FILENO);
    int discarded=open("/dev/null",O_WRONLY|O_CLOEXEC);
    check(log>=0 && savedOut>=0 && savedErr>=0 && discarded>=0,"prepare separate parent stdout and stderr destinations");
    fflush(stdout);fflush(stderr);
    check(dup2(discarded,STDOUT_FILENO)>=0 && dup2(log,STDERR_FILENO)>=0,"route only parent stderr to child log");
    struct BSServiceSupervisor s;BSServiceSupervisorInit(&s);
    int started=BSServiceSupervisorStart(&s,&runtime,"en7");
    int restoredOut=dup2(savedOut,STDOUT_FILENO),restoredErr=dup2(savedErr,STDERR_FILENO);
    close(savedOut);close(savedErr);close(discarded);
    check(restoredOut>=0 && restoredErr>=0 && !started,"restore supervisor streams after production spawn");++spawned;
    char bytes[64]={0};ssize_t length=0;
    for(uint64_t end=nowMs()+WAIT_MS;nowMs()<end;sleepMs(1)) {
        length=pread(log,bytes,sizeof(bytes)-1,0);if(length==26)break;
    }
    check(length==26 && !memcmp(bytes,"child stdout\nchild stderr\n",26),"running child stdout and stderr both reach inherited stderr without waiting for exit");
    check(BSServiceSupervisorPoll(&s)==BS_SERVICE_SUPERVISOR_RUNNING,"child remains running while both streams are captured");
    check(!BSServiceSupervisorShutdown(&s,2000,2000),"stop logging probe");
    close(log);BSServiceClose(&runtime);removeRoot(root);
}
int main(int argc,char **argv) {
    check(geteuid()!=0 && getuid()!=0,"tests run without root");
    check(argc==3 && strlen(argv[1])<sizeof(probe) && strlen(argv[2])<64,"usage: ServiceSupervisorTests PROBE FIXTURE_PARENT");
    snprintf(probe,sizeof(probe),"%s",argv[1]);snprintf(fixture,sizeof(fixture),"%s",argv[2]);
    struct stat s;check(!stat(fixture,&s) && S_ISDIR(s.st_mode) && s.st_uid==geteuid() && (s.st_mode&07777)==0700,"fixture parent is owner-private");
    check(childCount()==0,"harness starts without children");
    testIsolationLockAndStop();testParentKeepsLockAndExplicitRestart();testCrashReporting();testReapRaces();
    testBoundedEscalation();testBlockingShutdown();testLostChildNeverSignalled();testAutoReapRefused();
    testSpawnValidation();testLifecycleIndependentOfControlWorker();testChildLogRouting();
    int status;errno=0;check(childCount()==0 && waitpid(-1,&status,WNOHANG)<0 && errno==ECHILD,"no orphaned or unreaped children");
    DIR *left=opendir(fixture);check(left!=NULL,"reopen fixture parent");unsigned entries=0;struct dirent *e;
    while((e=readdir(left)))if(strcmp(e->d_name,".") && strcmp(e->d_name,".."))++entries;closedir(left);
    check(!entries,"every fixture root removed");
    printf("PASS ServiceSupervisorTests checks=%u children=%u race_exit=%u race_sigterm=%u race_sigkill=%u race_kill_sent=%u race_unsignalled=%u\n",
           checks,spawned,raceExited,raceTerm,raceKill,raceKillSent,raceUnsignalled);
    return 0;
}
