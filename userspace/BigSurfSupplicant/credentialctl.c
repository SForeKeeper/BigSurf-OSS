/* SPDX-License-Identifier: BSD-3-Clause */
#include "SecretStore.h"
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/resource.h>
/* A credential directory inside a service root (<root>/credentials) is owned
 * by the running broker: it holds <root>/runtime/service.lock for its lifetime
 * and its executor holds <root>/profiles.lock. Take both, in the service's
 * order and without waiting, for the duration of the write; refuse if either
 * is held or invalid. Absent lock files mean no service has used this root.
 * Returns 0 (both descriptors set, -1 when absent), 1 busy, -1 error. */
static int lockAt(int directory,const char *name,int *fd) {
    *fd=openat(directory,name,O_RDWR|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if(*fd<0)return errno==ENOENT?0:-1;
    if(!BSPrivateFileValid(*fd,0600)){close(*fd);*fd=-1;return -1;}
    if(flock(*fd,LOCK_EX|LOCK_NB)){int busy=errno==EWOULDBLOCK;close(*fd);*fd=-1;return busy?1:-1;}
    return 0;
}
static int serviceIdle(int credentials,int *service,int *profiles) {
    *service=*profiles=-1;
    int parent=openat(credentials,"..",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(parent<0)return -1;
    int result=0,runtime=openat(parent,"runtime",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(runtime<0 && errno!=ENOENT)result=-1;
    if(!result && runtime>=0)result=lockAt(runtime,"service.lock",service);
    if(!result)result=lockAt(parent,"profiles.lock",profiles);
    if(runtime>=0)close(runtime);
    close(parent);
    if(result){if(*service>=0)close(*service);*service=-1;}
    return result;
}
int main(int argc,char **argv) {
    if(argc==2 && !strcmp(argv[1],"--help")) {
        puts("Usage: bigsurf-credential put|remove ABSOLUTE_PRIVATE_DIRECTORY ID\nput reads exact secret bytes from non-terminal stdin through EOF, without trimming.\nNo secret is accepted in arguments or printed. Directory must already exist with mode 0700.\nRefused while a BigSurf WiFi service holds the directory's service or profile lock;\nuse bigsurf-wifi while the broker runs.");return 0;
    }
    if(argc!=4 || (strcmp(argv[1],"put") && strcmp(argv[1],"remove")))return 2;
    struct rlimit limit={0,0};if(setrlimit(RLIMIT_CORE,&limit))return 1;
    int dir=BSSecretOpen(argv[2]);if(dir<0){fputs("Credential directory rejected\n",stderr);return 1;}
    int service,profiles,idle=serviceIdle(dir,&service,&profiles);
    if(idle) {
        fputs(idle>0?"Credential store is in use by the running WiFi service; use bigsurf-wifi or stop the service first\n":
              "Credential store locks rejected\n",stderr);
        close(dir);return idle>0?3:1;
    }
    int result=-1;
    if(!strcmp(argv[1],"remove"))result=BSSecretRemove(dir,argv[3]);
    else if(!isatty(STDIN_FILENO)) {
        unsigned char bytes[BS_SECRET_MAX+1];size_t used=0;int ok=1;
        while(used<sizeof(bytes)) {
            ssize_t n=read(STDIN_FILENO,bytes+used,sizeof(bytes)-used);
            if(n<0 && errno==EINTR)continue;
            if(n<0){ok=0;break;}if(!n)break;used+=(size_t)n;
        }
        if(ok && used<=BS_SECRET_MAX)result=BSSecretWrite(dir,argv[3],bytes,used);
        BSSecretClear(bytes,sizeof(bytes));
    }
    if(profiles>=0)close(profiles);
    if(service>=0)close(service);
    close(dir);if(result)fputs("Credential operation failed\n",stderr);return result?1:0;
}
