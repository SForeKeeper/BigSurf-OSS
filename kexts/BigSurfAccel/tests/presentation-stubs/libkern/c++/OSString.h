#pragma once
#include <IOKit/IOLib.h>
class OSString : public OSObject {
public:
 static OSString *withCString(const char *) {auto *s=new OSString;s->init();return s;}
};
