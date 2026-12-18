#pragma once
#include <IOKit/IOLib.h>
using IODisplayModeID=int32_t; using IOIndex=int32_t;
struct IODisplayModeInformation { uint32_t nominalWidth, nominalHeight; uint32_t refreshRate; };
using IOOptionBits=uint32_t;
enum : IOOptionBits { kIODetailedTimingValid=0x80000000, kIOScalingInfoValid=0x40000000 };   // IOGraphicsTypes.h
// The fields of IOGraphics' structures that the AGDC reply reads, under their names.
struct IODetailedTimingInformationV2 { uint32_t scalerFlags, horizontalScaled, verticalScaled, horizontalActive, verticalActive; };
struct IOTimingInformation { IOOptionBits flags; struct { IODetailedTimingInformationV2 v2; } detailedInfo; };
class IOFramebuffer:public IOService {public:
 uint32_t width=0,height=0;IOReturn modeResult=kIOReturnSuccess;
 // The current mode's detailed timing as a framebuffer answers it; a framebuffer without one refuses the call.
 IOReturn timingResult=kIOReturnUnsupported;IOTimingInformation timing{};
 virtual IOReturn getCurrentDisplayMode(IODisplayModeID *m,IOIndex *d){*m=1;*d=0;return modeResult;}
 virtual IOReturn getInformationForDisplayMode(IODisplayModeID,IODisplayModeInformation *i){i->nominalWidth=width;i->nominalHeight=height;i->refreshRate=0;return kIOReturnSuccess;}
 virtual IOReturn getTimingInfoForDisplayMode(IODisplayModeID,IOTimingInformation *i){if(timingResult==kIOReturnSuccess)*i=timing;return timingResult;}
};
