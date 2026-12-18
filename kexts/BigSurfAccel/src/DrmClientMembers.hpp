// SPDX-License-Identifier: MIT
// IOAccelBigSurfDRMClient's members (src/DrmClient.cpp), spliced into the class by BIGSURF_MEMBERS
// (BigSurfAccelMembers.hpp). The host adapter test splices the same list into its class over a fake IOKit
// (tests/stubs/BigSurfAccelClasses.hpp), so the list lives apart from the other classes' members.
#pragma once

#include "DrmClientCore.hpp"

class BigSurfClientBusy;

#define BIGSURF_MEMBERS_IOAccelBigSurfDRMClient                                                   \
    bool initWithTask(task_t, void *, UInt32, OSDictionary *) override;                           \
    bool start(IOService *) override;                                                             \
    void stop(IOService *) override;                                                              \
    void free() override;                                                                         \
    IOReturn clientClose() override;                                                              \
    IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) override; \
    int openError() const { return openError_; }                                                  \
    IOService *nub() const { return nub_; }                                                       \
    void publishBusy();                                                                           \
private:                                                                                          \
    bsxe::DrmClientCore core_;                                                                    \
    int openError_;                                                                               \
    IOService *nub_;                                                                              \
    /* #1050: the open's GPU time behind the two registry properties; set once by start, null when  \
       it could not be allocated, released by free */                                             \
    BigSurfClientBusy *busy_;
