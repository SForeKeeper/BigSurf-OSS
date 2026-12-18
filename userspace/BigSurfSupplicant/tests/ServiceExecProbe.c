/* SPDX-License-Identifier: BSD-3-Clause */
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
/* Offline exec payload; never linked into a package. */
int main(int argc,char **argv) {
    struct rlimit limit;int core=!getrlimit(RLIMIT_CORE,&limit) && !limit.rlim_cur && !limit.rlim_max;
    int args=argc==8 && !strcmp(argv[1],"-D") && !strcmp(argv[2],"bigsurf") &&
        !strcmp(argv[3],"-i") && !strcmp(argv[4],"en7") && !strcmp(argv[5],"-c") && !strcmp(argv[7],"-q");
    int environment=!getenv("BIGSURF_TEST_SENTINEL") && !getenv("OPENSSL_CONF") &&
        getenv("PATH") && !strcmp(getenv("PATH"),"/usr/bin:/bin") && getenv("TMPDIR");
    int mask=umask(0077)==0077,inherited=0,leaked=0;char name[256];struct stat wanted,canary;
    snprintf(name,sizeof(name),"%s/../canary",getenv("TMPDIR")?getenv("TMPDIR"):"");
    if(stat(name,&canary))return 1;
    snprintf(name,sizeof(name),"%s/service.lock",getenv("TMPDIR")?getenv("TMPDIR"):"");
    if(!stat(name,&wanted))for(int fd=3;fd<256;++fd) {
        struct stat actual;if(!fstat(fd,&actual) && wanted.st_dev==actual.st_dev && wanted.st_ino==actual.st_ino &&
            !(fcntl(fd,F_GETFD)&FD_CLOEXEC))++inherited;
        if(!fstat(fd,&actual) && canary.st_dev==actual.st_dev && canary.st_ino==actual.st_ino)++leaked;
    }
    printf("{\"pid\":%d,\"arguments\":%d,\"environment\":%d,\"core_disabled\":%d,\"private_umask\":%d,\"inherited_lock\":%d,\"canary_closed\":%d}\n",getpid(),args,environment,core,mask,inherited,!leaked);
    return args && environment && core && mask && inherited==1 && !leaked?0:1;
}
