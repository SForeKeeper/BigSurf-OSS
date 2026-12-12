/* SPDX-License-Identifier: BSD-3-Clause */
#include "../NetworkConfig.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned checks;
static void check(int ok,const char *why){++checks;if(!ok){fprintf(stderr,"FAIL %s\n",why);exit(1);}}
struct Fake {char events[16];unsigned count;int begin,found,create,commit,apply;};
static void record(struct Fake *f,char value){check(f->count<sizeof(f->events)-1,"bounded operation trace");f->events[f->count++]=value;}
static int begin(void *v){struct Fake *f=v;record(f,'b');return f->begin;}
static int find(void *v,const char *name){struct Fake *f=v;check(!strcmp(name,"en1"),"only validated interface forwarded");record(f,'f');return f->found;}
static int create(void *v,const char *name){struct Fake *f=v;check(!strcmp(name,"en1"),"create receives same interface");record(f,'c');return f->create;}
static int commit(void *v){struct Fake *f=v;record(f,'m');return f->commit;}
static int apply(void *v){struct Fake *f=v;record(f,'a');return f->apply;}
static void finish(void *v){record(v,'x');}
static const struct BSNetworkConfigOps ops={begin,find,create,commit,apply,finish};
static struct Fake fresh(void){struct Fake f={0};f.create=f.commit=f.apply=1;return f;}
static void expect(struct Fake *f,int result,const char *trace){check(BSNetworkEnsureWithOps("en1",&ops,f)==result,"correct provisioning result");check(!strcmp(f->events,trace),"transaction order and first-failure short circuit");}
int main(void){
    struct Fake f=fresh();expect(&f,BS_NETWORK_CREATED,"bfcmax");
    f=fresh();f.found=1;expect(&f,BS_NETWORK_EXISTING,"bfx");
    check(!strchr(f.events,'c') && !strchr(f.events,'m') && !strchr(f.events,'a'),"existing preferences never rewritten or reapplied");
    f=fresh();f.begin=BS_NETWORK_BUSY;expect(&f,BS_NETWORK_BUSY,"bx");
    f=fresh();f.begin=BS_NETWORK_FAILED;expect(&f,BS_NETWORK_FAILED,"bx");
    f=fresh();f.found=-1;expect(&f,BS_NETWORK_FAILED,"bfx");
    f=fresh();f.create=0;expect(&f,BS_NETWORK_FAILED,"bfcx");
    f=fresh();f.commit=0;expect(&f,BS_NETWORK_FAILED,"bfcmx");
    f=fresh();f.apply=0;expect(&f,BS_NETWORK_COMMITTED_NOT_APPLIED,"bfcmax");
    const char *invalid[]={NULL,"","en","en-1","en1;anything","en123456789012345678901234567890","/dev/en1"};
    for(unsigned i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i){f=fresh();check(BSNetworkEnsureWithOps(invalid[i],&ops,&f)==BS_NETWORK_INVALID && !f.count,"invalid name has no preference access");}
    f=fresh();check(BSNetworkEnsureWithOps("en1",NULL,&f)==BS_NETWORK_INVALID && !f.count,"missing operations rejected");
    struct BSNetworkConfigOps bad=ops;bad.finish=NULL;
    check(BSNetworkEnsureWithOps("en1",&bad,&f)==BS_NETWORK_INVALID && !f.count,"missing cleanup rejected before lock");
    printf("PASS NetworkConfigTests checks=%u\n",checks);return 0;
}
