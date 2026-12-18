#pragma once
// Host stand-in for the head buffer (#107 B2 BigSurfHeadFramebuffer): wired
// bytes the test can read; the physical address is the host address.
#include <IOKit/graphics/IOFramebuffer.h>
enum { kIODirectionInOut = 3 };
inline bool &mockBufferFailure() { static bool fail = false; return fail; }
inline unsigned &mockBufferAllocations() { static unsigned n = 0; return n; }
inline int &mockBufferFailAfter() { static int n = -1; return n; }
class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    explicit IOBufferMemoryDescriptor(size_t n) : IOMemoryDescriptor(0, n), bytes(n) { physical = uint64_t(uintptr_t(bytes.data())); }
    static IOBufferMemoryDescriptor *withOptions(IOOptionBits, size_t capacity, size_t) {
        ++mockBufferAllocations();
        if (mockBufferFailure() || mockBufferFailAfter() == 0) return nullptr;
        if (mockBufferFailAfter() > 0) --mockBufferFailAfter();
        return new IOBufferMemoryDescriptor(capacity);
    }
    void *getBytesNoCopy() { return bytes.data(); }
    std::vector<uint8_t> bytes;
};
