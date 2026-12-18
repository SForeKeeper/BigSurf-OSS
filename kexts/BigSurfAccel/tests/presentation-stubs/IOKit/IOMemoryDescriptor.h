#pragma once
#include <IOKit/IOLib.h>
class IOMemoryMap: public OSObject { public: uintptr_t address=0; uint64_t length=0; uintptr_t getVirtualAddress(){return address;} uint64_t getLength(){return length;} };
class IOMemoryDescriptor: public OSObject { public: IOMemoryMap *mapping=nullptr; uint64_t length=0; int prep=0, prepares=0, completes=0; IOReturn prepare(){++prepares;recordEvent("prepare");return prep;} void complete(){++completes;recordEvent("complete");} IOMemoryMap *map(int){recordEvent("map");if(mapping) mapping->retain();return mapping;} uint64_t getLength(){return length;} };
