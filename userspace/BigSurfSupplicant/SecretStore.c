/* SPDX-License-Identifier: BSD-3-Clause */
#include "SecretStore.h"
#include <sys/stat.h>
#include <sys/acl.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>

void BSSecretClear(void *bytes,size_t length) {
    volatile unsigned char *p=bytes;while(length--)*p++=0;
}
static int identifier(const char *name) {
    if(!name)return 0;
    size_t n=strnlen(name,65);if(!n || n>64)return 0;
    for(size_t i=0;i<n;++i)if(!((name[i]>='a' && name[i]<='z') ||
        (name[i]>='A' && name[i]<='Z') || (name[i]>='0' && name[i]<='9') || name[i]=='-' || name[i]=='_'))return 0;
    return 1;
}
/* POSIX mode bits do not rule out macOS ACL grants. Deny entries are safe;
 * reject extended allow entries, including inherited grants, on every path. */
static int privateACL(int fd) {
    acl_t acl=acl_get_fd_np(fd,ACL_TYPE_EXTENDED);
    if(!acl)return errno==ENOENT; /* Darwin: no extended ACL on this inode. */
    acl_entry_t entry;int next=ACL_FIRST_ENTRY,ok=1,status;
    while((status=acl_get_entry(acl,next,&entry))==0) {
        acl_tag_t tag;if(acl_get_tag_type(entry,&tag) || tag==ACL_EXTENDED_ALLOW){ok=0;break;}
        next=ACL_NEXT_ENTRY;
    }
    /* Darwin reports EINVAL at the end of a valid ACL, including an empty ACL. */
    if(status<0 && errno!=EINVAL)ok=0;
    acl_free(acl);return ok;
}
static int directoryOK(int fd,int final) {
    struct stat s;if(fstat(fd,&s) || !S_ISDIR(s.st_mode) || !privateACL(fd))return 0;
    return final ? s.st_uid==geteuid() && (s.st_mode&07777)==0700 :
        (s.st_uid==0 || s.st_uid==geteuid()) && !(s.st_mode&0022);
}
int BSSecretOpen(const char *path) {
    if(!path || path[0]!='/' || !path[1] || strnlen(path,PATH_MAX)==PATH_MAX)return -1;
    int fd=open("/",O_RDONLY|O_DIRECTORY|O_CLOEXEC);if(fd<0)return -1;
    const char *p=path+1;
    while(*p) {
        const char *end=strchr(p,'/');size_t n=end?(size_t)(end-p):strlen(p);
        if(!directoryOK(fd,0) || !n || n>NAME_MAX || (n==1 && p[0]=='.') ||
           (n==2 && p[0]=='.' && p[1]=='.') || (end && !end[1])){close(fd);return -1;}
        char component[NAME_MAX+1];memcpy(component,p,n);component[n]=0;
        int next=openat(fd,component,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        close(fd);fd=next;if(fd<0)return -1;
        if(!end)break;p=end+1;
    }
    if(!directoryOK(fd,1)){close(fd);return -1;}
    return fd;
}
int BSPrivateFileValid(int fd,mode_t mode) {
    struct stat s;return !fstat(fd,&s) && S_ISREG(s.st_mode) && s.st_uid==geteuid() &&
        (s.st_mode&07777)==mode && s.st_nlink==1 && privateACL(fd);
}
static int fileOK(int fd) {return BSPrivateFileValid(fd,0600);}
int BSSecretRead(int dir,const char *name,unsigned char *bytes,size_t *length) {
    if(!bytes || !length)return -1;
    size_t capacity=*length;*length=0;if(capacity>BS_SECRET_MAX)return -1;
    BSSecretClear(bytes,capacity);
    if(!identifier(name) || !directoryOK(dir,1))return -1;
    int fd=openat(dir,name,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);if(fd<0)return -1;
    unsigned char temporary[BS_SECRET_MAX+1];size_t used=0;int ok=fileOK(fd);
    while(ok && used<sizeof(temporary)) {
        ssize_t n=read(fd,temporary+used,sizeof(temporary)-used);
        if(n<0 && errno==EINTR)continue;
        if(n<0){ok=0;break;}if(!n)break;used+=(size_t)n;
    }
    ok=ok && used && used<=capacity && fileOK(fd) && !memchr(temporary,0,used);
    close(fd);
    if(ok){memcpy(bytes,temporary,used);*length=used;}
    BSSecretClear(temporary,sizeof(temporary));return ok?0:-1;
}
/* Existing entries must themselves be private regular files; absence is valid
 * for create, but an unexpected entry is never silently replaced or removed. */
static int existing(int dir,const char *name) {
    int fd=openat(dir,name,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0)return errno==ENOENT?0:-1;
    int ok=fileOK(fd);close(fd);return ok?1:-1;
}
int BSSecretWrite(int dir,const char *name,const unsigned char *bytes,size_t length) {
    if(!identifier(name) || !bytes || !length || length>BS_SECRET_MAX || memchr(bytes,0,length) ||
       !directoryOK(dir,1) || existing(dir,name)<0)return -1;
    unsigned char random[16];arc4random_buf(random,sizeof(random));char temporary[38]=".new-";
    for(size_t i=0;i<sizeof(random);++i)snprintf(temporary+5+i*2,3,"%02x",random[i]);
    int fd=openat(dir,temporary,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);if(fd<0)return -1;
    int ok=!fchmod(fd,0600);size_t written=0;
    while(ok && written<length) {
        ssize_t n=write(fd,bytes+written,length-written);
        if(n<0 && errno==EINTR)continue;
        if(n<=0){ok=0;break;}written+=(size_t)n;
    }
    if(ok)ok=!fsync(fd);if(close(fd))ok=0;
    if(ok)ok=!renameat(dir,temporary,dir,name);
    if(!ok)unlinkat(dir,temporary,0);
    /* A directory-sync failure is reported even though rename may be visible.
     * Do not roll back to the old credential after publishing a replacement. */
    if(ok)ok=!fsync(dir);
    return ok?0:-1;
}
int BSSecretRemove(int dir,const char *name) {
    if(!identifier(name) || !directoryOK(dir,1) || existing(dir,name)!=1)return -1;
    return !unlinkat(dir,name,0) && !fsync(dir)?0:-1;
}
