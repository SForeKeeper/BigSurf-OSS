// SPDX-License-Identifier: BSD-3-Clause
// CNVi reset uses AppleACPIPlatform's native ACPI namespace on x86_64 25G241.
// Its IOACPIPlatformDevice wrapper accepts one NameSeg and its OSObject
// converter drops ACPI_TYPE_LOCAL_REFERENCE elements from package results.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

class IOACPIPlatformDevice;
extern void *AcpiDeviceToHandle(IOACPIPlatformDevice *);

namespace bigsurf { namespace acpi {
// ACPICA external ACPI_BUFFER and the package/reference views of ACPI_OBJECT.
// AcpiUtCopyIsimpleToEsimple in AppleACPIPlatform writes the referenced
// namespace handle at offset 8. ACPICA owns the storage until AcpiOsFree.
constexpr uint32_t IntegerType=1,PackageType=4,LocalReferenceType=0x14;
struct Buffer { size_t length; void *pointer; };
union Object {
    uint32_t type;
    struct { uint32_t type; uint64_t value; } integer;
    struct { uint32_t type,count; Object *elements; } package;
    struct { uint32_t type,actualType; void *handle; } reference;
    uint64_t storage[3];
};
static_assert(sizeof(Buffer)==16 && sizeof(Object)==24 && offsetof(Object,reference.handle)==8,
              "25G241 x86_64 ACPICA external object ABI");
extern "C" uint32_t AcpiEvaluateObject(void *,const char *,void *,Buffer *);
extern "C" uint32_t AcpiGetName(void *,uint32_t,Buffer *);
extern "C" void AcpiOsFree(void *);

struct ResetEvaluation {
    uint32_t prrStatus=0,rstStatus=0;
    bool attempted=false,hasFirmwareStatus=false;
    uint64_t firmwareStatus=0,durationMs=0;
    char path[128]="_RST";

    // iwl_trans_pcie_call_reset evaluates the single _PRR reference relative
    // to the PCI companion and calls _RST on that handle. The name lookup is
    // only for IORegistry and has no bearing on reset execution.
    template<class Clock> bool run(void *device,Clock milliseconds) {
        Buffer result{static_cast<size_t>(-1),nullptr}; // ACPI_ALLOCATE_BUFFER
        prrStatus=AcpiEvaluateObject(device,"_PRR",nullptr,&result);
        const auto *object=static_cast<const Object *>(result.pointer);
        void *resource=nullptr;
        if(prrStatus==0 && object && object->type==PackageType && object->package.count==1) {
            const Object *element=object->package.elements;
            if(element && element->type==LocalReferenceType)resource=element->reference.handle;
        }
        if(result.pointer)AcpiOsFree(result.pointer);
        if(!resource)return false;
        Buffer name{sizeof(path)-sizeof("._RST")+1,path};
        if(AcpiGetName(resource,2,&name)==0) // ACPI_FULL_PATHNAME_NO_TRAILING
            strlcat(path,"._RST",sizeof(path));
        else
            strlcpy(path,"_RST",sizeof(path));
        // Surface CNVW.WRST._RST leaves PRRS unchanged on Acquire(CNMT,
        // 1000 ms) timeout. AppleACPIPlatform AcpiOsWaitSemaphore (25G241)
        // implements that deadline with semaphore_timedwait. A repeated 2 is
        // conclusive only if the call returned before that timeout was possible.
        auto readStatus=[device](uint64_t &value) {
            Object status{};
            Buffer buffer{sizeof(status),&status};
            if(AcpiEvaluateObject(device,"PRRS",nullptr,&buffer)!=0 || status.type!=IntegerType)return false;
            value=status.integer.value;
            return true;
        };
        uint64_t previous=0;
        const bool known=readStatus(previous);
        attempted=true;
        const uint64_t start=milliseconds();
        rstStatus=AcpiEvaluateObject(resource,"_RST",nullptr,nullptr);
        durationMs=milliseconds()-start;
        if(rstStatus!=0)return false;
        hasFirmwareStatus=readStatus(firmwareStatus);
        return hasFirmwareStatus && firmwareStatus==2 && ((known && previous!=2) || durationMs<1000);
    }
};
} }
