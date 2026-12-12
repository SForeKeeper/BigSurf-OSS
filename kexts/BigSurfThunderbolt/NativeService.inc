// BigSurfThunderbolt's gated native-mode hooks. Only TDM0 negotiates the
// platform UUIDs. DOCM can change every NHI named by CMSK in one invocation.
bool BigSurfThunderbolt::nativeConsumersIdle(unsigned mask) {
    const unsigned expected = (mask & 1 ? 3U : 0) | (mask & 2 ? 12U : 0);
    native_.consumerReadable = false;
    bool readable = true, idle = true, activeDisplay = false;
    native_.liveConsumer = false;
    // Retain the display driver's last published sample without requesting
    // a modeset or a new hardware sample on the Thunderbolt work loop.
    auto *match = serviceMatching("BigSurfXe");
    IOService *xe = match ? copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    OSObject *head = xe ? xe->copyProperty("BigSurfXeDisplay") : nullptr;
    if (auto *display = OSDynamicCast(OSDictionary, head)) {
        setProperty("cm-boot-display", display);
        // Xe putExt publishes DP slots 1..3 separately from the built-in panel.
        for (unsigned i = 1; i < 4; ++i) {
            char key[16];
            snprintf(key, sizeof(key), "ext-slot%u", i);
            auto *slot = OSDynamicCast(OSDictionary, display->getObject(key));
            auto *active = slot ? OSDynamicCast(OSNumber, slot->getObject("crtc-active")) : nullptr;
            if (active && active->unsigned64BitValue()) activeDisplay = true;
        }
    } else removeProperty("cm-boot-display");
    OSSafeReleaseNULL(head);
    OSSafeReleaseNULL(xe);
    // The framebuffer publishes the number of connector-epoch changes
    // handed to IOGraphics and dropped before it installed a listener.
    auto *headsMatch = serviceMatching("BigSurfHeadFramebuffer");
    auto *heads = headsMatch ? getMatchingServices(headsMatch) : nullptr;
    OSSafeReleaseNULL(headsMatch);
    while (auto *entry = heads ? heads->getNextObject() : nullptr) {
        auto *fb = OSDynamicCast(IOService, entry);
        if (!fb) continue;
        auto *slot = OSDynamicCast(OSNumber, fb->getProperty("BigSurfHeadSlot"));
        auto *raises = fb->copyProperty("BigSurfConnectRaises");
        if (slot && raises) {
            char key[32];
            snprintf(key, sizeof(key), "cm-boot-head%u-connects", slot->unsigned32BitValue());
            setProperty(key, raises);
        }
        OSSafeReleaseNULL(raises);
    }
    OSSafeReleaseNULL(heads);
    auto *bus = io_.nhi->getParentEntry(gIOServicePlane);
    auto *siblings = bus ? bus->getChildIterator(gIOServicePlane) : nullptr;
    if (!siblings) {
        native_.hpdReadable = false;
        removeProperty("cm-trp1-sample");
        return false;
    }
    native_.trpMask = native_.childCount = 0;
    native_.childId = 0;
    auto *subtree = OSArray::withCapacity(4);
    auto *trp1 = OSArray::withCapacity(4);
    readable = trp1 != nullptr;
    while (auto *sibling = siblings->getNextObject()) {
        auto *trp = OSDynamicCast(IOPCIDevice, sibling);
        if (!trp || trp->getDeviceNumber() != 7 || trp->getBusNumber() != io_.nhi->getBusNumber()) continue;
        unsigned bit = 1U << trp->getFunctionNumber();
        if (!(expected & bit)) continue;
        IOByteCount cap = 0;
        if (!trp->extendedFindPCICapability(kIOPCIPCIExpressCapability, &cap)) { readable = false; idle = false; continue; }
        native_.trpMask |= bit;
        uint16_t link = trp->configRead16(cap + LinkStatus);
        if (link == 0xffff) readable = false;
        if (link != 0xffff && bstb::linkUp(link)) native_.liveConsumer = true;
        if (link == 0xffff || bstb::linkUp(link)) idle = false;
        auto *children = IORegistryIterator::iterateOver(trp, gIOServicePlane, kIORegistryIterateRecursively);
        if (!children) { readable = false; idle = false; continue; }
        while (auto *entry = children->getNextObject()) {
            if (auto *device = OSDynamicCast(IOPCIDevice, entry)) {
                native_.liveConsumer = true;
                ++native_.childCount;
                native_.childId = device->getRegistryEntryID();
                if (auto *id = OSNumber::withNumber(native_.childId, 64)) {
                    if (subtree) subtree->setObject(id);
                    if (bit == 2 && trp1 && !trp1->setObject(id)) readable = false;
                    id->release();
                } else readable = false;
                idle = false;
            }
        }
        readable &= children->isValid();
        children->release();
    }
    readable &= siblings->isValid();
    siblings->release();
    if (subtree) { setProperty("cm-boot-trp-children", subtree); subtree->release(); }
    if (trp1) {
        if (readable && (native_.trpMask & 2)) setProperty("cm-trp1-sample", trp1);
        else removeProperty("cm-trp1-sample");
        trp1->release();
    } else removeProperty("cm-trp1-sample");
    if (!sampleNativePorts(expected, idle)) return false;
    native_.consumerReadable = readable && native_.trpMask == expected;
    // A terminated display's last published CRTC can still read active.
    // After a deferred boot, the fresh mux and TRP census establishes when
    // every enabled domain is physically free of tunnel consumers.
    return idle && native_.consumerReadable && (!activeDisplay || native_.deferredConsumerSeen);
}

// Gated IOM sample at each ACPI reply and each consumer census. STCM runs
// inside AML, before RX0 owns plug notifications, so keep these physical
// level readings separate from router event counts.
bool BigSurfThunderbolt::sampleNativePorts(unsigned expected, bool &idle) {
    // PORT_STATUS reports the live HPD level for each Type-C port. Count
    // observed falling transitions across the whole window, including its
    // intermediate samples. A failed MMIO read leaves the evidence incomplete.
    uint32_t ports[IomPorts];
    if (!iomPortStatus(iomBase_, ports)) {
        native_.hpdReadable = false;
        return false;
    }
    unsigned high = 0;
    for (unsigned i = 0; i < IomPorts; ++i) {
        if (!(expected & (1U << i))) continue;
        if (ports[i] == ~0U) {
            native_.hpdReadable = false;
            return false;
        }
        if ((ports[i] >> 12) & 1) high |= 1U << i;
        if (!bstb::native::idlePort(ports[i])) {
            native_.liveConsumer = true;
            idle = false;
        }
    }
    if (native_.handover) {
        native_.hpdLow += unsigned(__builtin_popcount(native_.hpdHigh & ~high));
        ++native_.hpdSamples;
    } else native_.hpdReadable = true;
    native_.hpdHigh = high;
    return true;
}

// Gated worker, adjacent to platform negotiation or the last discovery reply.
// Freeze independent snapshots; later disconnect notifications refresh the
// current TRP walk without replacing the boot evidence.
void BigSurfThunderbolt::captureNativeBoundary(bool before) {
    auto &n = native_;
    const char *key = before ? "cm-trp1-before" : "cm-trp1-after";
    if (auto *ids = getProperty("cm-trp1-sample")) setProperty(key, ids);
    else removeProperty(key);
    const char *displayKey = before ? "cm-display-before" : "cm-display-after";
    if (auto *head = getProperty("cm-boot-display")) setProperty(displayKey, head);
    else removeProperty(displayKey);
    if (before) {
        n.boundaryTaken = true;
        clock_get_uptime(&n.handoverBegin);
        n.rxStart = n.handoverEnd = 0;
        n.ctl.bootUnplugs = {};
        n.ctl.bootUnplugs.armed = true;
        n.classifiedUnplugs = false;
        n.rxOverflowBefore = n.ctl.overflow;
        n.badCrcBefore = n.ctl.badCrc;
        n.resetBefore = n.resetRequests;
        n.writesBefore = n.ctl.writes;
        n.unknownBefore = n.ctl.unclassifiedWrites;
        n.hpdLow = 0;
        n.hpdSamples = n.hpdReadable ? 1 : 0;
    }
    if (!before) {
        clock_get_uptime(&n.handoverEnd);
        n.handoverResets = n.resetRequests - n.resetBefore;
        n.handoverUnknown = n.ctl.unclassifiedWrites - n.unknownBefore;
        n.handoverWrites = n.ctl.writes - n.writesBefore;
        n.ctl.bootUnplugs.armed = false;
        n.classifiedUnplugs = n.inventoryValid && !n.ctl.msix && n.ctl.overflow == n.rxOverflowBefore &&
            n.ctl.badCrc == n.badCrcBefore && n.fabric->dpUnplugs(n.ctl.bootUnplugs, n.handoverDpUnplugs);
    }
    n.handover = before;
}

// The PCI core normally supplies D0 before Linux probes/resumes the NHI.
// Firmware can leave it in D3hot across DOCM. Preserve W1C PME status.
bool BigSurfThunderbolt::nativeD0() {
    uint16_t pm = io_.nhi->configRead16(Pmcsr);
    if (pm != 0xffff && (pm & 3)) {
        if (!io_.nhi->lockForArbitration()) return false;
        pm = io_.nhi->configRead16(Pmcsr);
        if (pm != 0xffff && (pm & 3)) {
            io_.nhi->configWrite16(Pmcsr, pm & ~(bsp::StandbyPciPmcsrPmeStatus | 3));
            IOSleep(bsp::StandbyPciD3hotDelayMs);
        }
        io_.nhi->unlockForArbitration();
    }
    return restoreNhiD0();
}

// Gate held; allocate the device mapping and interrupt resources before _OSC.
// The handler ignores delivery until start() has posted the control descriptors.
bool BigSurfThunderbolt::prepareNative() {
    auto &n = native_;
    auto *pci = io_.nhi;
    if (!n.disconnect[0] || !n.disconnect[1]) { n.state = "disconnect notifier unavailable"; return false; }
    if (!n.replayCall) { n.state = "PCI replay worker unavailable"; return false; }
    if (!n.ctl.pool) { n.state = "DMA pool unavailable"; return false; }
    if (!pci->open(this)) { n.state = "PCI open refused"; return false; }
    n.opened = true;
    n.command = pci->configRead16(4);
    if (n.command == 0xffff) { n.state = "PCI unavailable"; return false; }
    n.savedCommand = true;
    n.originalPM = pci->configRead16(Pmcsr);
    if (n.originalPM == 0xffff) { n.state = "PCI power state unread"; return false; }
    n.powerChanged = (n.originalPM & 3) != 0;
    if (!nativeD0()) { n.state = "PCI D0 unavailable"; return false; }
    n.bar = pci->mapDeviceMemoryWithRegister(0x10);
    if (!n.bar || n.bar->getLength() < bstb::wire::REG_DMA_MISC + 4) {
        n.state = "DMA resources unavailable"; return false;
    }
    // Even lazy source enumeration can enter IOPCIFamily. Isolate inherited
    // interrupt state before selecting vectors and enabling bus mastering.
    pci->setMemoryEnable(true);
    if (!(pci->configRead16(4) & 2)) { n.state = "memory decode unavailable"; return false; }
    n.dmaBlocked = !bstb::native::isolateForPreparation(n, (n.command & 4) != 0, n.savedMasks);
    if (n.dmaBlocked) {
        n.state = "inherited DMA unavailable"; return false;
    }
    n.maskWords = (2 * n.ctl.hops + 31) / 32;
    if (!n.select(pci)) { n.state = "interrupt allocation refused"; return false; }
    for (unsigned i = 0; i < (n.ctl.msix ? 2U : 1U); ++i) {
        n.irq[i] = IOInterruptEventSource::interruptEventSource(this, nativeIRQ, pci, n.source[i]);
        if (!n.irq[i] || workLoop_->addEventSource(n.irq[i]) != kIOReturnSuccess) {
            n.state = "interrupt registration failed"; return false;
        }
        n.irq[i]->disable();
    }
    if (!n.registered(pci)) { n.state = "PCI interrupt mode mismatch"; return false; }
    n.prepared = true;
    return true;
}

// TcssSsdt assigns TXHC RHUB addresses 2 and 3 to TDM0's SS01 and
// SS02. AppleUSBXHCIPCI can bind but publish neither port when createPorts
// rejects the speed IDs. Resolve the opt-in once at the ownership boundary.
static unsigned mappedUsb3Ports(IOPCIDevice *txhc) {
    unsigned selected = 0;
    if (!PE_parse_boot_argn("bigsurf-tb-usb3-ports", &selected, sizeof(selected)) ||
        !selected || selected > 3 || !txhc || txhc->configRead32(0) != 0xa8318086) return 0;
    auto *entries = IORegistryIterator::iterateOver(txhc, gIOServicePlane, kIORegistryIterateRecursively);
    if (!entries) return 0;
    unsigned present = 0;
    while (auto *entry = entries->getNextObject()) {
        if (!entry->metaCast("AppleUSB30XHCIPort")) continue;
        auto *service = OSDynamicCast(IOService, entry);
        if (!service || service->isInactive()) continue;
        auto *property = service->copyProperty("usb-port-number");
        auto *data = OSDynamicCast(OSData, property);
        if (data && data->getLength() == sizeof(uint32_t)) {
            uint32_t address;
            memcpy(&address, data->getBytesNoCopy(), sizeof(address));
            if (address == 2 || address == 3) present |= 1U << (address - 2);
        }
        OSSafeReleaseNULL(property);
    }
    if (!entries->isValid()) present = 0;
    entries->release();
    return selected & present;
}

// Linux nhi_pci_imr_valid accepts an absent property. SSDT14 publishes the
// image-valid property in Intel's Thunderbolt host-interface _DSD UUID.
static bool nativeImageValid(IOACPIPlatformDevice *controller) {
    if (!controller) return false;
    OSObject *object = nullptr;
    if (controller->evaluateObject("_DSD", &object) != kIOReturnSuccess) return true;
    const uint8_t uuid[] = {0x2f,0x00,0x4d,0xc4,0xf9,0x69,0x7d,0x4e,0xa9,0x04,0xa7,0xba,0xab,0xdf,0x43,0xf7};
    auto *root = OSDynamicCast(OSArray, object);
    bool valid = true;
    for (unsigned i = 0; root && i + 1 < root->getCount(); i += 2) {
        auto *id = OSDynamicCast(OSData, root->getObject(i));
        if (!id || id->getLength() != sizeof(uuid) || memcmp(id->getBytesNoCopy(), uuid, sizeof(uuid))) continue;
        auto *props = OSDynamicCast(OSArray, root->getObject(i + 1));
        for (unsigned j = 0; props && j < props->getCount(); ++j) {
            auto *pair = OSDynamicCast(OSArray, props->getObject(j));
            auto *name = pair ? OSDynamicCast(OSString, pair->getObject(0)) : nullptr;
            if (!name || !name->isEqualTo("IMR_VALID")) continue;
            auto *value = OSDynamicCast(OSNumber, pair->getObject(1));
            valid = value && value->unsigned64BitValue() != 0;
        }
    }
    OSSafeReleaseNULL(object);
    return valid;
}

// Matching thread, before the first idle sample. A childless port can
// signal a transition through SSDT14 TCWK's ACPI Notify(TRPn, Bus Check).
void BigSurfThunderbolt::watchNativeDisconnects() {
    auto &n = native_;
    n.replayCall = thread_call_allocate(nativeReplay, this);
    n.pciCall = thread_call_allocate_with_options(pciPublication, this, THREAD_CALL_PRIORITY_HIGH,
                                                  THREAD_CALL_OPTIONS_ONCE);
    const char *classes[] = {"IOPCIDevice", "IODisplayConnect"};
    for (unsigned i = 0; i < 2; ++i) {
        if (auto *match = serviceMatching(classes[i])) {
            n.disconnect[i] = addMatchingNotification(gIOTerminatedNotification, match, nativeDisconnect, this, nullptr);
            match->release();
        }
    }
    auto *children = io_.platform ? io_.platform->getChildIterator(gIOACPIPlane) : nullptr;
    while (auto *entry = children ? children->getNextObject() : nullptr) {
        auto *dev = OSDynamicCast(IOACPIPlatformDevice, entry);
        const char *name = dev ? dev->getName() : nullptr;
        if (!name || strncmp(name, "TRP", 3) || name[3] < '0' || name[3] > '3' || name[4]) continue;
        n.disconnect[2 + name[3] - '0'] = dev->registerInterest(gIOGeneralInterest, nativeBusCheck, this);
    }
    OSSafeReleaseNULL(children);
}

// ACPI notification thread. Queue the idle check outside the provider's
// notification stack so bridge enumeration and display teardown can finish.
IOReturn BigSurfThunderbolt::nativeBusCheck(void *target, void *, UInt32 type, IOService *, void *, vm_size_t) {
    if (type == kIOACPIMessageDeviceNotification) nativeDisconnect(target, nullptr, nullptr, nullptr);
    return kIOReturnSuccess;
}

// Matching notification on IOKit's termination thread. The worker coalesces
// disconnects and checks all consumers under the NHI gate after teardown.
bool BigSurfThunderbolt::nativeDisconnect(void *target, void *, IOService *, IONotifier *) {
    auto *self = static_cast<BigSurfThunderbolt *>(target);
    if (self->native_.takeover.pending())
        thread_call_enter(self->startCall_);
    return true;
}

// Start worker or disconnect notification, under gate_. Resource preparation
// can sleep. Re-sample consumers immediately before the first side-effecting
// query; after a partial grant retain the selected mode and publish the reply.
void BigSurfThunderbolt::startNative() {
    using bstb::native::Handover;
    auto &n = native_;
    if (n.standbyConfig) return;
    if (n.reconcile) {
        finishNativeRootWake();
        return;
    }
    if (n.scanPending && !n.scanning && n.rootConfirmed) {
        // A parked ACK can hide later RX edges on the same lane. TX
        // completion reschedules the worker after the RX backlog drains.
        if (!n.ctl.deferredPlug) discoverNative();
        return;
    }
    if (n.rollbackPending) return;
    if (!n.takeover.begin()) return;
    const auto attempt = [&] {
        if (io_.nhi->getFunctionNumber() != 2) { n.state = "platform managed by TDM0"; return; }
        uint64_t setup, enabled, mask;
        if (!nvsInteger(nvs_[0], setup) || !nvsInteger(nvs_[1], enabled) || !nvsInteger(nvs_[2], mask) ||
            !enabled || !(setup & 0x80) || !(setup & 0x70) || !(mask & 1) || (mask & ~3ULL)) {
            n.state = "platform setup unavailable"; return;
        }
        if (!nativeImageValid(controller_) || ((mask & 2) && !nativeImageValid(tdm_[1]))) {
            n.state = "firmware image invalid"; return;
        }
        if (!n.timer) {
            n.timer = IOTimerEventSource::timerEventSource(this, nativeTimer);
            if (!n.timer || workLoop_->addEventSource(n.timer) != kIOReturnSuccess) {
                n.state = "timer unavailable"; return;
            }
        }
        // Arm before sampling so a disconnect concurrent with the idle walk
        // queues another gated pass. A successful attempt disarms it below.
        n.takeover.arm();
        n.domainMask = unsigned(mask);
        bool idle = false;
        auto safe = [&] {
            idle = nativeConsumersIdle(n.domainMask);
            return bstb::native::mayNegotiate(n.consumerReadable, idle, unsigned(setup), n.takeover.everDeferred);
        };
        const bool allowed = safe();
        const bool protectedAtStart = !idle;
        captureNativeBoundary(true);
        auto defer = [&] {
            n.state = "protected or unread boot path";
            n.inventoryState = "deferred until protected consumers disconnect";
            n.deferredConsumerSeen |= n.consumerReadable && n.liveConsumer;
            if (!getProperty("cm-deferred-trp1")) {
                if (auto *ids = getProperty("cm-trp1-sample")) setProperty("cm-deferred-trp1", ids);
            }
            n.releasePreparation(this, io_.nhi, workLoop_);
        };
        n.dmaBlocked = false;
        auto prepare = [&] {
            if (!n.fabric) n.fabric = static_cast<bstb::native::BootFabric *>(IOMalloc(sizeof(*n.fabric)));
            if (!n.candidate) n.candidate = static_cast<bstb::native::BootFabric *>(IOMalloc(sizeof(*n.candidate)));
            if (!n.fabric || !n.candidate) { n.state = "boot inventory unavailable"; return Handover::Failed; }
            if (n.prepared || prepareNative()) return Handover::Ready;
            return n.dmaBlocked ? Handover::DmaBusy : Handover::Failed;
        };
        auto grant = [&] {
            auto observe = [&] {
                bool idle = true;
                sampleNativePorts(n.trpMask, idle);
            };
            bstb::native::SystemBus<decltype(observe)> acpi {systemBus_, observe};
            bool eligible = true;
            n.usb3Ports = mappedUsb3Ports(typeCXhci_);
            bool granted = n.osc.negotiate(acpi, [&] { return eligible = safe(); }, n.usb3Ports != 0);
            auto sample = [](IOACPIPlatformDevice *dev, const char *key) -> uint32_t {
                UInt32 v;
                return dev && dev->evaluateInteger(key, &v) == kIOReturnSuccess ? v : ~0U;
            };
            n.osu4 = sample(systemBus_, "OSU4");
            n.oscm = sample(systemBus_, "OSCM");
            n.scme = sample(controller_, "SCME");
            if (!eligible) return Handover::Deferred;
            // A grant can be partial after DOCM. Firmware IRQ masks belong to
            // the old owner only while the controller remains in firmware mode.
            if (n.osc.platformCommit.valid && n.scme == 1 && n.oscm == 1) {
                n.maskWords = 0;
                // DOCM transferred the domain. Keep its D0 hold if RX0
                // takeover defers, including after a partial protocol grant.
                n.powerChanged = false;
            }
            if (!granted) { n.state = n.osc.state; return Handover::Failed; }
            if (n.osu4 != 1 || n.oscm != 1 || n.scme != 1 ||
                ((mask & 2) && sample(tdm_[1], "SCME") != 1)) { n.state = "native mode unconfirmed"; return Handover::Failed; }
            return Handover::Ready;
        };
        auto start = [&] {
            // CHCM may drop ForcePower. The same sequence used after D3 restores
            // TD3C, PMCSR, the DMA delay, firmware readiness and both LTR halves.
            auto power = bstb::standbyRestore(io_, pepdDpOff_, [this] { return nativeD0(); });
            n.pmcsr = pci_.pmcsr;
            n.vs9 = power.vsCap9;
            if (power.present) n.vs22 = io_.read(bstb::VsCap22);
            n.ltr = power.ltr;
            if (!power.ready) { n.state = "NHI power not ready"; return Handover::Failed; }
            n.owned = n.run(io_.nhi);
            if (n.owned) {
                n.ctl.departures.armed = n.ctl.bandwidthEvents.armed = true;
                clock_get_uptime(&n.rxStart);
                n.powerChanged = false;
                n.afterDisconnect = n.takeover.everDeferred;
            }
            return n.owned ? Handover::Ready : n.dmaBlocked ? Handover::DmaBusy : Handover::Failed;
        };
        const auto result = n.takeover.run(allowed, prepare, grant, start,
            [&] { return protectedAtStart || !nativeConsumersIdle(n.domainMask); });
        if (result == Handover::Deferred) { defer(); return; }
    };
    attempt();
    if (n.handover && !n.owned) {
        nativeConsumersIdle(n.domainMask);
        captureNativeBoundary(false);
    }
    if (!n.takeover.pending() && !n.owned) n.dispose(this, io_.nhi, workLoop_);
    publishNative();
    publishTunnels();
}

// Dedicated PCI worker. IOPCIDevice::restoreDeviceState synchronously enters
// the bridge config gate. didTerminate retains the provider until this returns.
void BigSurfThunderbolt::nativeReplay(thread_call_param_t target, thread_call_param_t) {
    auto *self = static_cast<BigSurfThunderbolt *>(target);
    IOReturn rc = self->io_.nhi->restoreDeviceState(0);
    self->gate_->runAction([](OSObject *owner, void *failed, void *, void *, void *) {
        auto *driver = static_cast<BigSurfThunderbolt *>(owner);
        driver->native_.replayPending = false;
        auto *pci = driver->io_.nhi;
        if (!failed) driver->pci_.finishNativeReplay(*pci);
        if (!driver->pci_.restoreDue) {
            driver->resumeStandby();
            driver->publishStandby();
        }
        driver->gate_->commandWakeup(&driver->native_.reconcile);
        return kIOReturnSuccess;
    }, reinterpret_cast<void *>(uintptr_t(rc != kIOReturnSuccess)));
}

// Completion gate held. Restore power and ring ownership after an
// interrupted stop or a stalled TX ring. The worker owns root transactions.
void BigSurfThunderbolt::recoverNative() {
    auto &n = native_;
    const auto power = bstb::standbyRestore(io_, pepdDpOff_, [this] { return nativeD0(); });
    if (!power.ready || !n.run(io_.nhi)) {
        if (!n.replayPending) n.timer->setTimeoutMS(1000);
    }
    publishNative();
}

// A restored PCI MSI vector can miss delivery. The standby deadline can
// harvest its coherent descriptors while it still owns the request.
void BigSurfThunderbolt::pollNativeStandby() {
    auto &n = native_;
    const auto prior = n.ctl.result;
    const auto priorAcks = n.ctl.plugs.completions, priorEvents = n.ctl.plugs.count;
    n.ctl.interrupt(n, 3, true);
    if (prior == bstb::native::Result::Waiting && n.ctl.result != prior) n.replySource = -1;
    if (priorAcks != n.ctl.plugs.completions || priorEvents != n.ctl.plugs.count) publishEvents();
}

// Worker threads own the config channel across gate sleeps. The work-loop
// timer retries a request and the IRQ signals both reply and TX completion.
auto BigSurfThunderbolt::nativeChannel(unsigned epoch) {
    using namespace bstb::native;
    auto &n = native_;
    auto &c = n.ctl;
    auto wait = [this, &n, &c] {
        n.timer->setTimeoutMS(TimeoutMs);
        // The timer owns four config attempts. The extra interval fences
        // the waiter if a timer delivery is lost, before another request
        // can reuse the channel.
        uint64_t replyDeadline, txDeadline = 0;
        clock_interval_to_deadline(5 * TimeoutMs, kMillisecondScale, &replyDeadline);
        return finishBootRequest(c, [&] { return (!terminating_ || n.reconcile) && c.running; },
            [&] {
                if (gate_->commandSleep(&n.reconcile, replyDeadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
                    c.result == Result::Waiting) {
                    n.timer->cancelTimeout();
                    ++c.timeouts;
                    c.result = Result::Timeout;
                }
            },
            [&] {
                if (!txDeadline) clock_interval_to_deadline(TimeoutMs, kMillisecondScale, &txDeadline);
                if (gate_->commandSleep(&n.reconcile, txDeadline, THREAD_UNINT) == THREAD_AWAKENED) return true;
                if (n.standbyConfig && c.running) pollNativeStandby();
                return c.requestTxDone;
            });
    };
    auto pause = [this, &n, &c](unsigned ms, unsigned epoch) {
        uint64_t deadline;
        clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
        while ((!terminating_ || n.reconcile) && c.running && epoch == c.attachmentChanges)
            if (gate_->commandSleep(&n.reconcile, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) return true;
        return false;
    };
    return BootChannel<Nhi, decltype(wait), decltype(pause)> {n, epoch, wait, pause};
}

// Called only on a worker, with topology admission frozen across config waits.
bool BigSurfThunderbolt::armStandbyRoot() {
    auto &n = native_;
    auto io = nativeChannel(n.ctl.attachmentChanges);
    return n.rootStandby.enter(io, *n.fabric, n.ctl.root);
}

// Gate held at the matching RX and TX completion, before another config
// request can replace its reply provenance.
void BigSurfThunderbolt::confirmNativeRoot() {
    auto &n = native_;
    n.rootConfirmed = true;
    n.rootReplySource = n.replySource;
    n.rootReplyGeneration = n.ctl.generation;
    n.rootReplyPort = n.ctl.port;
    n.state = "root ready";
}

// Startup worker under the NHI gate. Replay the host configuration,
// verify route zero, then disarm wake before admitting topology work.
// In-flight requests release the gate for IRQ and deadline completion.
void BigSurfThunderbolt::finishNativeRootWake() {
    auto &n = native_;
    if (n.standbyConfig || !n.ctl.running) return;
    n.standbyConfig = true;
    auto io = nativeChannel(n.ctl.attachmentChanges);
    bool ready = bstb::native::resumeNativeRoot(n, io, [&] { confirmNativeRoot(); });
    n.standbyConfig = false;
    if (ready) {
        n.reconcile = false;
        standby_.resume([] { return true; });
        n.scanPending = !terminating_;
        if (n.scanPending) thread_call_enter(startCall_);
    } else {
        n.state = n.rootStandby.configurationDue ? "root configuration replay pending" :
                  n.rootConfirmed ? "router wake cleanup pending" : "standby root read pending";
        n.timer->setTimeoutMS(1000);
    }
    gate_->commandWakeup(&n.reconcile);
    publishStandby();
    publishNative();
}

// The startup thread_call runs the walk. commandSleep releases the domain
// gate so IRQ delivery, event ACKs and the four config deadlines keep running.
// Both completions belong to this read; cancellation or a different attachment
// discards the entire provisional inventory.
void BigSurfThunderbolt::discoverNative() {
    using namespace bstb::native;
    auto &n = native_;
    auto &c = n.ctl;
    n.scanPending = false;
    n.scanning = true;
    n.inventoryValid = false;
    if (n.inventoryEpoch != c.attachmentChanges) n.scanAttempts = 0;
    n.inventoryEpoch = c.attachmentChanges;
    ++n.scanAttempts;
    auto io = nativeChannel(n.inventoryEpoch);
    const uint64_t last = c.plugs.count;
    const bool otherChange = c.attachmentChanges - n.committedEpoch != last - n.consumedEvent;
    const bool lostFrames = c.overflow != n.committedOverflow || c.badCrc != n.committedBadCrc;
    n.inventoryValid = n.candidate->refresh(io, c.root, n.rootReplyPort, c.plugs, n.consumedEvent,
                                            n.haveSnapshot ? n.fabric : nullptr, n.osc.protocols, n.startedRouters,
                                            otherChange, lostFrames, n.rescanAfterStandby, n.usb3Ports);
    if (n.inventoryValid) {
        auto *previous = n.fabric;
        n.fabric = n.candidate;
        n.candidate = previous;
        n.haveSnapshot = true;
        n.rescanAfterStandby = false;
        n.startedRouters = {};
        n.consumedEvent = last;
        n.committedEpoch = c.attachmentChanges;
        n.committedOverflow = c.overflow;
        n.committedBadCrc = c.badCrc;
    }
    if (n.inventoryValid) {
        n.fabric->recoverGroups(c.bandwidthEvents);
        c.bandwidthEvents = {};
        c.bandwidthEvents.armed = true;
        const bool bootChannel = c.generation == 1 && !n.afterDisconnect;
        const bool capturePci = bootChannel && !n.origins.initialized;
        n.origins.classify(*n.fabric, c.departures, bootChannel);
        if (capturePci) n.pciApprovals.capture(*n.fabric);
    }
    // Close the adoption measurement before issuing any new path writes.
    if (n.handover) {
        nativeConsumersIdle(n.domainMask);
        if (n.inventoryEpoch == c.attachmentChanges) captureNativeBoundary(false);
    }
    bool displayError = false, pciError = false, usbError = false;
    // A sink may have arrived before hop zero started. A complete inventory
    // and a free OUT with HPD high are enough to create its missing tunnel.
    if (n.inventoryValid) {
        seedPciPublication();
        displayError = !n.fabric->connectDisplay(io, n.osc.protocols, n.inventoryEpoch);
        n.inventoryValid = io.current() && !n.fabric->unfinishedTunnel();
        if (n.inventoryValid && (n.osc.protocols & Usb3)) {
            usbError = !n.fabric->connectUsb(io, n.osc.protocols, n.inventoryEpoch);
            n.inventoryValid = io.current() && !n.fabric->unfinishedTunnel();
        }
        if (n.inventoryValid) {
            // The personality supplies owner-approved 64-bit router UIDs.
            // An empty list inherits only the intact firmware boot chain.
            auto *policy = copyProperty("BigSurfApprovedPCIeRouterIDs");
            auto *ids = OSDynamicCast(OSArray, policy);
            auto allowed = [&](uint64_t uid) {
                if (n.pciApprovals.contains(uid)) return true;
                for (unsigned i = 0; ids && i < ids->getCount(); ++i) {
                    auto *id = OSDynamicCast(OSNumber, ids->getObject(i));
                    if (id && id->unsigned64BitValue() == uid) return true;
                }
                return false;
            };
            pciError = !n.fabric->connectPci(io, n.osc.protocols, n.inventoryEpoch, allowed);
            OSSafeReleaseNULL(policy);
            n.inventoryValid = io.current() && !n.fabric->unfinishedTunnel();
            if (n.inventoryValid) queuePciPublication();
        }
    }
    n.scanning = false;
    if (terminating_) return;
    n.inventoryState = n.inventoryValid ? (n.fabric->tunnelCount ? "discovered" : "no enabled tunnels")
                                        : "indeterminate";
    if (displayError) n.inventoryState = n.inventoryValid ? "DP activation failed" : "DP reconciliation required";
    if (usbError) n.inventoryState = n.inventoryValid ? "USB3 activation failed" : "USB3 reconciliation required";
    if (pciError) n.inventoryState = n.inventoryValid ? "PCIe activation failed" : "PCIe reconciliation required";
    publishTunnels();
    publishNative();
    if (n.inventoryEpoch != c.attachmentChanges && c.result != Result::Waiting) {
        n.scanPending = true;
        thread_call_enter(startCall_);
    } else if (!n.inventoryValid && n.scanAttempts == 1 && c.running) {
        // A consumed edge may be the only notification. Reconcile once more
        // after a transient config failure without spinning on a silent peer.
        uint64_t deadline;
        clock_interval_to_deadline(100, kMillisecondScale, &deadline);
        n.scanPending = true;
        thread_call_enter_delayed(startCall_, deadline);
    }
    applyStandby();
}

// IRQ and deadline continuations wake the topology worker after RX or TX.
// Root confirmation remains valid across subsequent port/hop reads, until a
// ring restart requires a fresh root transaction.
void BigSurfThunderbolt::nativeProgress() {
    auto &n = native_;
    gate_->commandWakeup(&n.reconcile);
    if (n.scanning || n.standbyConfig || n.reconcile) return;
    if (n.ctl.rootReady() && !n.rootConfirmed) {
        confirmNativeRoot();
        n.scanPending = true;
        thread_call_enter(startCall_);
    } else if (!n.rootConfirmed && n.ctl.failedRead() && n.handover) {
        n.inventoryState = "root read failed";
        nativeConsumersIdle(n.domainMask);
        captureNativeBoundary(false);
        publishTunnels();
    } else if (n.rootConfirmed && n.inventoryEpoch != n.ctl.attachmentChanges) {
        if (n.inventoryValid) {
            n.inventoryValid = false;
            n.inventoryState = "attachment changed";
            publishTunnels();
        }
        n.scanPending = true;
        thread_call_enter(startCall_);
    }
    applyStandby();
    publishNative();
    publishStandby();
}

// Secondary interrupt work on the shared loop gate. Take the reply-source
// snapshot on its matching completion, even when the TX interrupt comes later.
void BigSurfThunderbolt::nativeIRQ(OSObject *owner, IOInterruptEventSource *source, int count) {
    auto *self = static_cast<BigSurfThunderbolt *>(owner);
    auto &n = self->native_;
    if (!n.ctl.running || (self->terminating_ && !n.reconcile)) return;
    n.interrupts += unsigned(count);
    auto prior = n.ctl.result;
    auto previousAttachment = n.ctl.attachmentChanges;
    const auto priorAcks = n.ctl.plugs.completions, priorEvents = n.ctl.plugs.count;
    const bool priorDeferred = n.ctl.deferredPlug != 0;
    bool txBefore = n.ctl.requestTxDone;
    bool txIdleBefore = n.ctl.txIdle();
    n.ctl.interrupt(n, source == n.irq[0] ? 1 : 2);
    if (priorAcks != n.ctl.plugs.completions || priorEvents != n.ctl.plugs.count) self->publishEvents();
    if (priorDeferred && !n.ctl.deferredPlug && n.scanPending && !n.scanning)
        thread_call_enter(self->startCall_);
    if (prior == bstb::native::Result::Waiting && n.ctl.result != prior) {
        n.timer->cancelTimeout();
        n.replySource = source->getIntIndex();
        self->nativeProgress();
    } else if (previousAttachment != n.ctl.attachmentChanges || (!txBefore && n.ctl.requestTxDone) ||
               (!txIdleBefore && n.ctl.txIdle() && (__atomic_load_n(&self->standbyEdge_, __ATOMIC_ACQUIRE) & 1))) {
        self->nativeProgress();
    }
}

// Runs on the completion gate. A failed stop retries power and ring recovery.
// Only an unanswered config transaction gets a new sequence.
void BigSurfThunderbolt::nativeTimer(OSObject *owner, IOTimerEventSource *timer) {
    auto *self = static_cast<BigSurfThunderbolt *>(owner);
    auto &n = self->native_;
    if (self->terminating_ && !n.reconcile) return;
    if (n.rollbackPending) {
        if (!n.releasePreparation(self, self->io_.nhi, self->workLoop_)) return;
        if (n.takeover.pending()) self->startNative();
        else n.dispose(self, self->io_.nhi, self->workLoop_);
        self->publishNative();
        return;
    }
    if ((n.standbyConfig || n.reconcile) && n.ctl.running) {
        const auto prior = n.ctl.result;
        self->pollNativeStandby();
        if (prior == bstb::native::Result::Waiting && n.ctl.result != prior) {
            self->nativeProgress();
            if (n.standbyConfig) return;
        }
    }
    if (n.reconcile && !n.standbyConfig) {
        if (bstb::native::canRetryNativeRoot(n.ctl)) thread_call_enter(self->startCall_);
        else self->recoverNative();
        return;
    }
    if (!n.ctl.running || n.ctl.result != bstb::native::Result::Waiting) return;
    IODelay(10); // tb_cfg_read_raw's 10–100 us delay between timed-out attempts
    n.ctl.deadline(n);
    if (n.ctl.result == bstb::native::Result::Waiting) timer->setTimeoutMS(bstb::native::TimeoutMs);
    else self->nativeProgress();
}

void BigSurfThunderbolt::publishNative() {
    auto &n = native_;
    const auto &c = n.ctl;
    auto number = [](OSDictionary *d, const char *key, uint64_t value) {
        if (auto *v = OSNumber::withNumber(value, 64)) { d->setObject(key, v); v->release(); }
    };
    auto string = [](OSDictionary *d, const char *key, const char *value) {
        if (auto *v = OSString::withCString(value)) { d->setObject(key, v); v->release(); }
    };
    auto data = [](OSDictionary *d, const char *key, const void *p, unsigned size) {
        if (auto *v = OSData::withBytes(p, size)) { d->setObject(key, v); v->release(); }
    };
    if (auto *d = OSDictionary::withCapacity(18)) {
        string(d, "state", n.state); string(d, "negotiation", n.osc.state);
        number(d, "OSCP-before", n.osc.previous);
        number(d, "platform-support", n.osc.platform);
        number(d, "usb4-control", n.osc.protocols);
        auto reply = [&](const char *key, const bstb::native::OscReply &r, unsigned words) {
            if (r.valid) data(d, key, r.data, 4 * words);
        };
        reply("platform-query", n.osc.platformQuery, 2);
        reply("platform-commit", n.osc.platformCommit, 2);
        reply("usb4-query", n.osc.usbQuery, 3);
        reply("usb4-commit", n.osc.usbCommit, 3);
        number(d, "OSU4", n.osu4); number(d, "OSCM", n.oscm); number(d, "SCME", n.scme);
        number(d, "pmcsr", n.pmcsr); number(d, "vs-cap-9", n.vs9); number(d, "ltr", n.ltr);
        number(d, "vs-cap-22", n.vs22);
        number(d, "trp-mask", n.trpMask); number(d, "pci-children", n.childCount);
        if (n.childCount) number(d, "pci-child-id", n.childId);
        setProperty("cm-osc", d); d->release();
    }
    if (auto *d = OSDictionary::withCapacity(24)) {
        static const char *const results[] = {"idle","waiting","complete","timeout","invalid reply","router error","TX full"};
        string(d, "result", results[unsigned(c.result)]);
        string(d, "interrupt-mode", n.prepared ? (c.msix ? "MSI-X" : "MSI") : "unassigned");
        if (n.source[0] >= 0) number(d, "tx-source", unsigned(n.source[0]));
        if (n.source[c.msix ? 1 : 0] >= 0) number(d, "rx-source", unsigned(n.source[c.msix ? 1 : 0]));
        number(d, "reconcile-pending", n.reconcile);
        number(d, "interrupts", n.interrupts); number(d, "tx-completions", c.txDone); number(d, "rx-completions", c.rxDone);
        number(d, "tx-queue-failures", c.queueFailures); number(d, "timeouts", c.timeouts); number(d, "bad-crc", c.badCrc); number(d, "events", c.events);
        number(d, "changed-ports", c.changedPorts); number(d, "unplugged-ports", c.unpluggedPorts);
        number(d, "notifications", c.notifications);
        number(d, "overflow", c.overflow); number(d, "sequence", c.seq);
        if (c.result == bstb::native::Result::RouterError) { number(d, "error", c.error); number(d, "port", c.port); }
        number(d, "generation", c.generation); number(d, "reads", c.reads); number(d, "writes", c.writes);
        number(d, "non-root-tx", c.nonRootTx); number(d, "matched-tx-complete", c.requestTxDone);
        if (n.rootConfirmed) {
            number(d, "root-reply-generation", n.rootReplyGeneration);
            if (n.rootReplySource >= 0) number(d, "root-reply-source", unsigned(n.rootReplySource));
            number(d, "root-upstream-port", n.rootReplyPort);
            number(d, "route-hi", c.root.route_hi); number(d, "route-lo", c.root.route_lo);
            number(d, "max-port", c.root.max_port_number); number(d, "vendor", c.root.vendor_id);
            number(d, "device", c.root.device_id); number(d, "revision", c.root.revision);
            data(d, "switch-header", c.rootWords, sizeof(c.rootWords));
        }
        if (c.result == bstb::native::Result::Complete) {
            number(d, "request-route", c.requestRoute);
            number(d, "space", c.address.space); number(d, "offset", c.address.offset);
            number(d, "length", c.address.length); number(d, "upstream-port", c.port);
            if (n.replySource >= 0) number(d, "reply-source", unsigned(n.replySource));
            number(d, "rx-slot", c.matchedSlot);
            number(d, "rx-flags", c.matchedFlags); number(d, "rx-bytes", c.matchedLength);
        }
        setProperty("cm-ctl", d); d->release();
    }
}

static void nativeNumber(OSDictionary *obj, const char *name, uint64_t value) {
    if (auto *v = OSNumber::withNumber(value, 64)) { obj->setObject(name, v); v->release(); }
}
static void nativeString(OSDictionary *obj, const char *name, const char *value) {
    if (auto *v = OSString::withCString(value)) { obj->setObject(name, v); v->release(); }
}

// Under the native gate at a handover boundary. Preserve the exact path and
// allocation tuples, so a Surface reading can reconstruct both directions
// without issuing any more router transactions.
void BigSurfThunderbolt::publishTunnels() {
    auto &n = native_;
    auto *d = OSDictionary::withCapacity(16);
    if (!d) return;
    const auto num = nativeNumber;
    const auto str = nativeString;
    str(d, "state", n.inventoryState);
    bool boot = n.inventoryValid && n.ctl.generation == 1;
    if (n.inventoryValid) for (unsigned i = 0; i < n.fabric->tunnelCount; ++i) boot &= n.fabric->tunnels[i].boot;
    const char *source = n.afterDisconnect ? "post-disconnect" : boot ? "boot" :
        n.inventoryValid ? "rediscovery" : "pending";
    if (n.inventoryValid && n.fabric->tunnelCount == 1 && n.fabric->tunnels[0].created) source = "created";
    str(d, "source", source);
    num(d, "attachment-generation", n.inventoryEpoch);
    num(d, "deferred-until-unplug", n.takeover.pending());
    const char *keys[] = {"cm-trp1-before", "cm-trp1-after", "cm-deferred-trp1"};
    for (auto *key : keys) if (auto *v = getProperty(key)) d->setObject(key, v);
    // The NHI sees local commands. Neither IOM levels across AML nor RX
    // after the grant can count all physical edges during the handover.
    if (n.boundaryTaken) {
        num(d, "begin-abstime", n.handoverBegin);
        num(d, "rx0-ready-abstime", n.rxStart);
        num(d, "end-abstime", n.handoverEnd);
        num(d, "config-write-delta", n.handover ? n.ctl.writes - n.writesBefore : n.handoverWrites);
        if (!(n.handover ? n.ctl.unclassifiedWrites - n.unknownBefore : n.handoverUnknown)) {
            num(d, "local-reset-delta", n.handover ? n.resetRequests - n.resetBefore : n.handoverResets);
            num(d, "local-path-disable-delta", 0);
        }
        str(d, "physical-edge-coverage", "incomplete across platform AML");
        str(d, "rx-overflow-coverage", n.ctl.msix ? "unavailable in auto-clear mode" : "shared notify bank");
        if (n.classifiedUnplugs) num(d, "rx0-dp-unplugs", n.handoverDpUnplugs);
        num(d, "iom-samples", n.hpdSamples);
        num(d, "iom-readable", n.hpdReadable);
        if (n.hpdReadable && n.hpdSamples) num(d, "iom-observed-hpd-falls", n.hpdLow);
    }
    num(d, "usb3-connector-mask", n.usb3Ports);
    num(d, "inventory-valid", n.inventoryValid);
    auto *f = n.fabric;
    if (n.inventoryValid && f) {
        if (f->usbState) str(d, "usb3-state", f->usbState);
        if (f->pciState) str(d, "pcie-state", f->pciState);
        if (f->displayState) str(d, "display-state", f->displayState);
        num(d, "routers", f->routerCount);
        num(d, "tunnel-count", f->tunnelCount);
        num(d, "reserved-hop-ids", 2 * f->hopCount);
        auto endpoint = [&](OSDictionary *obj, unsigned key, const char *route, const char *port) {
            num(obj, route, f->routers[key >> 6].route);
            num(obj, port, key & 63);
        };
        for (unsigned i = 0; i < f->tunnelCount; ++i) {
            const auto &t = f->tunnels[i];
            auto *v = OSDictionary::withCapacity(12);
            if (!v) continue;
            str(v, "source", t.created ? "created" : n.afterDisconnect ? "post-disconnect" : t.boot ? "boot" : "rediscovery");
            str(v, "protocol", t.dp ? "DP" : t.usb3 ? "USB3" : "PCIe");
            endpoint(v, t.src, "source-route", "source-adapter");
            endpoint(v, t.dst, "destination-route", "destination-adapter");
            num(v, "source-CS0", f->port(t.src).cs0);
            num(v, "destination-CS0", f->port(t.dst).cs0);
            const auto enable = t.dp ? bstb::wire::ADP_DP_CS_0_AE | bstb::wire::ADP_DP_CS_0_VE :
                t.usb3 ? bstb::wire::ADP_USB3_CS_0_PE : bstb::wire::ADP_PCIE_CS_0_PE;
            num(v, "endpoints-enabled", (f->port(t.src).cs0 & f->port(t.dst).cs0 & enable) == enable);
            if (!t.dp && !t.usb3) {
                // The retained root nub identifies the PCI subtree even when
                // an enclosure sits behind a dock or has a firmware boot path.
                const unsigned trp = f->pciTrp(t);
                num(v, "trp-function", trp);
                if (trp < 2) num(v, "trp-registry-id", io_.port[trp]->getRegistryEntryID());
                if (t.created) {
                    num(v, "creation-generation", t.epoch);
                    num(v, "extended-encapsulation", t.encapsulationWrites == 3);
                    num(v, "titan-l1-failed", t.l1Failed);
                }
            }
            if (t.usb3) num(v, "enabled-hops", t.path[0].count + t.path[1].count);
            if (t.dp) {
                num(v, "destination-CS2", f->port(t.dst).cs2);
                if (t.created) {
                    num(v, "creation-generation", t.epoch);
                    num(v, "dprx-done", t.dprxDone);
                    num(v, "source-common-cap", t.commonCap);
                }
                num(v, "dp-group", t.group);
                num(v, "dp-bandwidth-Mbps", t.dpMbps);
                num(v, "bandwidth-notifications", t.bwNotifications);
                if (t.dpRequest) num(v, "dp-requested-Mbps", t.requestedMbps);
            } else if (t.usb3 && !(t.src >> 6)) {
                num(v, "usb3-up-allocation", t.usbUp);
                num(v, "usb3-down-allocation", t.usbDown);
                num(v, "usb3-allocation-scale", t.usbScale);
            }
            num(v, "paths", t.paths);
            for (unsigned j = 0; j < t.paths; ++j) {
                const auto &path = t.path[j];
                if (auto *entries = OSArray::withCapacity(path.count)) {
                    for (unsigned k = 0; k < path.count; ++k) {
                        const auto &h = f->hops[path.first + k];
                        if (auto *hop = OSDictionary::withCapacity(6)) {
                            endpoint(hop, h.in, "route", "ingress");
                            num(hop, "in-hop-id", h.inId);
                            num(hop, "egress", h.out & 63);
                            num(hop, "out-hop-id", h.outId);
                            num(hop, "initial-credits", h.credits);
                            num(hop, "ingress-nfc-buffers", f->port(h.in).nfc);
                            num(hop, "ingress-total-buffers", f->port(h.in).buffers);
                            entries->setObject(hop);
                            hop->release();
                        }
                    }
                    const char *dp[] = {"video", "aux-tx", "aux-rx"};
                    v->setObject(t.dp ? dp[j] : (j ? "up-to-down" : "down-to-up"), entries);
                    entries->release();
                }
            }
            char key[20];
            snprintf(key, sizeof(key), "tunnel-%u", i);
            d->setObject(key, v);
            v->release();
        }
    } else if (f && !strcmp(n.inventoryState, "indeterminate")) {
        f = n.candidate;
        str(d, "reason", f->fault);
        num(d, "unresolved-route", f->lastRoute);
        num(d, "unresolved-adapter", f->lastPort);
        num(d, "unresolved-space", f->lastSpace);
        num(d, "unresolved-offset", f->lastOffset);
    }
    setProperty("cm-tunnels", d);
    d->release();
    publishTopology();
    if (!getProperty("cm-events")) publishEvents();
}

// The worker calls this under the domain gate at each inventory transition.
void BigSurfThunderbolt::publishTopology() {
    const auto &n = native_;
    if (auto *topology = OSDictionary::withCapacity(5)) {
        nativeNumber(topology, "inventory-valid", n.inventoryValid);
        nativeNumber(topology, "attachment-generation", n.inventoryEpoch);
        if (n.inventoryValid && n.fabric) {
            const auto &fabric = *n.fabric;
            nativeNumber(topology, "routers", fabric.routerCount);
            nativeNumber(topology, "reserved-hop-ids", 2 * fabric.hopCount);
            unsigned paths = 0;
            for (unsigned i = 0; i < fabric.tunnelCount; ++i) paths += fabric.tunnels[i].paths;
            nativeNumber(topology, "paths", paths);
            for (unsigned r = 0; r < fabric.routerCount; ++r) {
                auto *node = OSDictionary::withCapacity(10);
                if (!node) break;
                const auto &sw = fabric.routers[r];
                nativeNumber(node, "route", sw.route);
                nativeNumber(node, "uid", sw.uid);
                nativeNumber(node, "usb4-version", sw.version);
                nativeNumber(node, "router-vendor", sw.vendor);
                nativeNumber(node, "router-device", sw.device);
                nativeNumber(node, "tmu-interval", sw.tmuInterval);
                nativeNumber(node, "tmu-unidirectional", sw.tmuUni);
                if (r) {
                    nativeNumber(node, "parent-route", fabric.routers[sw.parentLane >> 6].route);
                    nativeNumber(node, "parent-port", sw.parentLane & 63);
                    nativeNumber(node, "upstream-port", sw.up);
                    const auto &up = sw.ports[sw.up];
                    nativeNumber(node, "negotiated-width", up.width);
                    nativeNumber(node, "Gbps-per-lane", up.speed == bstb::wire::LANE_ADP_CS_1_CURRENT_SPEED_GEN4 ? 40 :
                                               up.speed == bstb::wire::LANE_ADP_CS_1_CURRENT_SPEED_GEN3 ? 20 : 10);
                    if (sw.usb4) {
                        nativeNumber(node, "RR", sw.ready);
                        nativeNumber(node, "CR", sw.configured);
                    }
                }
                char key[20];
                snprintf(key, sizeof(key), "router-%u", r);
                topology->setObject(key, node);
                node->release();
            }
        }
        setProperty("cm-topology", topology);
        topology->release();
    }
}

// RX acceptance and TX completion are separate observations on the NHI gate.
void BigSurfThunderbolt::publishEvents() {
    const auto &events = native_.ctl.plugs;
    if (auto *history = OSArray::withCapacity(unsigned(events.count < events.Capacity ? events.count + 1 : events.Capacity))) {
        for (auto seq = events.oldest(); seq <= events.count; ++seq) {
            const auto &e = events.at(seq);
            auto *item = OSDictionary::withCapacity(7);
            if (!item) break;
            nativeNumber(item, "sequence", seq);
            nativeNumber(item, "attachment-generation", e.attachment);
            nativeNumber(item, "parent-route", e.route);
            nativeNumber(item, "parent-port", e.port);
            nativeString(item, "event", e.unplug ? "unplug" : "plug");
            nativeNumber(item, "ack-queued", e.queued);
            nativeNumber(item, "ack-completed", e.completed);
            history->setObject(item);
            item->release();
        }
        setProperty("cm-events", history);
        history->release();
    }
}

#include "NativePciService.inc"
