#include "../WakeResource.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
int main() {
    using namespace BigSurfSAMWake;
    uint8_t resource[sizeof(WakeDescriptor) * 2 + 2] {};
    memcpy(resource, WakeDescriptor, sizeof(WakeDescriptor));
    resource[sizeof(WakeDescriptor)] = 0x79;
    const size_t length = sizeof(WakeDescriptor) + 2;
    assert(exactWakeResource(resource, length));
    for (size_t byte : {size_t(7), size_t(23), size_t(32)}) {
        resource[byte] ^= 1;
        assert(!exactWakeResource(resource, length));
        resource[byte] ^= 1;
    }
    for (size_t size = 0; size < length; ++size) assert(!exactWakeResource(resource, size));
    memcpy(resource + sizeof(WakeDescriptor), WakeDescriptor, sizeof(WakeDescriptor));
    resource[sizeof(WakeDescriptor) * 2] = 0x79;
    assert(!exactWakeResource(resource, sizeof(resource)));
    std::puts("PASS: exact saved SAM wake descriptor, pin/source/flags changes, all truncations, duplicate rejected");
}
