// SPDX-License-Identifier: GPL-2.0-or-later
// Literal PCI capability encodings for the MSI-X selection rules. Values come
// from the PCI specification, IOPCIFamilyDefinitions.h and the first Surface
// ioreg capture; no reference source, IOKit runtime or hardware is executed.
#include "InterruptMode.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
using namespace be201bt;
static unsigned checks;
static void check(bool ok,const char *name) { ++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",name);std::exit(1);} }
static void interruptTypes() {
    check(InterruptPCIMessaged==0x00010000 && InterruptPCIMessagedX==0x00020000,"IOPCIFamily getInterruptType bits");
    // Surface capture: second specifier <0300000000000100> is MSI only.
    check(!(0x00010000u & InterruptPCIMessagedX),"plain MSI specifier is not an MSI-X source");
    check((0x00030000u & InterruptPCIMessagedX)!=0,"MSI-X keeps the MSI bit and adds MessagedX");
}
static void controls() {
    check(msixTableSize(0x0000)==1 && msixTableSize(0x000f)==16 && msixTableSize(0x07ff)==2048,"table size field");
    check(msixTableSize(0xc00f)==16,"enable and mask bits do not change size");
    check(msixEnabledUnmasked(0x800f),"enabled, function unmasked");
    check(!msixEnabledUnmasked(0x000f),"MSI-X disabled (first Surface run)");
    check(!msixEnabledUnmasked(0xc00f),"function mask set");
    check(!msixEnabledUnmasked(0x400f),"masked and disabled");
    // Surface capture: IOPCIMSIMessageControl=128 is 64-bit capable, disabled.
    check(!msiEnabled(128) && msiEnabled(129),"MSI enable bit");
}
static void vectors() {
    check(controllerVectorInTable(0,0x0000),"vector zero in single-entry table");
    check(!controllerVectorInTable(1,0x0000),"stray write outside single-entry table");
    check(controllerVectorInTable(3,0x000f) && controllerVectorInTable(15,0x000f),"stray write inside sixteen-entry table");
    check(!controllerVectorInTable(16,0x000f) && !controllerVectorInTable(200,0x800f),"stray write past sixteen-entry table");
}
static void table() {
    check(tableEntryZeroInBar0(0x2000,0x000f,0x4000),"BIR 0 table inside 16 KiB BAR");
    check(tableEntryZeroInBar0(0x3f00,0x000f,0x4000),"table ending exactly at BAR end");
    check(!tableEntryZeroInBar0(0x3f10,0x000f,0x4000),"table overrunning BAR");
    check(!tableEntryZeroInBar0(0x2001,0x000f,0x4000),"table in another BAR");
    check(!tableEntryZeroInBar0(0x5000,0x0000,0x4000),"table beyond BAR");
    check(tableEntryZeroControl(0x2000)==0x200c && tableEntryZeroControl(0)==12,"entry zero vector control offset");
    check(vectorMasked(1) && vectorMasked(0xffffffff) && !vectorMasked(0) && !vectorMasked(0xfffffffe),"vector control mask bit");
}
static void stages() {
    const InterruptMode modes[]={InterruptMode::Ready,InterruptMode::CapabilityMissing,InterruptMode::ConfigureRefused,
        InterruptMode::NoMSIXSource,InterruptMode::VectorOutsideTable,InterruptMode::TableOutsideBAR};
    for (size_t i=0;i<sizeof(modes)/sizeof(modes[0]);++i) {
        check(interruptStage(modes[i]) && std::strncmp(interruptStage(modes[i]),"msix-",5)==0,"stage names are MSI-X diagnostics");
        for (size_t j=0;j<i;++j) check(std::strcmp(interruptStage(modes[i]),interruptStage(modes[j]))!=0,"distinct stage names");
    }
    check(std::strcmp(interruptStage(InterruptMode::CapabilityMissing),"msix-capability-missing")==0,"historic stage name kept");
}
int main() {
    interruptTypes(); controls(); vectors(); table(); stages();
    std::printf("PASS InterruptModeTests checks=%u\n",checks);
    return 0;
}
