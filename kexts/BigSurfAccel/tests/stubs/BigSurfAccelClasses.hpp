#pragma once
#include <IOKit/IOUserClient.h>
#include "../../src/DrmClientMembers.hpp"
#define BIGSURF_ACCEL_CLAIM_KEY "bigsurfxe-claimed"
extern OSObject *kOSBooleanTrue;
extern int delegated;
class IOGraphicsAccelerator2 : public IOService {
public: virtual IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) { ++delegated; return 77; }
};
class BigSurfAccel : public IOGraphicsAccelerator2 {
public: IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) override;
 bool fPresentationReady = false;
};
// #1050: the family's submitter as the client sees it. start publishes the two zero numbers
// (IOAccelSubmitter2::start, 25G241); the pure slots are the vendored header's.
class IOAccelSubmitter2 : public IOUserClient {
public:
 bool start(IOService *p) override {
  if (!IOUserClient::start(p)) return false;
  for (const char *key : {"lastSubmittedTime", "accumulatedGPUTime"}) { OSNumber *zero = OSNumber::withNumber(0, 64); setProperty(key, zero); zero->release(); }
  return true;
 }
 virtual void *getOwningTask() const = 0; virtual void *getGPUTask() const = 0; virtual void getOwningTaskPid() const = 0;
 virtual void affectedByHardwareReset(bool, unsigned int) = 0; virtual bool shouldHardwareCommandNooped() = 0;
};
class IOAccelBigSurfDRMClient : public IOAccelSubmitter2 {
public:
 void *getOwningTask() const override; void *getGPUTask() const override; void getOwningTaskPid() const override;
 void affectedByHardwareReset(bool, unsigned int) override; bool shouldHardwareCommandNooped() override;
 BIGSURF_MEMBERS_IOAccelBigSurfDRMClient
};
