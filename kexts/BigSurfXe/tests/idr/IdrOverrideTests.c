#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <limits.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
typedef int gfp_t;
#define IDR_BITS 5
#define IDR_SIZE 32
#define IDR_MASK 31
#define MAX_ID_SHIFT 31
#define MAX_ID_MASK 0x7fffffffU
#define MAX_IDR_SHIFT 31
#define MAX_LEVEL ((MAX_ID_SHIFT + IDR_BITS - 1)/IDR_BITS)
#define M_ZERO 1
#define M_NOWAIT 2
#define MTX_DEF 0
#define MA_OWNED 0
#define unlikely(x) (x)
#define likely(x) (x)
#define __predict_false(x) (x)
#define MPASS(x) assert(x)
#define panic(...) abort()
#define ERR_PTR(x) ((void*)(intptr_t)(x))
#define max(a,b) ((a)>(b)?(a):(b))
#define MALLOC_DEFINE(a,b,c) int a __attribute__((unused))
struct mtx {pthread_mutex_t mutex;int initialized;};
static void mtx_init(struct mtx*m,const char*n,void*x,int f){(void)n;(void)x;(void)f;assert(!pthread_mutex_init(&m->mutex,0));m->initialized=1;}
static void mtx_destroy(struct mtx*m){assert(!pthread_mutex_destroy(&m->mutex));m->initialized=0;}
static void mtx_lock(struct mtx*m){assert(!pthread_mutex_lock(&m->mutex));}static void mtx_unlock(struct mtx*m){assert(!pthread_mutex_unlock(&m->mutex));}
static void mtx_assert(struct mtx*m,int f){(void)m;(void)f;} static int mtx_initialized(struct mtx*m){return m->initialized;}
struct idr_layer {unsigned long bitmap;struct idr_layer*ary[IDR_SIZE];};
struct idr {struct mtx lock;struct idr_layer*top,*free;int layers,next_cyclic_id;};
struct ida_bitmap {long nr_busy;unsigned long bitmap[15];};struct ida {struct idr idr;struct ida_bitmap*free_bitmap;};
static _Atomic int allocations, frees, fail_alloc;
static void *fake_malloc(size_t n){if(atomic_load(&fail_alloc))return NULL;void*p=calloc(1,n);if(p)atomic_fetch_add(&allocations,1);return p;}
static void fake_free(void*p){if(p){atomic_fetch_add(&frees,1);free(p);}}
#define malloc(n,t,f) fake_malloc(n)
#define free(p,t) fake_free(p)
static void bitmap_fill(unsigned long*p,int n){*p=n==32?0xffffffffUL:~0UL;}
static int find_next_bit(const unsigned long*p,int n,int start){for(int i=start;i<n;i++)if(*p&(1UL<<i))return i;return n;}
void idr_remove_all(struct idr*);void ida_remove(struct ida*,int);
#include "../../glue/linuxkpi/linux_idr.c"
#undef malloc
#undef free
typedef uint32_t u32;
#define GFP_KERNEL 0
#define GFP_NOWAIT 0
#define WARN_ON(x) assert(!(x))
static int externalLocks;
#define spin_lock(x) (++externalLocks)
#define spin_unlock(x) (--externalLocks)
#define mutex_is_locked(x) (1)
#define mutex_unlock(x) ((void)0)
struct drm_syncobj {int refs;};
struct drm_file {struct idr syncobj_idr,object_idr;int syncobj_table_lock,table_lock;};
struct drm_device {int object_name_lock;};struct drm_gem_object;
struct gem_funcs {int (*open)(struct drm_gem_object*,struct drm_file*);};
struct drm_gem_object {struct drm_device *dev;int handle_count,refs,vma_node;struct gem_funcs *funcs;};
static void drm_syncobj_get(struct drm_syncobj *s){s->refs++;}static void drm_syncobj_put(struct drm_syncobj*s){s->refs--;}
static void drm_gem_object_get(struct drm_gem_object*o){o->refs++;}
static void drm_gem_object_handle_put_unlocked(struct drm_gem_object*o){o->handle_count--;o->refs--;}
static int drm_vma_node_allow(int*x,struct drm_file*f){(void)x;(void)f;return 0;}
static void drm_vma_node_revoke(int*x,struct drm_file*f){(void)x;(void)f;}
// ACTUAL_DRM_CALLERS
static void *worker(void *arg){struct idr *id=arg;int values[128];for(int i=0;i<128;i++){values[i]=i;int n=idr_alloc(id,&values[i],1,0,0);assert(n>0 && idr_find(id,n)==&values[i]);assert(idr_remove(id,n)==&values[i]);}return NULL;}
int main(void){struct idr a,b;idr_init(&a);idr_init(&b);
 int before=atomic_load(&allocations);idr_preload(0); /* simulated CPU migration */ idr_preload_end();assert(atomic_load(&allocations)==before);
 int value=19;int n=idr_alloc(&a,&value,1,0,0);assert(n>0 && idr_find(&a,n)==&value);assert(idr_remove(&a,n)==&value);
 assert(idr_pre_get(&a,0)==1);int cached=atomic_load(&allocations);atomic_store(&fail_alloc,1);n=idr_alloc(&a,&value,1,0,0);assert(n>0 && atomic_load(&allocations)==cached);assert(idr_remove(&a,n)==&value);
 assert(idr_alloc(&b,&value,1,0,0)==-EAGAIN);assert(idr_pre_get(&b,0)==0);atomic_store(&fail_alloc,0);
 assert(idr_alloc(&b,&value,1,2,0)==1);assert(idr_alloc(&b,&value,1,2,0)==-ENOSPC);assert(idr_remove(&b,1)==&value);
 pthread_t t1,t2;assert(!pthread_create(&t1,0,worker,&a));assert(!pthread_create(&t2,0,worker,&b));pthread_join(t1,0);pthread_join(t2,0);
 idr_destroy(&a);idr_destroy(&b);idr_destroy(&a);
 struct drm_file file;idr_init(&file.syncobj_idr);idr_init(&file.object_idr);struct drm_syncobj sync={1};u32 handle=0;
 atomic_store(&fail_alloc,1);assert(drm_syncobj_get_handle(&file,&sync,&handle)==-EAGAIN && sync.refs==1 && externalLocks==0);
 struct drm_device dev={0};struct gem_funcs funcs={0};struct drm_gem_object gem={&dev,0,1,0,&funcs};
 assert(drm_gem_handle_create_tail(&file,&gem,&handle)==-EAGAIN && gem.refs==1 && gem.handle_count==0 && externalLocks==0);
 atomic_store(&fail_alloc,0);assert(drm_syncobj_get_handle(&file,&sync,&handle)==0 && sync.refs==2);assert(idr_remove(&file.syncobj_idr,(int)handle)==&sync);drm_syncobj_put(&sync);assert(sync.refs==1);
 assert(drm_gem_handle_create_tail(&file,&gem,&handle)==0 && gem.refs==2 && gem.handle_count==1);assert(idr_remove(&file.object_idr,(int)handle)==&gem);drm_gem_object_handle_put_unlocked(&gem);assert(gem.refs==1 && gem.handle_count==0);
 idr_destroy(&file.syncobj_idr);idr_destroy(&file.object_idr);assert(atomic_load(&allocations)==atomic_load(&frees));puts("idr override PASS");}
