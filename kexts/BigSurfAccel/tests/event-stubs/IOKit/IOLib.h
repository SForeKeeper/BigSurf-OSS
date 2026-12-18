#pragma once
class OSObject {};
class IOService { public: OSObject *getProperty(const char *); };
extern OSObject *kOSBooleanTrue;
