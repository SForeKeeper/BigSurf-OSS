/*
 * drm-shim core for the BigSurfXe xe noop shim (PLAN §5.7 B2), in place of Mesa's src/drm-shim/device.c.
 *
 * Mesa's Darwin front end (src/drm-shim/drm_shim_darwin.c from the patched tree, compiled unchanged into the same
 * dylib) interposes open/close/stat/ioctl/mmap/opendir on /dev/dri/renderD128 and calls the drm_shim_* entry points
 * below. device.c cannot be used: it answers the core DRM ioctls itself (GEM_CLOSE from its own handle table,
 * SYNCOBJ_* as stubs that always return handle 1), while every handle here must belong to the fake xe. So this file
 * keeps only the fd registry and hands every ioctl on the node to the xe adapter (xe_noop_drm_shim.c), one adapter
 * file per open, shared by dup()ed fds as one drm_file is in the kernel.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "drm-shim/drm_shim.h"

#include "xe_shim.h"

struct shim_device shim_device;

/* One drm_file; base must stay first: the front end only passes struct shim_fd pointers back to us. */
struct core_file {
   struct shim_fd base;
   struct xe_shim_file *file;
   int open_errno;
};

struct core_fd {
   struct core_fd *next;
   int fd;
   struct core_file *file;
};

static pthread_mutex_t core_lock = PTHREAD_MUTEX_INITIALIZER;
static struct core_fd *core_fds;
static bool core_inited;

void
drm_shim_device_init(void)
{
   xe_shim_init();
   const char *platform = getenv("INTEL_STUB_GPU_PLATFORM");
   if (platform && strcmp(platform, "lnl") != 0) {
      /* The fake models one Lunar Lake xe device and nothing else. */
      fprintf(stderr, "bsxe xe shim: INTEL_STUB_GPU_PLATFORM=%s, but only lnl (0x64a0) is modelled\n", platform);
      exit(78);
   }
   shim_device.driver_name = "xe";
   drm_shim_pci_device_setup(0x8086, 0x64a0, "0000:00:02.0", "xe");
   core_inited = true;
}

void
drm_shim_fd_register(int fd, struct shim_fd *shared)
{
   struct core_fd *entry = calloc(1, sizeof(*entry));
   if (!entry)
      abort();
   struct core_file *file = (struct core_file *)shared;
   if (!file) {
      file = calloc(1, sizeof(*file));
      if (!file)
         abort();
      file->base.fd = fd;
      file->open_errno = xe_shim_file_open(&file->file);
   }
   pthread_mutex_lock(&core_lock);
   file->base.refcount++;
   entry->fd = fd;
   entry->file = file;
   entry->next = core_fds;
   core_fds = entry;
   pthread_mutex_unlock(&core_lock);
}

void
drm_shim_fd_unregister(int fd)
{
   struct core_file *release = NULL;
   pthread_mutex_lock(&core_lock);
   for (struct core_fd **p = &core_fds; *p; p = &(*p)->next) {
      struct core_fd *entry = *p;
      if (entry->fd != fd)
         continue;
      *p = entry->next;
      if (--entry->file->base.refcount == 0)
         release = entry->file;
      free(entry);
      break;
   }
   pthread_mutex_unlock(&core_lock);
   if (release) {
      if (release->file)
         xe_shim_file_close(release->file);
      free(release);
   }
}

struct shim_fd *
drm_shim_fd_lookup(int fd)
{
   if (!core_inited || fd < 0)
      return NULL;
   struct shim_fd *found = NULL;
   pthread_mutex_lock(&core_lock);
   for (struct core_fd *entry = core_fds; entry; entry = entry->next) {
      if (entry->fd == fd) {
         found = &entry->file->base;
         break;
      }
   }
   pthread_mutex_unlock(&core_lock);
   return found;
}

int
drm_shim_ioctl(int fd, unsigned long request, void *arg)
{
   struct core_file *file = (struct core_file *)drm_shim_fd_lookup(fd);
   if (!file) {
      errno = EBADF;
      return -1;
   }
   if (!file->file) {
      errno = file->open_errno ? file->open_errno : EBADF;
      return -1;
   }
   int rc = xe_shim_ioctl(file->file, request, arg);
   if (rc) {
      errno = rc;
      return -1;
   }
   return 0;
}

void *
drm_shim_mmap(struct shim_fd *shim_fd, size_t length, int prot, int flags, int fd, off64_t offset)
{
   (void)shim_fd;
   (void)prot;
   (void)flags;
   (void)fd;
   xe_shim_note_mmap((unsigned long long)offset, (unsigned long long)length);
   errno = ENODEV;
   return MAP_FAILED;
}
