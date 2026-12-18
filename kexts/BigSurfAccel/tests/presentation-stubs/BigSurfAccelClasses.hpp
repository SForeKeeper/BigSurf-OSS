#pragma once
#include <IOKit/IOLib.h>
class IOAccelDisplayPipeTransaction2;
class IOAccelResource2;
struct IOAccelDisplayPipeVRRTimeStampInfo;
class IOAccelLegacyDisplayPipe: public IOService { public: alignas(8) uint8_t family[0x300]={}; int vrrReports=0; unsigned long long vrrLast[5]={}; void reportVRRStampInfo(IOAccelDisplayPipeVRRTimeStampInfo *i){++vrrReports; auto *w=reinterpret_cast<const unsigned long long *>(i); for(int k=0;k<5;++k) vrrLast[k]=w[k];} static IOAccelDisplayPipeTransaction2 *duringFree; int signals=0; void signalTransactionInterrupt(void *){++signals;} virtual IOReturn performTransaction(IOAccelDisplayPipeTransaction2 *)=0; void free() override {recordEvent("base-free"); if(duringFree) performTransaction(duringFree); delete this;} int fallbackCalls=0; bool fallbackResult=false; bool isTransactionComplete(IOAccelDisplayPipeTransaction2 *) {++fallbackCalls; return fallbackResult;} };
class BigSurfDisplayPipe: public IOAccelLegacyDisplayPipe { public: struct State; State *fState=nullptr; IOAccelDisplayPipeTransaction2 *fCompletedCopy=nullptr; bool bindFramebuffer(IOService *,IOService *,bool,unsigned slot=0); IOReturn performTransaction(IOAccelDisplayPipeTransaction2 *) override; bool isTransactionComplete(IOAccelDisplayPipeTransaction2 *); void copySwap(IOAccelResource2 *, IOAccelResource2 *); void free() override; };
