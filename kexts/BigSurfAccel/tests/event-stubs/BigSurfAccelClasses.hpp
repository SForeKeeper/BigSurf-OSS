#pragma once
#define BIGSURF_ACCEL_CLAIM_KEY "bigsurfxe-claimed"
class IOGraphicsAccelerator2 { public: virtual ~IOGraphicsAccelerator2() = default; virtual void free(); };
class IOBufferMemoryDescriptor { public: void *address = nullptr; int releases = 0; void *getBytesNoCopy() { return address; } void release() { ++releases; } };
class IOFramebuffer;
class BigSurfAccel : public IOGraphicsAccelerator2 { public: IOBufferMemoryDescriptor *fStamps = nullptr; static constexpr unsigned kMaxHeads = 4; IOFramebuffer *fFramebuffers[kMaxHeads] = {}; unsigned fFramebufferCount = 0; void free() override; };
class IOAccelEventMachineFast2 {
public:
    bool init(IOGraphicsAccelerator2 *, unsigned int, int);
    void setStampBaseAddress(volatile unsigned int *);
};
class BigSurfEventMachine : public IOAccelEventMachineFast2 {
public: bool init(IOGraphicsAccelerator2 *, unsigned int, int);
};
