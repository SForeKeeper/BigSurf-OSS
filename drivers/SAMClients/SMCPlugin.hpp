// -sam-smc: the SAM fan and thermal sensors as SMC keys through VirtualSMC.
// The interface SAMTelemetry.cpp calls; SMCPlugin.cpp keeps the VirtualSMC and Lilu headers out of
// the TypeCover translation units. Everything here runs on the telemetry work loop except the SMC
// reads (SMCKeys.hpp read) and the VirtualSMC first-publish notification.
#ifndef BIGSURF_SAM_SMC_PLUGIN_HPP
#define BIGSURF_SAM_SMC_PLUGIN_HPP
#include <stddef.h>
#include "TelemetryCore.hpp"
class IOService;
namespace BigSurfSAM { namespace smcplugin {
bool requested();                                   // boot-arg -sam-smc
void publish(const Sample &);                       // after each accepted poll
void unavailable();                                 // transport gone, epoch change, stop
// Once: builds the key table from the advertised sensor mask and submits it when VirtualSMC
// ("APP0001") publishes, at once if it already has. Without VirtualSMC nothing else happens.
void arm(IOService *owner, uint16_t availableSensors, bool fan);
bool armed();
void disarm();                                      // stop: drops the notification if nothing was submitted
void status(char *out, size_t size);
unsigned long long reads();
} }
#endif
