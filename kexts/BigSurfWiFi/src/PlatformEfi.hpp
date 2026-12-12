// SPDX-License-Identifier: BSD-3-Clause
// PlatformFirmware uses this adapter after checking the running kernel ABI.
#pragma once
#include "BiosPower.hpp"
#include "BiosSar.hpp"
#ifdef KERNEL
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <pexpert/i386/efi.h>
#if !defined(__x86_64__)
#error The EFI runtime ABI below is verified only for x86_64 25G241
#endif
// Exact 25G241 exported method, invoked with an explicit this pointer. No
// invented class layout/vtable and no raw EFI table call. The implementation
// converts its uint32 size/status to/from EFI64 and serializes firmware calls.
extern "C" EFI_STATUS bigsurfEfiGetVariable(const IOService *,const EFI_CHAR16 *,
    const EFI_GUID *,EFI_UINT32 *,EFI_UINT32 *,void *)
    __asm__("__ZNK15AppleEFIRuntime11getVariableEPKsPK8EFI_GUIDPjS5_Pv");
#endif

namespace bigsurf {
struct EfiReader {
    IOService *runtime;
    const EFI_CHAR16 *name;
    uint32_t get(uint32_t &length,uint8_t *bytes) {
        static const EFI_GUID guid={0x92daaf2f,0xc02b,0x455b,{0xb2,0xec,0xf5,0xa3,0x59,0x4f,0x4a,0xea}};
        return bigsurfEfiGetVariable(runtime,name,&guid,nullptr,&length,bytes);
    }
    uint8_t *allocate(uint32_t length){return static_cast<uint8_t *>(IOMalloc(length));}
    void free(uint8_t *bytes,uint32_t length){IOFree(bytes,length);}
};
static_assert(sizeof(EFI_GUID)==16 && sizeof(EFI_CHAR16)==2 && sizeof(EFI_STATUS)==4,"EFI wrapper ABI widths");

struct EfiTables {
    // The decoder borrows the EFI allocation only until readBiosVariable returns.
    static bool readTable(const EFI_CHAR16 *name, unsigned minimum, void *table,
                          bool (*decode)(void *, bigsurf::Bytes)) {
        auto *matching = IOService::serviceMatching("AppleEFIRuntime");
        if (!matching) return false;
        auto *runtime = IOService::copyMatchingService(matching);
        matching->release();
        if (!runtime) return false;
        EfiReader reader{runtime, name};
        const bool valid = bigsurf::readBiosVariable(reader, minimum, [&](bigsurf::Bytes bytes) {
            return decode(table, bytes);
        });
        runtime->release();
        return valid;
    }

    static bool readSgom(bigsurf::BiosSar &sar) {
        static const char16_t name[] = u"UefiCnvWlanSarGeoOffsetMapping";
        return readTable(reinterpret_cast<const EFI_CHAR16 *>(name), 1 + sar.SgomMapBytes, &sar,
                         [](void *context, bigsurf::Bytes bytes) {
                             return static_cast<bigsurf::BiosSar *>(context)->parseSgom(bytes);
                         });
    }
};
}
