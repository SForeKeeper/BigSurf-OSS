#ifndef BIGSURF_SAM_POWER_SOURCE_HPP
#define BIGSURF_SAM_POWER_SOURCE_HPP
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include "PowerCore.hpp"
class SAMPowerSource final : public IOPMPowerSource {
    OSDeclareDefaultStructors(SAMPowerSource)
public:
    void publish(const BigSurfSAM::Sample &sample);
};
#endif
