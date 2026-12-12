// The gated topology worker maps first-hop PCIe transitions to the TRP
// nubs retained by findRootPorts. IOPCIFamily owns their PCI subtrees.
namespace {
IOPCIDevice *firstPciChild(IORegistryIterator *it) {
    while (auto *item = it ? it->getNextObject() : nullptr) {
        auto *device = OSDynamicCast(IOPCIDevice, item);
        if (device && !device->isInactive()) return device;
    }
    return nullptr;
}
}

// Snapshot the existing registry under the CM gate before any new tunnel
// can turn on PE. An adopted boot tunnel must keep its existing children.
void BigSurfThunderbolt::seedPciPublication() {
    auto &n = native_;
    if (n.pciPublication[0].seeded && n.pciPublication[1].seeded) return;
    const auto &f = *n.fabric;
    bool adopted[2] {};
    for (unsigned i = 0; i < f.tunnelCount; ++i) {
        const auto &t = f.tunnels[i];
        if (t.created || t.dp || t.usb3 || (t.src >> 6)) continue;
        unsigned port = f.pciTrp(t);
        if (port < 2) adopted[port] = true;
    }
    for (unsigned i = 0; i < 2; ++i) {
        auto &p = n.pciPublication[i];
        if (p.seeded) continue;
        auto *it = IORegistryIterator::iterateOver(io_.port[i], gIOServicePlane, kIORegistryIterateRecursively);
        auto *first = firstPciChild(it);
        p.seed(adopted[i], first && it->isValid() ? first->getRegistryEntryID() : 0);
        OSSafeReleaseNULL(it);
    }
}

// Gate held after complete discovery and activation. Include adopted root
// tunnels so their eventual removal also gets a publication check.
void BigSurfThunderbolt::queuePciPublication() {
    auto &n = native_;
    const auto &f = *n.fabric;
    bool active[2] {};
    unsigned epoch[2] {};
    for (unsigned i = 0; i < f.tunnelCount; ++i) {
        const auto &t = f.tunnels[i];
        if (t.dp || t.usb3 || (t.src >> 6)) continue;
        unsigned port = f.pciTrp(t);
        if (port < 2) { active[port] = true; epoch[port] = t.epoch; }
    }
    bool pending = false;
    const auto now = n.milliseconds();
    for (unsigned i = 0; i < 2; ++i) {
        auto &p = n.pciPublication[i];
        p.change(active[i], epoch[i], now);
        pending |= p.pending;
    }
    if (pending && n.pciCall) thread_call_enter(n.pciCall);
}

// Single-flight thread call, drained before stop releases the TRP nubs.
// The configurator can synchronously start drivers. Drop the CM gate for
// that call and sample the next TRP only after the configurator returns.
void BigSurfThunderbolt::pciPublication(thread_call_param_t target, thread_call_param_t) {
    auto *self = static_cast<BigSurfThunderbolt *>(target);
    for (unsigned i = 0; i < 2; ++i) {
        if (self->gate_->runAction(samplePciPublication, &i) == kIOReturnSuccess)
            self->io_.port[i]->kernelRequestProbe(kIOPCIProbeOptionNeedsScan | kIOPCIProbeOptionDone);
    }
}

// CM gate held. A pending topology change invalidates the sample. A
// successful topology walk queues the worker again after committing.
IOReturn BigSurfThunderbolt::samplePciPublication(OSObject *owner, void *index, void *, void *, void *) {
    auto *self = static_cast<BigSurfThunderbolt *>(owner);
    auto &n = self->native_;
    const unsigned i = *static_cast<unsigned *>(index);
    auto &p = n.pciPublication[i];
    if (!p.pending || self->terminating_ || n.scanning || n.scanPending || !n.inventoryValid ||
        n.inventoryEpoch != n.ctl.attachmentChanges) return kIOReturnNotReady;

    auto *it = IORegistryIterator::iterateOver(self->io_.port[i], gIOServicePlane, kIORegistryIterateRecursively);
    auto *first = firstPciChild(it);
    const bool registryValid = it && it->isValid();
    const uint64_t child = first && registryValid ? first->getRegistryEntryID() : 0;
    const auto status = self->io_.linkStatus(i);
    const bool ready = p.observe(n.milliseconds(), registryValid, status, child);
    const bool probedBeforeSample = p.probed;
    auto *previous = OSDynamicCast(OSDictionary, self->getProperty("cm-pci"));
    auto *report = previous ? OSDictionary::withDictionary(previous) : OSDictionary::withCapacity(2);
    auto *v = report ? OSDictionary::withCapacity(11) : nullptr;
    if (v) {
        nativeNumber(v, "expected-up", p.up);
        nativeNumber(v, "readable", status != 0xffff && registryValid);
        nativeNumber(v, "DLLLA", bstb::linkUp(status));
        nativeNumber(v, "link-status", status);
        // constructAddressingProperties omits bus numbers and describes the
        // allocator's windows. At the terminal sample record the programmed
        // Type 1 windows as well, on the permanently attached host port.
        if (!p.pending && status != 0xffff) {
            auto *trp = self->io_.port[i];
            nativeNumber(v, "bus-numbers", trp->configRead32(kPCI2PCIPrimaryBus));
            nativeNumber(v, "memory-base-limit", trp->configRead32(kPCI2PCIMemoryRange));
            nativeNumber(v, "prefetch-base-limit", trp->configRead32(kPCI2PCIPrefetchMemoryRange));
            nativeNumber(v, "prefetch-base-high", trp->configRead32(kPCI2PCIPrefetchUpperBase));
            nativeNumber(v, "prefetch-limit-high", trp->configRead32(kPCI2PCIPrefetchUpperLimit));
        }
        nativeNumber(v, "registry-id", child);
        nativeNumber(v, "previous-id", p.previousChild);
        nativeNumber(v, "probe-before-sample", probedBeforeSample);
        if (child) {
            const char *keys[] = {"vendor-id", "device-id"};
            for (const char *key : keys)
                if (auto *id = first->copyProperty(key)) { v->setObject(key, id); id->release(); }
        }
    }
    OSSafeReleaseNULL(it);

    // Refresh Link Status after walking the registry and building the report.
    // A retrain can begin independently of the NHI gate.
    const bool probe = ready && p.claimProbe(self->io_.linkStatus(i));
    if (v) {
        nativeNumber(v, "cm-probe", p.probed);
        report->setObject(i ? "TRP1" : "TRP0", v);
        v->release();
        self->setProperty("cm-pci", report);
    }
    OSSafeReleaseNULL(report);
    if (p.pending) {
        uint64_t deadline;
        clock_interval_to_deadline(250, kMillisecondScale, &deadline);
        thread_call_enter_delayed(n.pciCall, deadline);
    } else if (__atomic_load_n(&self->standbyEdge_, __ATOMIC_ACQUIRE) & 1) {
        // Retirement can be the last native power reference in a dark interval.
        self->applyStandby();
    }
    return probe ? kIOReturnSuccess : kIOReturnNotReady;
}
