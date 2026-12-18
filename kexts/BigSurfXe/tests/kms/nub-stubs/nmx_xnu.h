#pragma once
#include <cstddef>
#include <cstdint>
int nmx_xnu_uc_open(const char *, int *);
int nmx_xnu_uc_ioctl(int, unsigned long, void *);
void nmx_xnu_uc_close(int);
int nmx_xnu_dma_map(void *pci, uint64_t pa, size_t size, uint64_t dma_mask, uint64_t *dma_addr, void **handle);
void nmx_xnu_dma_unmap(void *handle);
