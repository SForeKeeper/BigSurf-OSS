/*
 * Interface between the Mesa drm-shim front end (xe_shim_core.c, Mesa headers) and the xe adapter
 * (xe_noop_drm_shim.c, Linux 6.14 uAPI headers and T1's fake xe). It carries no DRM types, so neither side sees the
 * other's uAPI headers: Mesa bffd919 ships a newer xe_drm.h than the 6.14 copy the fake and the kext use.
 */
#ifndef XE_SHIM_H
#define XE_SHIM_H

struct xe_shim_file;

/* Reads BSXE_XE_SHIM_* once; called before the first open. */
void xe_shim_init(void);
/* One drm_file (one fake xe instance). 0 or a positive errno; *out is set on success. */
int xe_shim_file_open(struct xe_shim_file **out);
/* drm_file release: the fake frees everything the file still holds. */
void xe_shim_file_close(struct xe_shim_file *file);
/* One ioctl on an open file: 0 or a positive errno (the caller sets errno and returns -1). */
int xe_shim_ioctl(struct xe_shim_file *file, unsigned long request, void *arg);
/* Called for mmap(2) on the node, which the xe path never uses on Darwin (NMX_DRM_IOCTL_MMAP maps instead). */
void xe_shim_note_mmap(unsigned long long offset, unsigned long long length);
/* Writes the JSON report to BSXE_XE_SHIM_REPORT, if set; registered with atexit by xe_shim_init. */
void xe_shim_report(void);
/* Host tests only: one of the file's fake counters (fake_xe_stats names); 0 when found, ENOENT otherwise. */
int xe_shim_fake_stat(struct xe_shim_file *file, const char *name, long long *out);

/* Host tests may rendezvous with another thread inside the retry ioctl, while ANV holds its device mutex.
 * The callback must return without issuing a shim ioctl. It fires once after the configured first refusal. */
void xe_shim_on_exec_retry(void (*callback)(void));
void xe_shim_userptr_counts(unsigned long long out[2]);

#endif
