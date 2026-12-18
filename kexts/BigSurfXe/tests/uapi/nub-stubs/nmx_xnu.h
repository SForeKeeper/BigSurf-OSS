#pragma once
int nmx_xnu_uc_open(const char *, int *);
int nmx_xnu_uc_ioctl(int, unsigned long, void *);
void nmx_xnu_uc_close(int);
