// SPDX-License-Identifier: MIT
#include "../GpuController.hpp"
#include <cstdio>
#include <cstdlib>
ServiceTest::Model ServiceTest::model;
using namespace BigSurfGpu;
static unsigned checks=0;
#define CHECK(x) do {++checks;if(!(x)){std::fprintf(stderr,"controller FAIL line %d: %s\n",__LINE__,#x);std::abort();}}while(0)
struct Fixture {
    IOPCIDevice device;IOService owner;Controller controller;
    Fixture() {
        ServiceTest::model={};ServiceTest::model.lifecycleOwner=&owner;
        CHECK(controller.open(&device,&owner));CHECK(device.references==2 && owner.references==1);
    }
    ~Fixture() {
        CHECK(controller.close()==Result::Ok);
        CHECK(device.references==1 && owner.references==1 && !device.openedBy);
        CHECK(ServiceTest::model.mapsOpened==ServiceTest::model.mapsClosed);
        CHECK(!ServiceTest::model.lifecycleLocks);
    }
    void memory() {
        CHECK(controller.prepareMemory({0x2000000,4*1024*1024},DmaMode::DeviceMapped)==Result::Ok);
        CHECK(controller.memorySnapshot().ready);
    }
};
static void displayLifetime() {
    Fixture f;DisplayRegisterAccess access{};
    CHECK(f.controller.prepareDisplayRegisters(access)==Result::Ok && access.io && access.generation);
    CHECK(f.owner.references==2 && ServiceTest::model.mapsOpened==1);
    CHECK(f.controller.close()==Result::Busy && f.device.closes==0 && f.device.references==2);
    DisplayRegisterAccess other{};
    CHECK(f.controller.prepareDisplayRegisters(other)==Result::Busy && !other.io && !other.generation);
    CHECK(f.controller.prepareDisplayRegisters(access)==Result::Busy);
    ServiceTest::model.registers[0x510a0]=0x05000004;
    ServiceTest::model.inGate=true;uint32_t value=0;
    CHECK(access.io->read32(0x510a0,value)==Result::Ok && value==0x05000004);
    ServiceTest::model.inGate=false;
    CHECK(f.controller.releaseDisplayRegisters({})==Result::Invalid);
    CHECK(f.controller.releaseDisplayRegisters({access.io,access.generation+1})==Result::Invalid);
    CHECK(f.owner.references==2 && ServiceTest::model.mapsClosed==0);
    CHECK(f.controller.releaseDisplayRegisters(access)==Result::Ok);
    CHECK(f.owner.references==1 && ServiceTest::model.mapsClosed==1);
    CHECK(f.controller.releaseDisplayRegisters(access)==Result::NotReady);
    CHECK(f.controller.prepareDisplayRegisters(other)==Result::Ok && other.generation>access.generation);
    // Force pointer equality to model allocator reuse: generation still rejects it.
    CHECK(f.controller.releaseDisplayRegisters({other.io,access.generation})==Result::Invalid);
    CHECK(f.controller.close()==Result::Busy && f.owner.references==2);
    CHECK(f.controller.releaseDisplayRegisters(other)==Result::Ok);
}
static void independentLifetimes() {
    for(bool displayFirst:{false,true})for(bool releaseDisplayFirst:{false,true}) {
        Fixture f;DisplayRegisterAccess access{};
        if(displayFirst)CHECK(f.controller.prepareDisplayRegisters(access)==Result::Ok);
        f.memory();
        if(!displayFirst)CHECK(f.controller.prepareDisplayRegisters(access)==Result::Ok);
        CHECK(f.owner.references==3 && ServiceTest::model.mapsOpened==2);
        CHECK(f.controller.close()==Result::Busy);
        CHECK(f.controller.memorySnapshot().ready && ServiceTest::model.mapsClosed==0);
        if(releaseDisplayFirst) {
            CHECK(f.controller.releaseDisplayRegisters(access)==Result::Ok && f.owner.references==2);
            CHECK(f.controller.memorySnapshot().ready);
            CHECK(f.controller.closeMemory()==Result::Ok && f.owner.references==1);
        } else {
            CHECK(f.controller.closeMemory()==Result::Ok && f.owner.references==2);
            CHECK(f.controller.close()==Result::Busy && f.device.closes==0);
            CHECK(f.controller.releaseDisplayRegisters(access)==Result::Ok && f.owner.references==1);
        }
        CHECK(ServiceTest::model.mapsClosed==2);
    }
}
static void retainedBuffer() {
    Fixture f;f.memory();DisplayRegisterAccess access{};
    CHECK(f.controller.prepareDisplayRegisters(access)==Result::Ok);
    BufferHandle handle{};BufferView view{};
    CHECK(f.controller.allocateScanout(4096,4096,handle)==Result::Ok);
    CHECK(f.controller.acquireBuffer(handle,view)==Result::Ok);
    CHECK(f.controller.closeMemory()==Result::Busy && f.owner.references==3);
    CHECK(f.controller.releaseDisplayRegisters(access)==Result::Ok && f.owner.references==2);
    CHECK(f.controller.close()==Result::Busy && !f.device.closes);
    view.memory->release();
    CHECK(f.controller.retireBufferUse(handle)==Result::Ok);
    CHECK(f.controller.freeBuffer(handle)==Result::Ok);
    CHECK(f.controller.closeMemory()==Result::Ok && f.owner.references==1);
}
static void failuresAndReopen() {
    Fixture f;DisplayRegisterAccess access{};
    ServiceTest::model.failMmioOpen=true;
    CHECK(f.controller.prepareDisplayRegisters(access)==Result::Io && !access.io && !access.generation);
    CHECK(f.owner.references==1 && ServiceTest::model.mapsOpened==0);
    ServiceTest::model.failMmioOpen=false;
    CHECK(f.controller.prepareDisplayRegisters(access)==Result::Ok);
    CHECK(f.controller.releaseDisplayRegisters(access)==Result::Ok);
    CHECK(f.controller.close()==Result::Ok && f.device.closes==1);
    DisplayRegisterAccess next{};
    CHECK(f.controller.prepareDisplayRegisters(next)==Result::NotReady);
    CHECK(f.controller.open(&f.device,&f.owner));
    CHECK(f.controller.prepareDisplayRegisters(next)==Result::Ok && next.generation>access.generation);
    CHECK(f.controller.releaseDisplayRegisters({next.io,access.generation})==Result::Invalid);
    CHECK(f.controller.releaseDisplayRegisters(next)==Result::Ok);
}
static void providerAndFramebuffer() {
    Fixture f;CHECK(Controller::matches(&f.device));IOService foreign;
    CHECK(!Controller::matches(&foreign));
    for(unsigned offset:{0U,2U,0x2cU,0x2eU}) {
        const auto saved=f.device.config[offset];f.device.config[offset]=0xffff;
        CHECK(!Controller::matches(&f.device));f.device.config[offset]=saved;
    }
    CHECK(!f.controller.open(&f.device,&f.owner));
    IODeviceMemory mmio(0x2014000000,0x1000000),aperture(0x2000000000,0x10000000);
    f.device.bars[0x10]=&mmio;f.device.bars[0x18]=&aperture;
    // The published value is a BAR2 (stolen-memory) offset, not a GGTT address.
    uint64_t gpu=99;
    auto range=f.controller.inheritedFramebuffer(0x2000800000,7680000,&gpu);
    CHECK(range && range->physical==0x2000800000 && range->length==7680000 && gpu==0x800000);range->release();
    gpu=99;CHECK(!f.controller.inheritedFramebuffer(0x2014000000,4096,&gpu) && gpu==99);
    CHECK(!f.controller.inheritedFramebuffer(0x2000800001,4096,&gpu) && gpu==99);
    aperture.contiguous=4096;
    CHECK(!f.controller.inheritedFramebuffer(0x2000800000,7680000,&gpu) && gpu==99);
    aperture.contiguous=aperture.length;
    // A different descriptor base changes the independently derived address;
    // the value must not come from a historical Surface/GOP constant.
    aperture.physical-=0x400000;
    range=f.controller.inheritedFramebuffer(0x2000800000,7680000,&gpu);
    CHECK(range && gpu==0xc00000);range->release();
    range=f.controller.inheritedFramebuffer(0x2000800000,4096);CHECK(range);range->release();
}
static void inheritedMapping() {
    Fixture f;
    CHECK(f.controller.verifyInheritedMapping({0xfea00000,pageSize},0x800000)==Result::NotReady);
    f.memory();
    ServiceTest::model.registers[0x800000+(0xfea00000/pageSize)*8]=0x800003;
    CHECK(f.controller.verifyInheritedMapping({0xfea00000,pageSize},0x800000)==Result::Ok);
    CHECK(f.controller.verifyInheritedMapping({0xfea00000,pageSize},0x801000)==Result::Conflict);
    CHECK(!ServiceTest::model.lifecycleLocks && f.controller.memorySnapshot().powerIdle);
    CHECK(f.controller.closeMemory()==Result::Ok);
}
static void yieldProvider() {
    {
        // #102: the open goes, the retain, memory and display stay live.
        Fixture f;f.memory();DisplayRegisterAccess access{};
        CHECK(f.controller.prepareDisplayRegisters(access)==Result::Ok && f.owner.references==3);
        CHECK(f.controller.yieldProvider()==Result::Ok);
        CHECK(!f.device.openedBy && f.device.opens==1 && f.device.closes==1 && f.device.references==2);
        CHECK(f.controller.device()==&f.device && f.controller.memorySnapshot().ready);
        CHECK(f.owner.references==3 && ServiceTest::model.mapsClosed==0);
        ServiceTest::model.registers[0x510a0]=0x05000004;
        ServiceTest::model.inGate=true;uint32_t value=0;
        CHECK(access.io->read32(0x510a0,value)==Result::Ok && value==0x05000004);
        ServiceTest::model.inGate=false;
        CHECK(f.controller.yieldProvider()==Result::Invalid && f.device.closes==1);
        // No new lease on a device it no longer has open.
        DisplayRegisterAccess other{};
        CHECK(f.controller.prepareDisplayRegisters(other)==Result::NotReady && !other.io);
        CHECK(f.controller.closeMemory()==Result::Ok && f.owner.references==2);
        CHECK(f.controller.prepareMemory({0x2000000,4*1024*1024},DmaMode::DeviceMapped)==Result::NotReady);
        CHECK(f.controller.close()==Result::Busy && f.device.references==2);
        CHECK(f.controller.releaseDisplayRegisters(access)==Result::Ok);
        CHECK(f.controller.prepareDisplayRegisters(other)==Result::NotReady && !other.io);
        // Another client may now open the device; close() must not close it.
        IOService next;CHECK(f.device.open(&next) && f.device.openedBy==&next);
        CHECK(f.controller.close()==Result::Ok && f.device.closes==1 && f.device.openedBy==&next);
        CHECK(f.device.references==1 && f.owner.references==1);
        f.device.close(&next);
        CHECK(f.controller.yieldProvider()==Result::NotReady);
        // Reopen after close: a fresh open can be yielded again.
        CHECK(f.controller.open(&f.device,&f.owner) && f.device.opens==3);
        CHECK(f.controller.yieldProvider()==Result::Ok && f.device.closes==3 && !f.device.openedBy);
    }
    {
        // Yield with no lease: close only releases the provider.
        Fixture f;
        CHECK(f.controller.yieldProvider()==Result::Ok && f.device.closes==1);
        CHECK(f.controller.close()==Result::Ok && f.device.closes==1 && f.device.references==1);
        CHECK(f.controller.open(&f.device,&f.owner));
    }
    {
        // Before any open.
        IOPCIDevice device;IOService owner;Controller controller;
        ServiceTest::model={};ServiceTest::model.lifecycleOwner=&owner;
        CHECK(controller.yieldProvider()==Result::NotReady && !device.closes);
        CHECK(controller.close()==Result::Ok && device.references==1);
    }
}
int main() {
    inheritedMapping();displayLifetime();independentLifetimes();retainedBuffer();failuresAndReopen();providerAndFramebuffer();yieldProvider();
    std::printf("{\"PASS\":%u,\"FAIL\":0}\n",checks);
}
