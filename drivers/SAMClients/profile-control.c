// Build: clang profile-control.c -framework IOKit -framework CoreFoundation -o sam-profile
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: sam-profile status|1|2|3|4\n1 balanced, 2 low-power, 3 balanced-performance, 4 performance\n"); return 2; }
    io_service_t service=IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("SAMTelemetry"));
    if (!service) { fprintf(stderr,"SAMTelemetry unavailable\n"); return 1; }
    int result=0;
    if (strcmp(argv[1],"status")) {
        char *end; long value=strtol(argv[1], &end, 10);
        if (*end || value<1 || value>4 || geteuid()) { fprintf(stderr,"profile requires root and value 1..4\n"); IOObjectRelease(service); return 2; }
        int profile=(int)value; CFNumberRef number=CFNumberCreate(NULL,kCFNumberIntType,&profile);
        const void *key=CFSTR("PlatformProfile"), *object=number;
        CFDictionaryRef request=CFDictionaryCreate(NULL,&key,&object,1,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
        kern_return_t status=IORegistryEntrySetCFProperties(service,request);
        CFRelease(request); CFRelease(number);
        if (status) { fprintf(stderr,"request failed: 0x%x; inspect rollback status\n",status); result=1; }
    }
    CFMutableDictionaryRef properties=NULL;
    if (IORegistryEntryCreateCFProperties(service,&properties,kCFAllocatorDefault,0)==KERN_SUCCESS) { CFShow(properties); CFRelease(properties); }
    IOObjectRelease(service); return result;
}
