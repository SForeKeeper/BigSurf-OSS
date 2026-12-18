// Host test of the legacy surface shape path (#99): the real shapeSurface, getLevelOffset and
// populateAccelConfig bodies, spliced in at ACTUAL_METHODS, against byte-layout family doubles.
#include <cassert>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include "SurfaceShape.hpp"

struct IOAccelSurface {};
struct IOAccelResource2 {
    IOAccelSurface *surface = nullptr;
    unsigned calls = 0, width = 0, height = 0, length = 0, pitch = 0, bytes = 0;
    virtual ~IOAccelResource2() = default;
    // The family records length/pitch and allocates the backing (0x232f5); only the arguments matter.
    virtual bool initSurfaceBuffer(IOAccelSurface *s, unsigned w, unsigned h, unsigned len, unsigned p, unsigned b)
    {
        surface = s, calls++, width = w, height = h, length = len, pitch = p, bytes = b;
        return true;
    }
};
struct BigSurfSurface : IOAccelSurface {
    alignas(8) uint8_t raw[0x1338] = {};
    void shapeSurface(unsigned int, unsigned short, unsigned short);
};
struct BigSurfResource {
    alignas(8) uint8_t raw[0x180] = {};
    uint64_t getLevelOffset(unsigned char, unsigned char, int *);
    void calculateIOSurfaceDeviceCacheVRAMBytes(unsigned long long *, unsigned long long *);
};
constexpr uint64_t PAGE_MASK = 4095;
struct IOAccelConfig;
struct BigSurfAccel {
    unsigned fFramebufferCount = 1;
    void populateAccelConfig(IOAccelConfig *);
};

// ACTUAL_METHODS

static IOAccelResource2 buffers[bsaccel::kSurfaceBufferCount];

// Attaches doubles at exactly the given bits (update_shape's mask); the other slots stay null.
static void prepare(BigSurfSurface &s, uint32_t mode, uint32_t attached)
{
    memcpy(s.raw + 0x11b0, &mode, sizeof(mode));
    for (unsigned i = 0; i < bsaccel::kSurfaceBufferCount; i++) {
        buffers[i] = IOAccelResource2();
        IOAccelResource2 *p = (attached & (1u << i)) ? &buffers[i] : nullptr;
        memcpy(s.raw + 0x11c0 + 8 * i, &p, sizeof(p));
    }
}

int main()
{
    // WindowServer's front/back pair, BGRA (mode 4), the Surface's 2880x1920 panel.
    {
        BigSurfSurface s;
        prepare(s, 4, 0x3);
        s.shapeSurface(0x3, 2880, 1920);
        for (unsigned i : {0u, 1u}) {
            const IOAccelResource2 &b = buffers[i];
            assert(b.calls == 1 && b.surface == &s && b.width == 2880 && b.height == 1920);
            assert(b.bytes == 4 && b.pitch == 11520 && b.length == 11520u * 1920);
        }
    }
    // Every bit ICL shapes, plus the ones it never touches (3, 4, 5, 11, 13+), which have no buffer.
    {
        BigSurfSurface s;
        prepare(s, 0x1000000 | 3, 0x17c7);
        s.shapeSurface(0xffffffff, 33, 3);
        for (unsigned i = 0; i < bsaccel::kSurfaceBufferCount; i++) {
            bool shaped = 0x17c7 & (1u << i);
            assert(buffers[i].calls == (shaped ? 1u : 0u));
        }
        assert(buffers[0].bytes == 2 && buffers[0].pitch == 128 && buffers[0].length == 4096);   // 66 -> 128
        assert(buffers[8].bytes == 2 && buffers[12].bytes == 2);
    }
    // Colour table ends and fallbacks; 32-bit float depth (0x7000000) is 8 bytes.
    assert(bsaccel::surfaceBufferBytes(12, 0) == 8 && bsaccel::surfaceBufferBytes(13, 0) == 16);
    assert(bsaccel::surfaceBufferBytes(14, 0) == 4);
    assert(bsaccel::surfaceBufferBytes(15, 0) == 4 && bsaccel::surfaceBufferBytes(0, 0) == 4);
    assert(bsaccel::surfaceBufferBytes(0x7000000, 9) == 8 && bsaccel::surfaceBufferBytes(0, 10) == 4);
    // A zero-sized shape passes length 0; initSurfaceBuffer then allocates nothing (0x23371).
    {
        BigSurfSurface s;
        prepare(s, 4, 0x1);
        s.shapeSurface(0x1, 0, 1080);
        assert(buffers[0].calls == 1 && buffers[0].length == 0 && buffers[0].pitch == 0);
    }
    // Row bytes for the CPU lock: +0xb8, else +0xc0, at offset 0.
    {
        BigSurfResource r;
        uint64_t pitch = 256;
        memcpy(r.raw + 0xc0, &pitch, sizeof(pitch));
        int out = -1;
        assert(r.getLevelOffset(0, 0, &out) == 0 && out == 256);
        pitch = 11520;
        memcpy(r.raw + 0xb8, &pitch, sizeof(pitch));
        assert(r.getLevelOffset(0, 0, &out) == 0 && out == 11520);
        assert(r.getLevelOffset(0, 0, nullptr) == 0);
    }
    // An IOSurface resource reports its whole system memory (+0xd0, page-rounded) and 1, as WTLIntelGfx.
    {
        BigSurfResource r;
        uint64_t length = 22118400 + 100;
        memcpy(r.raw + 0xd0, &length, sizeof(length));
        unsigned long long bytes = 0, second = 0;
        r.calculateIOSurfaceDeviceCacheVRAMBytes(&bytes, &second);
        assert(bytes == ((length + 4095) & ~4095ull) && second == 1);
    }
    // Unified memory is added to the family defaults, AccelCaps (+0xc) is ICL's 0xb and display pipes are
    // enabled (+0x47, as ICL); nothing else in the config changes.
    {
        uint32_t config[32] = {0x11, 0x22, 0x4, 0x33};
        uint8_t expected[sizeof config];
        memcpy(expected, config, sizeof config);
        uint32_t flags = 0x4 | 0x200000; memcpy(expected + 8, &flags, sizeof flags); expected[0x47] = 1;
        uint32_t caps = 0xb; memcpy(expected + 0xc, &caps, sizeof caps);
        BigSurfAccel().populateAccelConfig(reinterpret_cast<IOAccelConfig *>(config));
        assert(memcmp(config, expected, sizeof config) == 0);
        // With N heads the framebuffer limit at +0x28 (family default 1) becomes N, as ICL writes 4.
        BigSurfAccel heads; heads.fFramebufferCount = 3; config[0x28 / 4] = 1; expected[0x28] = 3;
        heads.populateAccelConfig(reinterpret_cast<IOAccelConfig *>(config));
        assert(memcmp(config, expected, sizeof config) == 0);
    }
}
