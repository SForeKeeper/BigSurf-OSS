#pragma once
static inline unsigned long long mach_absolute_time(){return 0;}
static inline void absolutetime_to_nanoseconds(unsigned long long t,unsigned long long *ns){*ns=t;}
#include <cstring>
// bigsurf-flip as the test sets it, bigsurf-present-trace-after=0 when testTraceWindow, bigsurf-present-trace-for when testTraceForArg; every other boot-arg is absent.
inline unsigned testFlipArg=0;
inline bool testTraceWindow=false;
inline unsigned testTraceForArg=0;  // #343: bigsurf-present-trace-for, absent when 0
inline unsigned testDepth10Arg=0;   // #128: bigsurf-depth10-test
inline unsigned testGammaArg=0;     // #604: bigsurf-gamma
inline unsigned testVrrArg=0;       // #841: bigsurf-vrr
static inline bool PE_parse_boot_argn(const char *name,void *value,int size){
 if(testDepth10Arg&&!std::strcmp(name,"bigsurf-depth10-test")&&size==sizeof(unsigned)){std::memcpy(value,&testDepth10Arg,sizeof testDepth10Arg);return true;}
 if(testVrrArg&&!std::strcmp(name,"bigsurf-vrr")&&size==sizeof(unsigned)){std::memcpy(value,&testVrrArg,sizeof testVrrArg);return true;}
 if(testGammaArg&&!std::strcmp(name,"bigsurf-gamma")&&size==sizeof(unsigned)){std::memcpy(value,&testGammaArg,sizeof testGammaArg);return true;}
 if(testTraceForArg&&!std::strcmp(name,"bigsurf-present-trace-for")&&size==sizeof(unsigned)){std::memcpy(value,&testTraceForArg,sizeof testTraceForArg);return true;}
 if(testTraceWindow&&!std::strcmp(name,"bigsurf-present-trace-after")&&size==sizeof(unsigned)){unsigned zero=0;std::memcpy(value,&zero,sizeof zero);return true;}
 if(!testFlipArg||std::strcmp(name,"bigsurf-flip")||size!=sizeof testFlipArg) return false;std::memcpy(value,&testFlipArg,sizeof testFlipArg);return true;}
