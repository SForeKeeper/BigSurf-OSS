#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/TouchpadFeatures.hpp"
#include <cassert>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
// Read a synthetic 487-byte descriptor with unrelated vendor reports before the settings.
static std::vector<unsigned char> bleDescriptor() {
    std::string path(__FILE__);
    path = path.substr(0, path.rfind('/')) + "/synthetic-touchpad.txt";
    std::vector<unsigned char> out;
    FILE* f = std::fopen(path.c_str(), "r");
    assert(f);
    char line[512]; int half = -1;
    while (std::fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        for (char* p = line; *p; ++p) {
            int d = *p >= '0' && *p <= '9' ? *p - '0' : *p >= 'a' && *p <= 'f' ? *p - 'a' + 10 : -1;
            if (d < 0) continue;
            if (half < 0) { half = d; continue; }
            out.push_back(static_cast<unsigned char>(half << 4 | d)); half = -1;
        }
    }
    std::fclose(f);
    return out;
}
int main() {
    // Wired layout with only the four configuration reports.
    const unsigned char descriptor[] = {
        0x05, 0x0d, 0x09, 0x05, 0xa1, 0x01, 0x85, 0x84, 0x09, 0x52, 0x15, 0x00,
        0x25, 0x03, 0x95, 0x01, 0x75, 0x08, 0xb1, 0x02, 0x85, 0x85, 0x09, 0x57,
        0x09, 0x58, 0x95, 0x02, 0x75, 0x01, 0x25, 0x01, 0xb1, 0x02, 0x75, 0x06,
        0x95, 0x01, 0xb1, 0x03, 0x05, 0x0e, 0x85, 0x87, 0x09, 0x23, 0x75, 0x08,
        0x25, 0x64, 0xb1, 0x02, 0x05, 0x0d, 0x85, 0x88, 0x09, 0xb0, 0x75, 0x02,
        0x15, 0x01, 0x25, 0x03, 0xb1, 0x02, 0x75, 0x06, 0xb1, 0x03, 0xc0,
    };
    using F = TypeCover::TouchpadFeatures;
    TypeCover::TouchpadFeatures f;
    assert(!f.parse(nullptr,sizeof(descriptor)));
    assert(f.parse(descriptor,sizeof(descriptor)));
    assert(f.mode.id==0x84 && f.mode.width==8 && f.bytes(0x84)==2);
    assert(f.surface.id==0x85 && f.surface.bit==0 && f.buttons.bit==1 && f.bytes(0x85)==2);
    unsigned char report[]={0x85,0xa0};
    assert(f.put(report,2,f.surface,1)); assert(f.put(report,2,f.buttons,1));
    assert(report[1]==0xa3); assert(f.matches(report,2,f.surface,1));
    assert(!f.put(report,2,f.buttons,2)); assert(!f.put(report,1,f.buttons,1));
    assert(!f.matches(report,0,f.buttons,1));
    report[0]=0x84; assert(!f.put(report,2,f.buttons,1));
    // Truncated final configuration collection must fail, not silently enable.
    const unsigned char truncated[]={0x05,0x0d,0x85,0x84,0x09,0x52,0x75,8,0x95,1,0xb1};
    assert(!f.parse(truncated,sizeof(truncated)));
    const unsigned char modeOnly[]={0x05,0x0d,0x85,7,0x09,0x52,0x75,8,0x95,1,0xb1,2};
    assert(f.parse(modeOnly,sizeof(modeOnly))); assert(!f.surface.present && !f.buttons.present);
    unsigned char mode[]={7,0}; assert(f.put(mode,2,f.mode,3)); assert(f.matches(mode,2,f.mode,3));
    assert(!f.put(nullptr,2,f.mode,3));
    auto invalid=f.mode;invalid.width=33;assert(!f.matches(mode,2,invalid,0));
    invalid=f.mode;invalid.width=0;assert(!f.matches(mode,2,invalid,0));
    invalid=f.mode;invalid.bit=~0u;assert(!f.put(mode,2,invalid,0));assert(!f.matches(mode,2,invalid,0));
    assert(!f.intensity.present && !f.threshold.present);

    // #372: the Flex's Haptics Intensity (0x87, 0..100) and Button Press
    // Threshold (0x88, 1..3 over 110..190 g) are found and range-checked.
    assert(f.parse(descriptor,sizeof(descriptor)));
    assert(f.intensity.present && f.intensity.id==0x87 && f.intensity.bit==0 && f.intensity.width==8);
    assert(f.intensity.min==0 && f.intensity.max==100 && f.bytes(0x87)==2);
    assert(f.threshold.present && f.threshold.id==0x88 && f.threshold.bit==0 && f.threshold.width==2);
    assert(f.threshold.min==1 && f.threshold.max==3 && f.bytes(0x88)==2);
    assert(F::inRange(f.intensity,0) && F::inRange(f.intensity,100) && !F::inRange(f.intensity,101));
    assert(!F::inRange(f.threshold,0) && F::inRange(f.threshold,1) && F::inRange(f.threshold,3) && !F::inRange(f.threshold,4));
    unsigned char level[]={0x88,0xfc}; assert(f.put(level,2,f.threshold,2)); assert(level[1]==0xfe);
    unsigned char strength[]={0x87,0}; assert(f.put(strength,2,f.intensity,100)); assert(strength[1]==100);
    // A duplicated setting is left absent and the pad still configures.
    const unsigned char twice[]={0x05,0x0d,0x85,7,0x09,0x52,0x75,8,0x95,1,0xb1,2,
        0x05,0x0e,0x85,9,0x09,0x23,0x15,0,0x25,100,0xb1,2,0x85,10,0x09,0x23,0xb1,2};
    assert(f.parse(twice,sizeof(twice))); assert(f.mode.present && !f.intensity.present);
    // A negative minimum is not a setting range the driver writes.
    const unsigned char negative[]={0x05,0x0d,0x85,7,0x09,0x52,0x75,8,0x95,1,0xb1,2,
        0x85,8,0x09,0xb0,0x15,0xff,0x25,3,0xb1,2};
    assert(f.parse(negative,sizeof(negative))); assert(!f.threshold.present);
    // A constant (padding) field carrying the usage is not a setting.
    const unsigned char constant[]={0x05,0x0d,0x85,7,0x09,0x52,0x75,8,0x95,1,0xb1,2,
        0x05,0x0e,0x85,9,0x09,0x23,0x15,0,0x25,100,0xb1,3};
    assert(f.parse(constant,sizeof(constant))); assert(!f.intensity.present);

    const std::vector<unsigned char> ble = bleDescriptor();
    assert(ble.size() == 487 && f.parse(ble.data(), ble.size()));
    assert(f.mode.id==0x84 && f.surface.id==0x85 && f.buttons.id==0x85);
    assert(f.intensity.id==0x87 && f.intensity.max==100 && f.threshold.id==0x88 && f.threshold.min==1 && f.threshold.max==3);
}
