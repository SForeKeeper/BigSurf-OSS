/* SPDX-License-Identifier: BSD-3-Clause */
#include "includes.h"
#include "common.h"
#include "ext_password_i.h"
#include "SecretStore.h"
#include <sys/resource.h>
struct bigsurf_secret_store { int directory; };
static void *bigsurf_secret_init(const char *params) {
    struct rlimit limit={0,0};if(setrlimit(RLIMIT_CORE,&limit))return NULL;
    int directory=BSSecretOpen(params);if(directory<0)return NULL;
    struct bigsurf_secret_store *store=os_zalloc(sizeof(*store));
    if(!store){close(directory);return NULL;}store->directory=directory;return store;
}
static void bigsurf_secret_deinit(void *context) {
    struct bigsurf_secret_store *store=context;close(store->directory);os_free(store);
}
static struct wpabuf *bigsurf_secret_get(void *context,const char *name) {
    struct bigsurf_secret_store *store=context;
    unsigned char bytes[BS_SECRET_MAX];size_t size=sizeof(bytes);struct wpabuf *result=NULL;
    if(!BSSecretRead(store->directory,name,bytes,&size)) {
        result=ext_password_alloc(size);if(result)wpabuf_put_data(result,bytes,size);
    }
    BSSecretClear(bytes,sizeof(bytes));return result;
}
const struct ext_password_backend ext_password_bigsurf={
    .name="bigsurf",.init=bigsurf_secret_init,.deinit=bigsurf_secret_deinit,.get=bigsurf_secret_get
};
