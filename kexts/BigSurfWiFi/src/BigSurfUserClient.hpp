// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "BigSurfWiFi.hpp"
#include <IOKit/IOUserClient.h>
#include <ClientKit/Common.h>
class BigSurfUserClient : public IOUserClient {
    OSDeclareDefaultStructors(BigSurfUserClient)
    BigSurfWiFi *driver=nullptr;task_t owningTask=nullptr;
    bool serviceClient=false;
    // The controller's command gate serializes these synchronous broker calls.
    // Their inline frames and information elements share one buffer per client.
    union {
        BSMlAuth auth;
        BSMlAssociate associate;
        BSMlAssociationInfo info;
        BSMlKey key;
        BSSupplicantManagement management;
        BSSupplicantEapol eapol;
    } scratch;
    static IOReturn releaseService(OSObject *,void *,void *,void *,void *);
    IOReturn serviceControl(uint32_t,IOExternalMethodArguments *);
    ioctl_network_info results[128]={};unsigned resultCount=0,resultIndex=0;bool snapshot=false;
    struct Request {uint32_t selector;IOExternalMethodArguments *arguments;BigSurfUserClient *client;};
    static IOReturn action(OSObject *,void *,void *,void *,void *);
    IOReturn control(uint32_t,IOExternalMethodArguments *);
    IOReturn connect(const ioctl_associate &);
    void captureScan();
public:
    bool initWithTask(task_t,void *,UInt32,OSDictionary *) override;
    bool start(IOService *) override;void stop(IOService *) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch * =nullptr,OSObject * =nullptr,void * =nullptr) override;
};
