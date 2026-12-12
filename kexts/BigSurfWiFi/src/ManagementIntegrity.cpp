// SPDX-License-Identifier: BSD-3-Clause
#include "ManagementIntegrity.hpp"
#include <sys/types.h>
#include <crypto/aes.h>
#include <crypto/cmac.h>
namespace bigsurf {
bool managementCmac(const uint8_t key[16],const Bytes *parts,size_t count,uint8_t digest[16]) {
    if(!key || !digest || (count && !parts) || count>16)return false;
    for(size_t i=0;i<count;++i)if((parts[i].size && !parts[i].data) || parts[i].size>UINT32_MAX)return false;
    AES_CMAC_CTX context={};AES_CMAC_Init(&context);AES_CMAC_SetKey(&context,key);
    for(size_t i=0;i<count;++i)if(parts[i].size)AES_CMAC_Update(&context,parts[i].data,static_cast<unsigned>(parts[i].size));
    AES_CMAC_Final(digest,&context);
    volatile uint8_t *p=reinterpret_cast<volatile uint8_t *>(&context);for(size_t i=0;i<sizeof(context);++i)p[i]=0;
    return true;
}
}
