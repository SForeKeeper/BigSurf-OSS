// SPDX-License-Identifier: BSD-3-Clause
// The gated Wi-Fi attach and restart paths obtain BIOS tables from the PCI ACPI
// companion and the serialized AppleEFIRuntime reader on the audited kernel.
#include "PlatformFirmware.hpp"
#include "AcpiResetResource.hpp"
#include "../../CNViTopReset.hpp"
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOLib.h>
#include <libkern/version.h>
#include "PlatformEfi.hpp"

namespace {
// The caller owns the companion across ACPI evaluation, including a detach
// from the registry plane between lookup and use.
IOACPIPlatformDevice *copyAcpiCompanion(IOPCIDevice *pci) {
    if(!pci)return nullptr;
    if(auto *pathObject=pci->copyProperty("acpi-path")) {
        auto *path=OSDynamicCast(OSString,pathObject);
        auto *entry=path?IORegistryEntry::fromPath(path->getCStringNoCopy()):nullptr;
        pathObject->release();
        if(auto *device=OSDynamicCast(IOACPIPlatformDevice,entry))return device;
        if(entry)entry->release();
    }
    if(const auto *plane=IORegistryEntry::getPlane("IOACPIPlane")) {
        auto *entry=pci->copyParentEntry(plane);
        if(auto *device=OSDynamicCast(IOACPIPlatformDevice,entry))return device;
        if(entry)entry->release();
    }
    return nullptr;
}

struct AcpiAccess {
    using Node=OSObject *;
    static unsigned count(Node node){auto *array=OSDynamicCast(OSArray,node);return array?array->getCount():0;}
    static Node at(Node node,unsigned index){auto *array=OSDynamicCast(OSArray,node);return array?array->getObject(index):nullptr;}
    static bool integer(Node node,uint64_t &value) {
        auto *number=OSDynamicCast(OSNumber,node);if(!number)return false;
        value=number->unsigned64BitValue();return true;
    }
};
struct PowerProvider : bigsurf::EfiTables {
    explicit PowerProvider(IOACPIPlatformDevice *companion) : device(companion) {}
    IOACPIPlatformDevice *device;
    bool acpi(const char *method,uint64_t &value) {
        if(!device)return false;
        OSObject *result=nullptr;
        const auto status=device->evaluateObject(method,&result);
        const bool valid=status==kIOReturnSuccess && bigsurf::biosWifiScalar<AcpiAccess>(result,value);
        if(result)result->release();return valid;
    }
    bool uefi(uint64_t &value) {
        auto *matching=IOService::serviceMatching("AppleEFIRuntime");if(!matching)return false;
        auto *runtime=IOService::copyMatchingService(matching);matching->release();
        if(!runtime)return false;
        // SPLC v0 needs five bytes. Bound untrusted firmware allocation, while
        // allowing trailing table extensions as the Linux reader does.
        static const EFI_CHAR16 name[]={'U','e','f','i','C','n','v','W','l','a','n','S','P','L','C',0};
        bigsurf::EfiReader reader{runtime,name};const bool valid=bigsurf::readBiosSplc(reader,value);
        runtime->release();return valid;
    }
    template<class Table> bool acpi(Table &table) {
        if (!device) return false;
        OSObject *result = nullptr;
        const auto status = device->evaluateObject(table.method(), &result);
        const bool valid = status == kIOReturnSuccess && table.template acpi<AcpiAccess>(result);
        if (result) result->release();
        return valid;
    }

    template<class Table> bool uefi(Table &table) {
        EFI_CHAR16 name[] = {'U','e','f','i','C','n','v','W','l','a','n',0,0,0,0,0};
        for (unsigned i = 0; i < 4; ++i) name[11 + i] = table.method()[i];
        return readTable(name, table.minimumBytes(), &table, [](void *context, bigsurf::Bytes bytes) {
            return static_cast<Table *>(context)->uefi(bytes);
        });
    }

    struct SarInput {
        bigsurf::SarTable kind;
        bigsurf::BiosSar &sar;
        const char *method() const {
            return kind == bigsurf::SarTable::Wrds ? "WRDS" : kind == bigsurf::SarTable::Ewrd ? "EWRD" : "WGDS";
        }
        unsigned minimumBytes() const {
            return kind == bigsurf::SarTable::Wrds ? 49 : kind == bigsurf::SarTable::Ewrd ? 141 : 74;
        }
        template<class Access> bool acpi(typename Access::Node root) { return sar.acpi<Access>(kind, root); }
        bool uefi(bigsurf::Bytes bytes) { return sar.uefi(kind, bytes); }
    };
    bool acpi(bigsurf::SarTable kind, bigsurf::BiosSar &sar) {
        SarInput table{kind, sar};
        return acpi(table);
    }
    bool uefi(bigsurf::SarTable kind, bigsurf::BiosSar &sar) {
        SarInput table{kind, sar};
        return uefi(table);
    }
};
}
bool bigsurf::loadBiosConfiguration(IOPCIDevice *pci,IOService *owner,BiosPower &power,BiosSar &sar,
                                   BiosPpag &ppag,bool &approved) {
    // Private EFI entry point and the compiled ACPI virtual call are audited
    // against this exact kernel/KDK. Never silently use them on another OS.
    if(!firmwareAbiTarget(version_major,version_minor,version_revision,version,256)) {
        owner->setProperty("BiosPowerReadStatus","unsupported-kernel");return false;
    }
    PowerProvider provider{copyAcpiCompanion(pci)};
    owner->setProperty("BiosPowerAcpiCompanion",provider.device!=nullptr);
    power.load(provider);
    loadAntennaTable(provider, power.lockStatus, ppag);
    sar.load(provider,power.lockStatus);
    if (provider.device) provider.device->release();

    // OpenCore supplies a Mac SMBIOS. The Surface's built-in Microsoft
    // aggregator identifies the same approved OEM as the Linux DMI lists.
    auto *aggregator = IORegistryEntry::fromPath("IOACPIPlane:/_SB/SSH");
    auto *hid = aggregator ? OSDynamicCast(OSData, aggregator->getProperty("name")) : nullptr;
    approved = hid && (hid->getLength() == 8 || hid->getLength() == 9) &&
               !memcmp(hid->getBytesNoCopy(), "MSHW0084", hid->getLength());
    if (aggregator) aggregator->release();
    owner->setProperty("AntennaVendorApproved", approved);
    owner->setProperty("PpagSource", static_cast<unsigned>(ppag.source), 32);
    owner->setProperty("PpagRevision", ppag.revision, 32);
    owner->setProperty("PpagFlags", ppag.flags, 32);
    owner->setProperty("PpagGains", ppag.gains, sizeof(ppag.gains));
    owner->setProperty("BiosPowerReadStatus",power.tableValid?"table-read":"rf-default");
    owner->setProperty("BiosPowerSource",power.source==BiosPower::Source::Uefi?"UEFI":power.source==BiosPower::Source::Acpi?"ACPI":"RF-default");
    owner->setProperty("BiosPowerLockValid",power.lockValid);
    owner->setProperty("BiosPowerLockStatus",power.lockStatus,32);
    owner->setProperty("BiosPowerRawMilliwatts",power.rawMw,64);
    owner->setProperty("PowerBudgetMilliwatts",power.maximumMw,32);
    owner->setProperty("SarBaseSource",static_cast<unsigned>(sar.wrdsSource),32);
    owner->setProperty("SarExtendedSource",static_cast<unsigned>(sar.ewrdSource),32);
    owner->setProperty("SarGeographicSource",static_cast<unsigned>(sar.geographic.source),32);
    owner->setProperty("SarBaseRevision",sar.wrdsRevision,32);
    owner->setProperty("SarExtendedRevision",sar.ewrdRevision,32);
    owner->setProperty("SarGeographicRevision",sar.geographic.revision,32);
    owner->setProperty("SarBaseEnabled",sar.profiles[0].enabled);
    owner->setProperty("SarExtendedProfileCount",sar.extendedCount,32);
    owner->setProperty("SarGeographicProfileCount",sar.geographic.count,32);
    owner->setProperty("SarGeoOffsetMappingEnabled",sar.sgomEnabled);
    owner->setProperty("SarOrphanGeographicTable",sar.wrdsSource==BiosSource::None && sar.geographic.source!=BiosSource::None);
    return true;
}

void bigsurf::loadBiosTas(IOService *owner, uint8_t lockStatus, BiosTas &tas) {
    PowerProvider provider{copyAcpiCompanion(OSDynamicCast(IOPCIDevice, owner->getProvider()))};
    loadAntennaTable(provider, lockStatus, tas);
    if (provider.device) provider.device->release();
    owner->setProperty("TasSource", static_cast<unsigned>(tas.source), 32);
    owner->setProperty("TasRevision", tas.revision, 32);
    owner->setProperty("TasSelection", tas.selection, 32);
    owner->setProperty("TasBlockListCount", tas.count, 32);
    owner->setProperty("TasBlockList", tas.countries, sizeof(tas.countries));
}

namespace {
uint64_t parseDsmMask(OSObject *object) {
    if(auto *number=OSDynamicCast(OSNumber,object))return number->unsigned64BitValue();
    if(auto *data=OSDynamicCast(OSData,object)) {
        const auto *bytes=static_cast<const uint8_t *>(data->getBytesNoCopy());
        const size_t n=data->getLength()<8?data->getLength():8;
        uint64_t mask=0;
        for(size_t i=0;bytes && i<n;++i)mask|=uint64_t(bytes[i])<<(i*8);
        return mask;
    }
    return 0;
}

struct AcpiProductResetAccess {
    IOACPIPlatformDevice *cnvw;
    IOService *owner;
    bool queryProductResetDsm(uint64_t &mask) {
        mask=0;
        auto *uuid=OSData::withBytes(bigsurf::cnvi::ProductResetDsmGuid,sizeof(bigsurf::cnvi::ProductResetDsmGuid));
        auto *rev=OSNumber::withNumber(uint64_t(bigsurf::cnvi::ProductResetDsmRevision),32);
        auto *func=OSNumber::withNumber(0ULL,32);
        auto *empty=OSArray::withCapacity(1);
        OSObject *result=nullptr;
        IOReturn status=kIOReturnNoMemory;
        if(uuid && rev && func && empty) {
            OSObject *args[4]={uuid,rev,func,empty};
            status=cnvw->evaluateObject("_DSM",&result,args,4);
            if(status==kIOReturnSuccess)mask=parseDsmMask(result);
        }
        if(result)result->release();
        if(empty)empty->release();
        if(func)func->release();
        if(rev)rev->release();
        if(uuid)uuid->release();
        if(owner)owner->setProperty("TopResetAcpiDsmMask",mask,64);
        return status==kIOReturnSuccess;
    }
    bool setProductResetDsm(const uint8_t *payload,size_t length) {
        auto *uuid=OSData::withBytes(bigsurf::cnvi::ProductResetDsmGuid,sizeof(bigsurf::cnvi::ProductResetDsmGuid));
        auto *rev=OSNumber::withNumber(uint64_t(bigsurf::cnvi::ProductResetDsmRevision),32);
        auto *func=OSNumber::withNumber(uint64_t(bigsurf::cnvi::ProductResetDsmFunction),32);
        auto *arg=OSData::withBytes(payload,static_cast<unsigned>(length));
        OSObject *result=nullptr;
        IOReturn status=kIOReturnNoMemory;
        if(uuid && rev && func && arg) {
            OSObject *args[4]={uuid,rev,func,arg};
            status=cnvw->evaluateObject("_DSM",&result,args,4);
        }
        if(result)result->release();
        if(arg)arg->release();
        if(func)func->release();
        if(rev)rev->release();
        if(uuid)uuid->release();
        return status==kIOReturnSuccess;
    }
    bool evaluatePrrReset() {
        void *scope=AcpiDeviceToHandle(cnvw);
        if(!scope)return false;
        bigsurf::acpi::ResetEvaluation evaluation;
        const bool ok=evaluation.run(scope,[] {
            uint64_t uptime=0,ns=0;
            clock_get_uptime(&uptime);absolutetime_to_nanoseconds(uptime,&ns);
            return ns/1000000;
        });
        if(owner) {
            owner->setProperty("TopResetAcpiPrrStatus",evaluation.prrStatus,32);
            if(evaluation.hasFirmwareStatus)
                owner->setProperty("TopResetAcpiFirmwareStatus",evaluation.firmwareStatus,64);
            if(evaluation.attempted) {
                owner->setProperty("TopResetAcpiRstDurationMs",evaluation.durationMs,64);
                owner->setProperty("TopResetAcpiRstPath",evaluation.path);
                owner->setProperty("TopResetAcpiRstStatus",evaluation.rstStatus,32);
            }
        }
        return ok;
    }
};
}

bool bigsurf::performAcpiProductReset(IOPCIDevice *pci,IOService *owner) {
    if(owner) {
        owner->removeProperty("TopResetAcpiFirmwareStatus");
        owner->removeProperty("TopResetAcpiPrrStatus");
        owner->removeProperty("TopResetAcpiRstDurationMs");
        owner->removeProperty("TopResetAcpiRstPath");
        owner->removeProperty("TopResetAcpiRstStatus");
    }
    if(!firmwareAbiTarget(version_major,version_minor,version_revision,version,256)) {
        if(owner)owner->setProperty("TopResetAcpiStatus","unsupported-kernel");
        return false;
    }
    IOACPIPlatformDevice *cnvw=copyAcpiCompanion(pci);
    if(!cnvw) {
        if(owner)owner->setProperty("TopResetAcpiStatus","missing-acpi-companion");
        return false;
    }
    AcpiProductResetAccess access{cnvw,owner};
    const bool ok=bigsurf::cnvi::evaluateAcpiProductReset(access);
    cnvw->release();
    if(owner)owner->setProperty("TopResetAcpiStatus",ok?"complete":"failed");
    return ok;
}
