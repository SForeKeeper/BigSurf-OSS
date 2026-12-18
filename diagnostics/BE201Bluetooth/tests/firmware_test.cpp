// SPDX-License-Identifier: GPL-2.0-or-later
#include "FirmwareCore.hpp"
#include <cassert>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>
using namespace be201bt;
static std::vector<uint8_t> load(const char *path) {
    std::ifstream file(path,std::ios::binary); assert(file.good());
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file),{});
}
static size_t segments(const std::vector<uint8_t> &data) {
    size_t count=0;
    for (size_t offset=964;offset<data.size();) {
        const size_t size=payloadFragment(data.data()+offset,data.size()-offset);
        assert(size && !(size&3));
        count+=(size+251)/252; offset+=size;
    }
    return count;
}
int main(int argc,char **argv) {
    uint32_t address=0;
    assert(!sfi(nullptr,0,address)); assert(!ddc(nullptr,0));
    std::vector<uint8_t> image(976,0);
    image[0]=6; image[10]=1; image[644]=6; image[654]=2;
    image[964]=0x0e; image[965]=0xfc; image[966]=9;
    image[967]=0x78; image[968]=0x56; image[969]=0x34; image[970]=0x12;
    assert(sfi(image.data(),image.size(),address)); assert(address==0x12345678);
    assert(segments(image)==1);
    for (size_t n=0;n<image.size();++n) assert(!sfi(image.data(),n,address));
    image[966]=255; assert(!sfi(image.data(),image.size(),address)); image[966]=9;
    image[10]=0; assert(!sfi(image.data(),image.size(),address));
    const uint8_t commands[]={0,0,0,0,0,2,0,0}; // lengths 3+5 -> one group
    assert(payloadFragment(commands,sizeof(commands))==8);
    for (size_t n=0;n<sizeof(commands);++n) assert(!payloadFragment(commands,n));
    const uint8_t configuration[]={3,1,0,42};
    assert(ddc(configuration,sizeof(configuration)));
    for (size_t n=0;n<sizeof(configuration);++n) assert(!ddc(configuration,n));
    const uint8_t invalidDDC[]={255,0,0}; assert(!ddc(invalidDDC,sizeof(invalidDDC)));
    const uint8_t event[]={0x0e,31,1,5,0xfc,0,
        0x10,4,0,9,0,1, 0x11,4,0x10,9,0,2,
        0x12,4,0,0x37,0x1e,0, 0x1c,1,1, 0x2e,1,0, 0x2f,1,1};
    Version version;
    assert(parseVersion(event,sizeof(event),version));
    assert(version.image==1 && version.engine==1 && version.limited==0);
    assert(packedTop(version.cnviTop)==0x0190);
    assert(packedTop(version.cnvrTop)==0x0291);
    for (size_t n=0;n<sizeof(event);++n) assert(!parseVersion(event,n,version));
    if (argc==4) {
        auto iml=load(argv[1]), operational=load(argv[2]), config=load(argv[3]);
        assert(iml.size()==57344 && operational.size()==865716 && config.size()==4);
        assert(sfi(iml.data(),iml.size(),address)); assert(address==0x30098800);
        assert(sfi(operational.data(),operational.size(),address)); assert(address==0x10000800);
        assert(ddc(config.data(),config.size()));
        assert(segments(iml)>0 && segments(operational)>0);
        // Every payload truncation in the final command is rejected.
        for (size_t n=operational.size()-14;n<operational.size();++n)
            assert(!sfi(operational.data(),n,address));
    } else assert(argc==1);
}
