// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "BiosPower.hpp"
#include "BiosAntenna.hpp"
class IOPCIDevice;
class IOService;
namespace bigsurf {
inline bool firmwareAbiTarget(int major,int minor,int revision,const char *text,size_t bound) {
    if(major!=25 || minor!=6 || revision!=0 || !text)return false;
    constexpr char tag[]="root:xnu-12377.161.15.700.19~2/RELEASE_X86_64";
    for(size_t i=0;i<bound && text[i];++i) {
        size_t j=0;while(j<sizeof(tag)-1 && i+j<bound && text[i+j]==tag[j])++j;
        if(j==sizeof(tag)-1 && i+j<bound && (!text[i+j] || text[i+j]=='\n'))return true;
    }
    return false;
}
// Read only, at attach before firmware starts. Private EFI ABI is target-bound.
bool loadBiosConfiguration(IOPCIDevice *,IOService *,BiosPower &,BiosSar &,BiosPpag &,bool &approved);
// On the controller gate after ABI-checked attach. WTAS is evaluated afresh
// on each TAS-capable firmware start, after SAR and before MCC initialization.
void loadBiosTas(IOService *owner, uint8_t lockStatus, BiosTas &tas);
// Evaluates CNVW._DSM (product-reset PLDR mode) and CNVW._PRR -> WRST._RST on
// the 25G241 AppleACPIPlatform namespace (iwl_trans_pcie_set_product_reset
// and iwl_trans_pcie_call_reset, pcie/gen1_2/trans.c:2028-2167). Called on the
// Wi-Fi client command gate with both CNVi functions' bus mastering disabled.
bool performAcpiProductReset(IOPCIDevice *,IOService *);
}
