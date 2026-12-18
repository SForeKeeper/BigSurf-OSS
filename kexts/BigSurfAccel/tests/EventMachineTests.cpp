// Exercise the production initializer with a family model of its init and stamp setup.
#define BIGSURF_ACCEL_KEXT 1
#include "../src/EventMachine.cpp"
#include "../../BigSurfXe/tests/core/Check.hpp"
OSObject *kOSBooleanTrue = nullptr;
static int baseCalls, setterCalls; static bool baseResult = true;
static IOGraphicsAccelerator2 *seenOwner; static unsigned seenTimeout; static int seenCount;
static volatile unsigned int *seenBase;
static IOBufferMemoryDescriptor *expectedBacking; static IOFramebuffer *expectedFramebuffers; static int familyFreeCalls;
void IOGraphicsAccelerator2::free() {
    auto owner = static_cast<BigSurfAccel *>(this);
    CHECK(owner->fStamps == expectedBacking);
    CHECK_EQ(expectedBacking->releases, 0); CHECK_EQ(expectedFramebuffers[0].releases + expectedFramebuffers[1].releases, 0);
    CHECK_EQ(*static_cast<unsigned int *>(expectedBacking->getBytesNoCopy()), 0x12345678u);
    ++familyFreeCalls; delete this;
}
bool IOAccelEventMachineFast2::init(IOGraphicsAccelerator2 *owner, unsigned timeout, int count) {
    ++baseCalls; seenOwner = owner; seenTimeout = timeout; seenCount = count; return baseResult;
}
void IOAccelEventMachineFast2::setStampBaseAddress(volatile unsigned int *address) {
    ++setterCalls; seenBase = address;
}
int main() {
    BigSurfEventMachine machine; BigSurfAccel owner; IOBufferMemoryDescriptor buffer; unsigned int stamp = 0x12345678;
    owner.fStamps = &buffer; buffer.address = &stamp;
    CHECK(!machine.init(&owner, 1000, 0)); CHECK(!machine.init(&owner, 1000, 2));
    CHECK_EQ(baseCalls, 0); CHECK_EQ(setterCalls, 0); baseResult = false;
    CHECK(!machine.init(&owner, 987, 1)); CHECK_EQ(baseCalls, 1); CHECK_EQ(setterCalls, 0);
    baseResult = true; CHECK(machine.init(&owner, 987, 1));
    CHECK_EQ(baseCalls, 2); CHECK_EQ(setterCalls, 1); CHECK(seenOwner == &owner);
    CHECK_EQ(seenTimeout, 987u); CHECK_EQ(seenCount, 1); CHECK(seenBase == &stamp);
    CHECK_EQ(stamp, 0x12345678u); // initialization never fabricates completion
    // Every head's framebuffer is released after the family free, which deletes the accelerator.
    IOFramebuffer framebuffers[2]; expectedFramebuffers = framebuffers;
    auto heapOwner = new BigSurfAccel; heapOwner->fStamps = &buffer; expectedBacking = &buffer;
    heapOwner->fFramebuffers[0] = &framebuffers[0]; heapOwner->fFramebuffers[1] = &framebuffers[1]; heapOwner->fFramebufferCount = 2;
    heapOwner->free(); CHECK_EQ(familyFreeCalls, 1); CHECK_EQ(buffer.releases, 1);
    CHECK_EQ(framebuffers[0].releases, 1); CHECK_EQ(framebuffers[1].releases, 1);
    return finishSuite("accel-event-machine");
}
