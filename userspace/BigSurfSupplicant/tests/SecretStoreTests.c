/* SPDX-License-Identifier: BSD-3-Clause */
#include "../SecretStore.h"
#include <sys/stat.h>
#include <sys/acl.h>
#include <membership.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
static unsigned checks;
static void check(int ok,const char *why){++checks;if(!ok){fprintf(stderr,"FAIL %s\n",why);exit(1);}}
static void denied(int dir,const char *name) {
    unsigned char bytes[BS_SECRET_MAX];memset(bytes,0xa5,sizeof(bytes));size_t n=sizeof(bytes);
    check(BSSecretRead(dir,name,bytes,&n)<0 && !n,"unsafe credential rejected");
    for(size_t i=0;i<sizeof(bytes);++i)if(bytes[i]){check(0,"failure clears caller buffer");break;}
}
int main(int argc,char **argv) {
    check(argc==2,"isolated directory argument");int dir=BSSecretOpen(argv[1]);check(dir>=0,"private directory opened");
    check(fcntl(dir,F_GETFD)&FD_CLOEXEC,"credential directory cannot leak across exec");
    const unsigned char secret[]={0x70,'a','s','s','"','\\','\n',0xf0,0x9f,0x94,0x91};
    check(!BSSecretWrite(dir,"network-1",secret,sizeof(secret)),"binary-safe atomic credential create");
    unsigned char bytes[BS_SECRET_MAX];size_t n=sizeof(bytes);
    check(!BSSecretRead(dir,"network-1",bytes,&n) && n==sizeof(secret) && !memcmp(bytes,secret,n),"exact bytes retained");
    int old=openat(dir,"network-1",O_RDONLY);check(old>=0,"hold previous inode");
    check(!BSSecretWrite(dir,"network-1",(const unsigned char *)"replacement",11),"atomic credential replacement");
    check(read(old,bytes,sizeof(bytes))==(ssize_t)sizeof(secret) && !memcmp(bytes,secret,sizeof(secret)),"reader of old inode sees complete prior secret");close(old);
    n=sizeof(bytes);check(!BSSecretRead(dir,"network-1",bytes,&n) && n==11 && !memcmp(bytes,"replacement",11),"new reader sees complete replacement");
    const char *bad[]={"",".","..","../network-1","/network-1","space name","new\nline","bad:id",NULL};
    for(unsigned i=0;bad[i];++i){denied(dir,bad[i]);check(BSSecretWrite(dir,bad[i],secret,sizeof(secret))<0,"invalid identifier cannot write");check(BSSecretRemove(dir,bad[i])<0,"invalid identifier cannot remove");}
    check(!symlinkat("network-1",dir,"symlink"),"create isolated symlink");denied(dir,"symlink");
    check(BSSecretWrite(dir,"symlink",secret,sizeof(secret))<0 && BSSecretRemove(dir,"symlink")<0,"symlink never replaced or removed");unlinkat(dir,"symlink",0);
    check(!linkat(dir,"network-1",dir,"hardlink",0),"create isolated hardlink");denied(dir,"hardlink");denied(dir,"network-1");unlinkat(dir,"hardlink",0);
    check(!mkfifoat(dir,"fifo",0600),"create isolated FIFO");denied(dir,"fifo");unlinkat(dir,"fifo",0);
    check(!fchmodat(dir,"network-1",0640,0),"set unsafe permissions");denied(dir,"network-1");check(BSSecretWrite(dir,"network-1",secret,sizeof(secret))<0,"unsafe file never silently repaired");fchmodat(dir,"network-1",0600,0);
    acl_t acl=acl_init(1);acl_entry_t entry;acl_permset_t permissions;uuid_t uuid;
    check(acl && !mbr_uid_to_uuid(geteuid(),uuid) && !acl_create_entry(&acl,&entry) &&
          !acl_set_tag_type(entry,ACL_EXTENDED_ALLOW) && !acl_set_qualifier(entry,uuid) &&
          !acl_get_permset(entry,&permissions) && !acl_add_perm(permissions,ACL_READ_DATA),"construct granting ACL");
    int file=openat(dir,"network-1",O_RDONLY);
    check(file>=0 && !acl_set_fd_np(file,acl,ACL_TYPE_EXTENDED),"install isolated granting ACL");denied(dir,"network-1");
    acl_t empty=acl_init(0);check(empty && !acl_set_fd_np(file,empty,ACL_TYPE_EXTENDED),"remove isolated ACL");close(file);
    check(!acl_set_fd_np(dir,acl,ACL_TYPE_EXTENDED),"install directory granting ACL");denied(dir,"network-1");check(BSSecretOpen(argv[1])<0,"directory ACL denies traversal");check(!acl_set_fd_np(dir,empty,ACL_TYPE_EXTENDED),"remove directory ACL");acl_free(empty);acl_free(acl);
    n=1;bytes[0]=0x55;check(BSSecretRead(dir,"network-1",bytes,&n)<0 && !n && !bytes[0],"small buffer never receives partial credential");
    check(BSSecretWrite(dir,"empty",secret,0)<0,"empty secret rejected");
    unsigned char invalid[]={1,0,2};check(BSSecretWrite(dir,"nul",invalid,sizeof(invalid))<0,"embedded NUL rejected");
    memset(bytes,'x',sizeof(bytes));check(!BSSecretWrite(dir,"maximum",bytes,sizeof(bytes)),"maximum secret accepted");
    int huge=openat(dir,"oversize",O_WRONLY|O_CREAT|O_EXCL,0600);check(huge>=0 && write(huge,bytes,sizeof(bytes))==sizeof(bytes) && write(huge,"x",1)==1,"create oversize fixture");close(huge);denied(dir,"oversize");
    check(!fchmod(dir,0750),"make directory nonprivate");denied(dir,"network-1");check(BSSecretOpen(argv[1])<0,"nonprivate leaf rejected");check(!fchmod(dir,0700),"restore directory permissions");
    char path[4096];snprintf(path,sizeof(path),"%s/../",argv[1]);check(BSSecretOpen(path)<0,"relative component rejected");
    check(!BSSecretRemove(dir,"network-1"),"credential removal");denied(dir,"network-1");check(BSSecretRemove(dir,"network-1")<0,"absent removal reported");
    unlinkat(dir,"maximum",0);unlinkat(dir,"oversize",0);close(dir);
    puts("PASS SecretStoreTests");printf("checks=%u\n",checks);return 0;
}
