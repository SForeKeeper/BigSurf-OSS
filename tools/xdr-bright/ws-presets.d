/*
 * #595: WindowServer's own preset path, live. Run across one `xdr-presets --manager --reenumerate`.
 *
 *   sudo dtrace -q -x bufsize=32m -x strsize=512 -x switchrate=50hz -C -s ws-presets.d -p <WindowServer pid> \
 *        <getPresetList entry> <refusal 1> <refusal 2> <refusal 3>
 * $1..$4 are absolute addresses (hex without 0x) of ProDisplayLibrary 25G241 0x7ffd0e706160 (the function holding
 * getPresetList's refusals), 0x7ffd0e7061d0 ("getPresetList() called on device which does not support presets"),
 * 0x7ffd0e706244 ("display does not support retrieving the preset list") and 0x7ffd0e706274 ("Get Preset List
 * report not supported"), each plus the slide of ProDisplayLibrary's __TEXT (runtime start - 0x7ffd0e692000);
 * PRESET-notes.md section 10 computes them with vmmap.
 *
 * Symbols checked in the 25G241 images (build/be201-userspace-25G241/cache-extracted, nm): CoreDisplay local
 * __ZNK11CoreDisplay7Display14GetPresetCountEv (0x7ff8053b85f8), __ZNK11CoreDisplay7Display15GetPresetDeviceEv
 * (0x7ff8053b8634), exported _CoreDisplay_Display_GetPresetCount_Server; IOKit _IOHIDDeviceGetReport,
 * _IOHIDDeviceSetReport, _IOHIDDeviceGetReportWithCallback, _IOHIDDeviceSetReportWithCallback; libsystem_trace
 * __os_log_impl, __os_log_error_impl, __os_log_debug_impl, __os_log_fault_impl; SkyLight classes
 * SLDisplayPresetDevice and SLDisplayPresetDeviceManager with the methods named below.
 */

/* CoreDisplay: what WindowServer answers SLSDisplayGetPresetCount with, and the device it used. */
pid$target:CoreDisplay:CoreDisplay_Display_GetPresetCount_Server:entry { self->did = arg0; }
pid$target:CoreDisplay:CoreDisplay_Display_GetPresetCount_Server:return
{ printf("%Y cd GetPresetCount_Server(0x%x) = %d\n", walltimestamp, self->did, (int)arg1); }
pid$target:CoreDisplay:_ZNK11CoreDisplay7Display15GetPresetDeviceEv:return
{ printf("%Y cd Display::GetPresetDevice = 0x%p\n", walltimestamp, arg1); }

/* SkyLight: which manager answers the lookup, which manager receives arrivals, and the device's count. */
objc$target:SLDisplayPresetDeviceManager:-copyDeviceForContainer?:entry
{ printf("%Y sl copyDeviceForContainer self 0x%p bytes %016x %016x\n", walltimestamp, arg0, arg2, arg3); }
objc$target:SLDisplayPresetDeviceManager:-copyDeviceForContainer?:return
{ printf("%Y sl copyDeviceForContainer = 0x%p\n", walltimestamp, arg1); }
objc$target:SLDisplayPresetDeviceManager:-_serviceAdded?:entry
{ printf("%Y sl _serviceAdded self 0x%p service 0x%x\n", walltimestamp, arg0, arg2); }
objc$target:SLDisplayPresetDeviceManager:-_serviceRemoved?:entry
{ printf("%Y sl _serviceRemoved self 0x%p service 0x%x\n", walltimestamp, arg0, arg2); }
objc$target:SLDisplayPresetDeviceManager:-startWithBlock?onQueue?:entry
{ printf("%Y sl startWithBlock self 0x%p\n", walltimestamp, arg0); }
objc$target:SLDisplayPresetDevice:+presetDeviceWithService?:return
{ printf("%Y sl presetDeviceWithService = 0x%p\n", walltimestamp, arg1); }
objc$target:SLDisplayPresetDevice:-resetProController:entry { self->rpc = arg0; }
objc$target:SLDisplayPresetDevice:-resetProController:return
{ printf("%Y sl resetProController self 0x%p done\n", walltimestamp, self->rpc); }
objc$target:SLDisplayPresetDevice:-presetCount:entry { self->pc = arg0; }
objc$target:SLDisplayPresetDevice:-presetCount:return
{ printf("%Y sl presetCount self 0x%p = %d\n", walltimestamp, self->pc, (int)arg1); }
objc$target:SLDisplayPresetDevice:-activePresetIndex:return
{ printf("%Y sl activePresetIndex = %d\n", walltimestamp, (int)arg1); }

/* HID reports WindowServer sends (all devices; the device pointer tells the preset device apart). */
pid$target:IOKit:IOHIDDeviceGetReport:entry
{ self->gl = arg4; printf("%Y hid get dev 0x%p type %d id %d len %d\n", walltimestamp, arg0, arg1, arg2,
                       *(int64_t *)copyin(arg4, 8)); }
pid$target:IOKit:IOHIDDeviceGetReport:return
{ printf("%Y hid get rc 0x%x len %d\n", walltimestamp, arg1, *(int64_t *)copyin(self->gl, 8)); }
pid$target:IOKit:IOHIDDeviceSetReport:entry
{ printf("%Y hid set dev 0x%p type %d id %d len %d\n", walltimestamp, arg0, arg1, arg2, arg4); }
pid$target:IOKit:IOHIDDeviceSetReport:return { printf("%Y hid set rc 0x%x\n", walltimestamp, arg1); }
pid$target:IOKit:IOHIDDevice?etReportWithCallback:entry
{ printf("%Y hid %s dev 0x%p type %d id %d\n", walltimestamp, probefunc, arg0, arg1, arg2); }
pid$target:IOKit:IOHIDDevice?etReportWithCallback:return { printf("%Y hid %s rc 0x%x\n", walltimestamp, probefunc, arg1); }

/* getPresetList's refusals in ProDisplayLibrary (absolute, slide applied by the caller). */
pid$target::-:$1 { printf("%Y pdl getPresetList-function entered\n", walltimestamp); }
pid$target::-:$2 { printf("%Y pdl REFUSAL getPresetList() on a device without presets\n", walltimestamp); }
pid$target::-:$3 { printf("%Y pdl REFUSAL display does not support retrieving the preset list\n", walltimestamp); }
pid$target::-:$4 { printf("%Y pdl REFUSAL Get Preset List report not supported\n", walltimestamp); }

/* os_log: format string and up to four string arguments (C strings; %@ objects print as their descriptor only).
 * Buffer: summary, count, then per item descriptor (type << 4 | flags; type 2 = string, 4 = object), size, data.
 * Scratch from copyin() lives for one clause, so each clause copies the buffer again. */
#define OSLOG pid$target:libsystem_trace.dylib:_os_log_impl:entry, pid$target:libsystem_trace.dylib:_os_log_error_impl:entry, \
    pid$target:libsystem_trace.dylib:_os_log_debug_impl:entry, pid$target:libsystem_trace.dylib:_os_log_fault_impl:entry
#define ITEM(k) \
OSLOG /arg5 >= 2 && arg5 <= 512 && this->n > k && this->o + 2 <= arg5/ \
{ \
    this->b = (uint8_t *)copyin(arg4, arg5); \
    this->d = this->b[this->o]; this->z = this->b[this->o + 1]; \
    printf(" a%d[%x]=\"%s\"", k, this->d, (this->d >> 4) == 2 && this->z == 8 && this->o + 10 <= arg5 \
           ? copyinstr(*(uint64_t *)(this->b + this->o + 2)) : ""); \
    this->o += 2 + this->z; \
}
OSLOG /arg5 >= 2 && arg5 <= 512/
{
    this->b = (uint8_t *)copyin(arg4, arg5);
    this->n = this->b[1];
    this->o = 2;
    printf("%Y log %s caller %A fmt \"%s\"", walltimestamp, probefunc, ucaller, copyinstr(arg3));
}
ITEM(0)
ITEM(1)
ITEM(2)
ITEM(3)
OSLOG /arg5 >= 2 && arg5 <= 512/ { printf("\n"); }
