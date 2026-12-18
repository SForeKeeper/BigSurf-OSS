"""Overlay HID virtual slots used by the captured target kernel.

MacKernelSDK's older headers declare these slots reserved, importing nonexistent
_RESERVED symbols. Preserve virtual slot order with Apple's actual declarations;
never modify the pinned dependency tree or execute reference code.
Reference: apple-oss-distributions/IOHIDFamily, refs.lock iohidfamily commit
777ccd9698845aadf711e32d843c8c9b777431d9, IOHIDDevice.h and IOHIDEventService.h.
"""
from pathlib import Path

# The running IOHIDFamily's IOHIDDevice overrides these IOService methods
# (IOHIDDevice.h:232, :234, :387, :390 at the pinned commit) and MacKernelSDK's
# IOHIDDevice.h declares none of them. Without the declarations a subclass's
# vtable names IOService::... in those slots, and OpenCore's vtable patch
# (OcAppleKernelLib Vtables.c InternalPatchVtableSymbol step 6) overwrites the
# symbol itself with IOHIDDevice::..., so every IOService subclass in the same
# kext calls IOHIDDevice's code (#288). With the declarations the slots name
# IOHIDDevice::..., the parent's own names, and OpenCore leaves them alone
# (step 3). Overrides add no vtable slot.
TERMINATE_AND_REPORT = '''
    virtual bool willTerminate( IOService * provider, IOOptionBits options ) APPLE_KEXT_OVERRIDE;
    virtual bool didTerminate( IOService * provider, IOOptionBits options, bool * defer ) APPLE_KEXT_OVERRIDE;
    virtual IOReturn configureReport( IOReportChannelList * channels, IOReportConfigureAction action,
                                      void * result, void * destination ) APPLE_KEXT_OVERRIDE;
    virtual IOReturn updateReport( IOReportChannelList * channels, IOReportUpdateAction action,
                                   void * result, void * destination ) APPLE_KEXT_OVERRIDE;'''

def declare_terminate_and_report(text):
    anchor = '    virtual void stop( IOService * provider ) APPLE_KEXT_OVERRIDE;'
    if text.count(anchor) != 1 or 'didTerminate' in text:
        raise ValueError('unexpected IOHIDDevice SDK layout')
    return text.replace(anchor, anchor+TERMINATE_AND_REPORT)

def prepare(sdk, output, reserved_slots=True):
    """Write the overlay; reserved_slots=False adds only TERMINATE_AND_REPORT (Type Cover)."""
    original = Path(sdk)/'Headers/IOKit/hid/IOHIDDevice.h'
    text = declare_terminate_and_report(original.read_text())
    root = Path(output)/'sdk-overlay'
    if not reserved_slots:
        path = root/'IOKit/hid/IOHIDDevice.h'
        path.parent.mkdir(parents=True)
        path.write_text(text)
        return root
    replacements = {
        16: '''virtual IOReturn updateElementValues(IOHIDElementCookie *cookies,
            UInt32 cookieCount, IOOptionBits options, UInt32 completionTimeout,
            IOHIDCompletion *completion = 0, IOBufferMemoryDescriptor *elementData = 0);''',
        17: '''virtual IOReturn postElementValues(IOHIDElementCookie *cookies,
            UInt32 cookieCount, IOOptionBits options, UInt32 completionTimeout,
            IOHIDCompletion *completion = 0);''',
    }
    for slot, declaration in replacements.items():
        old = f'OSMetaClassDeclareReservedUnused(IOHIDDevice, {slot});'
        if text.count(old) != 1:
            raise ValueError('unexpected IOHIDDevice SDK layout')
        text = text.replace(old, f'OSMetaClassDeclareReservedUsed(IOHIDDevice, {slot});\n    '+declaration)
    path = root/'IOKit/hid/IOHIDDevice.h'
    path.parent.mkdir(parents=True)
    path.write_text(text)

    # The new absolute-pointer endpoint subclasses IOHIDEventService directly.
    # Its vtable must name the methods now occupying SDK-reserved slots 22..28.
    # Forward declaration suffices for OSAction pointer parameters; no new layout.
    text = (Path(sdk)/'Headers/IOKit/hid/IOHIDEventService.h').read_text()
    marker = 'class IOHIDEventService;'
    if text.count(marker) != 1:
        raise ValueError('unexpected IOHIDEventService forward declaration')
    text = text.replace(marker, 'class OSAction;\n'+marker)
    # Apple promoted this formerly nonvirtual method into slot 22. Remove the
    # old declaration rather than marking it virtual in-place (wrong slot).
    old_scroll = '''    void                    dispatchScrollWheelEventWithFixed(
                                AbsoluteTime                timeStamp,
                                IOFixed                     deltaAxis1,
                                IOFixed                     deltaAxis2,
                                IOFixed                     deltaAxis3,
                                IOOptionBits                options = 0 );'''
    if text.count(old_scroll) != 1:
        raise ValueError('unexpected nonvirtual fixed-scroll declaration')
    text = text.replace(old_scroll, '')
    controller = '''AbsoluteTime timeStamp,
        IOFixed dpadUp, IOFixed dpadDown, IOFixed dpadLeft, IOFixed dpadRight,
        IOFixed faceX, IOFixed faceY, IOFixed faceA, IOFixed faceB,
        IOFixed shoulderL1, IOFixed shoulderR1, IOFixed shoulderL2, IOFixed shoulderR2,
        IOFixed joystickX, IOFixed joystickY, IOFixed joystickZ, IOFixed joystickRz,
        boolean_t thumbstickButtonLeft, boolean_t thumbstickButtonRight'''
    declarations = {
        22: '''virtual void dispatchScrollWheelEventWithFixed(AbsoluteTime timeStamp,
            IOFixed deltaAxis1, IOFixed deltaAxis2, IOFixed deltaAxis3, IOOptionBits options = 0);''',
        23: '''virtual void dispatchKeyboardEvent(AbsoluteTime timeStamp, UInt32 usagePage,
            UInt32 usage, UInt32 value, UInt8 pressCount, UInt8 longPress,
            UInt8 clickSpeed, IOOptionBits options);''',
        24: 'virtual void completeCopyEvent(OSAction *action, IOHIDEvent *event, uint64_t context);',
        25: 'virtual void completeSetProperties(OSAction *action, IOReturn status, uint64_t context);',
        26: 'virtual void completeSetLED(OSAction *action, IOReturn status, uint64_t context);',
        27: 'virtual void dispatchExtendedGameControllerEventWithOptionalButtons('+controller+''',
            IOFixed buttonL4, IOFixed buttonR4, IOFixed buttonL5, IOFixed buttonR5,
            IOOptionBits options);''',
        28: 'virtual void dispatchExtendedGameControllerEventWithOptionalBottomButtons('+controller+''',
            IOFixed buttonL4, IOFixed buttonR4, IOFixed buttonM1, IOFixed buttonM2,
            IOFixed buttonM3, IOFixed buttonM4, IOOptionBits options);''',
    }
    for slot, declaration in declarations.items():
        old = f'OSMetaClassDeclareReservedUnused(IOHIDEventService, {slot});'
        if text.count(old) != 1:
            raise ValueError('unexpected IOHIDEventService SDK layout')
        text = text.replace(old, f'OSMetaClassDeclareReservedUsed(IOHIDEventService, {slot});\n    '+declaration)
    (root/'IOKit/hid/IOHIDEventService.h').write_text(text)
    return root

def imports(binary, collection, providers):
    import subprocess
    def names(path, flags):
        return {line.split()[-1] for line in subprocess.check_output(['nm', flags, str(path)], text=True).splitlines() if line.split()}
    wanted = names(binary, '-u')
    available = names(collection, '-gU')
    for provider in providers:
        available |= names(provider, '-gU')
    missing = wanted - available
    if missing:
        raise ValueError('unresolved target imports: '+repr(sorted(missing)))
    return sorted(wanted)
