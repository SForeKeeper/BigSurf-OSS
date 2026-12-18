/* SPDX-License-Identifier: BSD-3-Clause */
/* Validates an installed (or test-root) service tree with the service's own
 * policy code: the private root/bin/credentials chain (SecretStore), each
 * private 0700 binary, and a loadable profile store (ProfileStore). Prints
 * "generation=N count=M legacy=L" and exits 0, or names the failure and
 * exits 1. Read-only apart from ProfileStore creating profiles.lock.
 * Usage: InstallLayoutProbe ABSOLUTE_SERVICE_ROOT */
#include "../ProfileStore.h"
#include "../SecretStore.h"
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

static int fail(const char *what) { printf("rejected %s\n",what);return 1; }
int main(int argc,char **argv) {
    if(argc!=2)return 2;
    char path[PATH_MAX];
    snprintf(path,sizeof(path),"%s/bin",argv[1]);
    int bin=BSSecretOpen(path);
    if(bin<0)return fail("bin directory");
    const char *const binaries[]={"bigsurf-wifid","wpa_supplicant","wpa_cli","bigsurf-credential"};
    for(unsigned i=0;i<4;++i) {
        int fd=openat(bin,binaries[i],O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
        int ok=fd>=0 && BSPrivateFileValid(fd,0700);
        if(fd>=0)close(fd);
        if(!ok){close(bin);return fail(binaries[i]);}
    }
    close(bin);
    struct BSProfileStore store;
    if(BSProfileStoreOpen(argv[1],&store)!=BS_PROFILE_OK)return fail("profile store directories");
    struct BSProfileDocument document;
    int result=BSProfileStoreLoad(&store,&document);
    BSProfileStoreClose(&store);
    if(result!=BS_PROFILE_OK)return fail("profile store contents");
    printf("generation=%llu count=%u legacy=%u\n",(unsigned long long)document.generation,document.count,document.legacy);
    return 0;
}
