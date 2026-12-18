/*
 * BigSurfVA compat (#450 E2): POSIX unnamed semaphores for media-driver on Darwin.
 *
 * Darwin declares sem_init()/sem_timedwait() but sem_init() fails with ENOSYS and sem_timedwait() does not exist,
 * so every MOS_SEMAPHORE (mos_defs_specific.h) and MEDIA_SEM_T (media_libva_common_next.h) would fail to be created.
 * media-driver uses them by value (the object is allocated with MOS_AllocMemory and released with free(), with no
 * sem_destroy() call in MosDestroySemaphore), so this is a counter under a mutex and a condition variable held
 * inside the object: nothing outlives the memory. Semantics follow POSIX: sem_timedwait takes an absolute
 * CLOCK_REALTIME deadline, sem_trywait fails with EAGAIN at zero. Included by patch media-driver/0004 after
 * <semaphore.h>, so the system prototypes keep their names.
 */
#ifndef BIGSURF_VA_SEMAPHORE_H
#define BIGSURF_VA_SEMAPHORE_H
#include <semaphore.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>

typedef struct {
    pthread_mutex_t m;
    pthread_cond_t c;
    unsigned v;
} bigsurf_va_sem_t;

static inline int bigsurf_va_sem_init(bigsurf_va_sem_t *s, int pshared, unsigned value)
{
    if (pshared) { errno = ENOSYS; return -1; }
    if (pthread_mutex_init(&s->m, NULL)) return -1;
    if (pthread_cond_init(&s->c, NULL)) { pthread_mutex_destroy(&s->m); return -1; }
    s->v = value;
    return 0;
}

static inline int bigsurf_va_sem_destroy(bigsurf_va_sem_t *s)
{
    pthread_cond_destroy(&s->c);
    pthread_mutex_destroy(&s->m);
    return 0;
}

static inline int bigsurf_va_sem_post(bigsurf_va_sem_t *s)
{
    pthread_mutex_lock(&s->m);
    s->v++;
    pthread_cond_signal(&s->c);
    pthread_mutex_unlock(&s->m);
    return 0;
}

static inline int bigsurf_va_sem_wait(bigsurf_va_sem_t *s)
{
    pthread_mutex_lock(&s->m);
    while (s->v == 0)
        pthread_cond_wait(&s->c, &s->m);
    s->v--;
    pthread_mutex_unlock(&s->m);
    return 0;
}

static inline int bigsurf_va_sem_trywait(bigsurf_va_sem_t *s)
{
    int ret = 0;
    pthread_mutex_lock(&s->m);
    if (s->v == 0) { errno = EAGAIN; ret = -1; } else s->v--;
    pthread_mutex_unlock(&s->m);
    return ret;
}

static inline int bigsurf_va_sem_timedwait(bigsurf_va_sem_t *s, const struct timespec *abstime)
{
    int ret = 0, err = 0;
    pthread_mutex_lock(&s->m);
    while (s->v == 0 && err == 0)
        err = pthread_cond_timedwait(&s->c, &s->m, abstime);   /* absolute, CLOCK_REALTIME, as sem_timedwait */
    if (s->v == 0) { errno = err == ETIMEDOUT ? ETIMEDOUT : EINVAL; ret = -1; } else s->v--;
    pthread_mutex_unlock(&s->m);
    return ret;
}

#define sem_t bigsurf_va_sem_t
#define sem_init bigsurf_va_sem_init
#define sem_destroy bigsurf_va_sem_destroy
#define sem_post bigsurf_va_sem_post
#define sem_wait bigsurf_va_sem_wait
#define sem_trywait bigsurf_va_sem_trywait
#define sem_timedwait bigsurf_va_sem_timedwait
#endif
