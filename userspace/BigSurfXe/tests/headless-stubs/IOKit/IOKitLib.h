#pragma once
#include <stdint.h>
#include <stddef.h>
typedef unsigned int io_service_t; typedef unsigned int io_connect_t; typedef int kern_return_t;
#define kIOMainPortDefault 0
#define IO_OBJECT_NULL 0
#define KERN_SUCCESS 0
void *IOServiceMatching(const char *); io_service_t IOServiceGetMatchingService(int, void *);
int mach_task_self(void); kern_return_t IOServiceOpen(io_service_t,int,uint32_t,io_connect_t *);
kern_return_t IOConnectCallStructMethod(io_connect_t,uint32_t,const void *,size_t,void *,size_t *);
kern_return_t IOConnectCallMethod(io_connect_t,uint32_t,const uint64_t *,uint32_t,const void *,size_t,uint64_t *,uint32_t *,void *,size_t *);
int IOServiceClose(io_connect_t); int IOObjectRelease(io_service_t);
