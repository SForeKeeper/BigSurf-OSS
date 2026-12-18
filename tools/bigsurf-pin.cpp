// Build on macOS: xcrun clang++ -std=c++14 -O2 tools/bigsurf-pin.cpp -o bigsurf-pin
#include "../kexts/BigSurfPower/Pinning.hpp"
#include <mach/mach.h>
#include <mach/thread_info.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
namespace pin=bsp::pin;
static void usage() {
    fputs("usage: bigsurf-pin (--self | --pid PID | --thread PID:TID) [--query | --unbind | --cpu 0..7 | --class P|E] [--expect unbound|0..7] [--exec COMMAND ARGS...]\n"
          "Requires root and -bsp-pin. PID mode is a one-shot thread snapshot; protected task access may be denied.\n"
          "Bind expects an unbound thread by default; --expect explicitly authorizes replacing that CPU binding.\n"
          "Unbind compares the queried binding. Unbind before sleep/CPU offlining; those transitions are unsupported.\n",stderr);
}
static bool number(const char *s,uint64_t &n) {
    if(!s || !*s || *s=='-' || *s=='+')return false;
    for(const char *p=s;*p;++p)if(*p<'0' || *p>'9')return false;
    char *end=nullptr;errno=0;unsigned long long v=strtoull(s,&end,10);
    if(errno || !end || *end)return false;n=v;return true;
}
static bool identify(thread_t thread,uint64_t &tid) {
    thread_identifier_info_data_t info {};mach_msg_type_number_t count=THREAD_IDENTIFIER_INFO_COUNT;
    if(thread_info(thread,THREAD_IDENTIFIER_INFO,reinterpret_cast<thread_info_t>(&info),&count)!=KERN_SUCCESS || count!=THREAD_IDENTIFIER_INFO_COUNT)return false;
    tid=info.thread_id;return tid!=0;
}
static bool exchange(pin::Request &r,pin::Response &out) {
    size_t length=sizeof(out);out={};
    if(sysctlbyname("kern.bigsurf_pin",&out,&length,&r,sizeof(r))<0)return false;
    if(length!=sizeof(out) || out.version!=pin::Version || out.size!=sizeof(out) || out.threadID!=r.threadID ||
       out.reserved0 || out.reserved[0]){errno=EPROTO;return false;}return true;
}
int main(int argc,char **argv) {
    if(argc==2 && (!strcmp(argv[1],"--help") || !strcmp(argv[1],"-h"))){usage();return 0;}
    bool self=false,pidMode=false,threadMode=false,action=false,expectedGiven=false;
    uint64_t pid=0,wantedTID=0;int execIndex=0;uint32_t operation=pin::Query,coreClass=pin::Any;
    int32_t target=pin::Unbound,expected=pin::Unbound;
    for(int i=1;i<argc;++i) {
        const char *a=argv[i];uint64_t n=0;
        if(!strcmp(a,"--self")){if(self || pidMode || threadMode){usage();return 2;}self=true;}
        else if(!strcmp(a,"--pid") || !strcmp(a,"--thread")) {
            if(self || pidMode || threadMode || ++i>=argc){usage();return 2;}
            if(!strcmp(a,"--pid")){if(!number(argv[i],pid)){usage();return 2;}pidMode=true;}
            else {
                const char *colon=strchr(argv[i],':');char text[32] {};
                if(!colon || size_t(colon-argv[i])>=sizeof(text)){usage();return 2;}
                memcpy(text,argv[i],size_t(colon-argv[i]));
                if(!number(text,pid) || !number(colon+1,wantedTID) || !wantedTID){usage();return 2;}threadMode=true;
            }
            if(!pid || pid>INT_MAX){usage();return 2;}
        } else if(!strcmp(a,"--query") || !strcmp(a,"--unbind")) {
            if(action){usage();return 2;}action=true;operation=!strcmp(a,"--query")?pin::Query:pin::Unbind;
        } else if(!strcmp(a,"--cpu") || !strcmp(a,"--class")) {
            if(action || ++i>=argc){usage();return 2;}action=true;operation=pin::Bind;
            if(!strcmp(a,"--cpu")){if(!number(argv[i],n) || n>=8){usage();return 2;}target=int32_t(n);}
            else {if(!strcmp(argv[i],"P"))coreClass=pin::Performance;else if(!strcmp(argv[i],"E"))coreClass=pin::Efficiency;else{usage();return 2;}target=pin::ChooseClass;}
        } else if(!strcmp(a,"--expect")) {
            if(expectedGiven || ++i>=argc){usage();return 2;}expectedGiven=true;
            if(!strcmp(argv[i],"unbound"))expected=pin::Unbound;
            else {if(!number(argv[i],n) || n>=8){usage();return 2;}expected=int32_t(n);}
        } else if(!strcmp(a,"--exec")){execIndex=i+1;if(execIndex>=argc){usage();return 2;}break;}
        else {usage();return 2;}
    }
    if((!self && !pidMode && !threadMode) || (expectedGiven && operation==pin::Query) ||
       (execIndex && (!self || operation!=pin::Bind))){usage();return 2;}
    if(geteuid()!=0){fputs("bigsurf-pin: root is required\n",stderr);return 1;}
    thread_act_array_t threads=nullptr;mach_msg_type_number_t count=0;mach_port_t task=MACH_PORT_NULL,own=MACH_PORT_NULL;
    if(self){own=mach_thread_self();threads=&own;count=1;}
    else {
        kern_return_t kr=task_for_pid(mach_task_self(),int(pid),&task);
        if(kr!=KERN_SUCCESS){fprintf(stderr,"task_for_pid(%llu): %s\n",(unsigned long long)pid,mach_error_string(kr));return 1;}
        kr=task_threads(task,&threads,&count);
        if(kr!=KERN_SUCCESS){fprintf(stderr,"task_threads: %s\n",mach_error_string(kr));mach_port_deallocate(mach_task_self(),task);return 1;}
    }
    unsigned matched=0,failed=0;
    for(mach_msg_type_number_t i=0;i<count;++i) {
        uint64_t tid=0;
        if(!identify(threads[i],tid)){++failed;fprintf(stderr,"thread port %u: identifier unavailable\n",threads[i]);continue;}
        if(threadMode && tid!=wantedTID)continue;++matched;
        pin::Request r {};r.version=pin::Version;r.size=sizeof(r);r.operation=pin::Query;r.threadPort=threads[i];
        r.threadID=tid;r.targetCPU=pin::Unbound;r.expectedCPU=pin::ChooseClass;
        pin::Response out {};
        bool ok=exchange(r,out);
        if(ok && operation!=pin::Query) {
            r.operation=operation;r.targetCPU=target;r.targetClass=coreClass;
            r.expectedCPU=expectedGiven?expected:(operation==pin::Unbind?out.currentCPU:pin::Unbound);
            ok=exchange(r,out);
        }
        if(!ok){++failed;fprintf(stderr,"tid=%llu failed: %s (%d)\n",(unsigned long long)tid,strerror(errno),errno);}
        else printf("tid=%llu previous=%d current=%d apic=%u class=%s generation=%u\n",(unsigned long long)tid,out.previousCPU,out.currentCPU,out.apic,
            out.coreClass==pin::Performance?"P":out.coreClass==pin::Efficiency?"E":"unbound",out.generation);
    }
    for(mach_msg_type_number_t i=0;i<count;++i)mach_port_deallocate(mach_task_self(),threads[i]);
    if(!self && threads)vm_deallocate(mach_task_self(),reinterpret_cast<vm_address_t>(threads),count*sizeof(thread_t));
    if(task!=MACH_PORT_NULL)mach_port_deallocate(mach_task_self(),task);
    if(!matched){++failed;fputs("no matching live threads in snapshot\n",stderr);}
    if(!self)fprintf(stderr,"snapshot matched=%u failed=%u; future threads are outside this operation\n",matched,failed);
    if(failed)return 1;
    if(execIndex){fflush(stdout);execvp(argv[execIndex],argv+execIndex);perror("execvp");return 1;}
    return 0;
}
