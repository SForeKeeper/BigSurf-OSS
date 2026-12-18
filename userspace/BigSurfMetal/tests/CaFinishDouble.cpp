// #921 FinishThrottleTests' stand-in for QuartzCore's throttle finish: exports CA::OGL::MetalContext::finish() and
// CA::OGL::MetalContext::set_surface(CA::OGL::Surface*) under their real mangled names, so the plugin's call-site
// classifier (dladdr of -waitUntilCompleted's two return addresses) sees the names it sees in WindowServer.
// finish() calls -waitUntilCompleted on the context's buffer, as QuartzCore's does after its flush; set_surface()
// calls finish(); read_back() is a caller that is not set_surface().
// Build: xcrun clang++ -target x86_64-apple-macos14.4 -std=c++17 -O0 -fno-optimize-sibling-calls -fno-omit-frame-pointer \
//          -dynamiclib tests/CaFinishDouble.cpp -o libCaFinishDouble.dylib -lobjc
#include <objc/message.h>
#include <objc/runtime.h>

static volatile int g_after;   // work after each call, so none of them is a tail call

namespace CA { namespace OGL {
struct Surface;
struct MetalContext {
    void *buffer;
    __attribute__((noinline)) void finish();
    __attribute__((noinline)) void set_surface(Surface *s);
    __attribute__((noinline)) void read_back();
};
void MetalContext::finish()
{
    ((void (*)(void *, SEL))objc_msgSend)(buffer, sel_registerName("waitUntilCompleted"));
    g_after = g_after + 1;
}
void MetalContext::set_surface(Surface *s)
{
    (void)s;
    finish();
    g_after = g_after + 1;
}
void MetalContext::read_back()
{
    finish();
    g_after = g_after + 1;
}
} }

extern "C" __attribute__((visibility("default"))) void ca_double_throttle(void *buffer)
{
    CA::OGL::MetalContext c{buffer};
    c.set_surface(nullptr);
    g_after = g_after + 1;
}
extern "C" __attribute__((visibility("default"))) void ca_double_readback(void *buffer)
{
    CA::OGL::MetalContext c{buffer};
    c.read_back();
    g_after = g_after + 1;
}
