#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/InputSession.hpp"
#include <cassert>
#include <mutex>
#include <thread>
#include <vector>
#include <cstdio>

int main() {
    TypeCover::InputReportLayout layout;
    const uint8_t descriptor[] = {0x85,3,0x75,8,0x95,64,0x81,2};
    assert(layout.parse(descriptor, sizeof(descriptor)));
    TypeCover::InputSession session;
    std::mutex gate;
    std::vector<unsigned> delivered;
    unsigned releases = 0;
    auto consume = [&](const uint8_t* bytes, size_t count) {
        assert(count == 65);
        // Copy before caller mutates its borrowed transport storage.
        delivered.push_back(unsigned(bytes[1]) | (unsigned(bytes[2]) << 8));
    };
    uint8_t bytes[65] {};
    bytes[0] = 3;
    assert(!session.deliver(layout, bytes, sizeof(bytes), consume));
    session.open();
    // One producer models SAM's serialized callback dispatch. Each callback
    // completes under the HID gate before the same transport storage is reused.
    std::thread producer([&] {
        for (unsigned index = 0; index < 2000; ++index) {
            bytes[1] = index & 255; bytes[2] = index >> 8;
            std::lock_guard<std::mutex> lock(gate);
            assert(session.deliver(layout, bytes, sizeof(bytes), consume));
        }
    });
    producer.join();
    assert(delivered.size() == 2000);
    for (unsigned index = 0; index < delivered.size(); ++index)
        assert(delivered[index] == index);
    {
        std::lock_guard<std::mutex> lock(gate);
        session.close([&] { ++releases; });
        session.close([&] { ++releases; });
        assert(!session.deliver(layout, bytes, sizeof(bytes), consume));
    }
    assert(releases == 1 && delivered.size() == 2000);
    session.open();
    assert(session.deliver(layout, bytes, sizeof(bytes), consume));
    session.close([&] { ++releases; });
    assert(releases == 2);
    std::puts("InputSession: 2000 >32-byte reports preserved, close releases once, late input rejected");
}
