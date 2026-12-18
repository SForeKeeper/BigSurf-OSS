/* Test-only: the counters and controls of libdrm_fd_interpose.c (PLAN-ADDENDA A-OV-1). */
#ifndef BSXE_LIBDRM_FD_INTERPOSE_H
#define BSXE_LIBDRM_FD_INTERPOSE_H

struct bsxe_fdt_counts {
    unsigned long fstat;    /* fstat(2) calls from libdrm */
    unsigned long ioctl;    /* ioctl(2) calls from libdrm */
    unsigned long uc_open;  /* IOServiceOpen of the stand-in BigSurfXeAccel, type 'BSXD' */
    unsigned long uc_call;  /* IOConnectCallMethod on a stand-in client */
    unsigned long uc_close; /* IOServiceClose of a stand-in client */
    unsigned uc_last;       /* the client of the last call */
};

void bsxe_fdt_get(struct bsxe_fdt_counts *out);
void bsxe_fdt_deny_open(const char *path, int err); /* open(2) of path fails with err */
void bsxe_fdt_eperm_ioctls(int fd);                 /* ioctl(2) on fd fails with EPERM (-1: none) */
void bsxe_fdt_deny_dri_dir(int on);                 /* opendir("/dev/dri") fails with EPERM */

#endif
