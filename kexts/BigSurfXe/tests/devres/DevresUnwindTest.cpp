// SPDX-License-Identifier: MIT
// Host suite devres/devres-unwind (review C2; adopted from X7's fix-round-1 host proof). Links the shim's
// LinuxKPI devres code (shim/nullmoth/override/src/linux_devres.c, compiled unchanged against tests/devres/stubs)
// and drives the glue's unwind order (glue/xnu/platform/bsxe_devres_unwind.hpp) with a model of:
//   - linux_pci_attach_device out_err and linux_pci_detach_device (override/src/linux_pci.c:739-741, :782-785),
//     without and with the proposed edits E-LKPI-DEVRES-1/-2;
//   - xe's registration order: devm_drm_dev_alloc first (drm_dev_init takes get_device(parent),
//     drm-kmod drm_drv.c:628, and registers the devm action drm_dev_put, :714-730), then irq_uninstall, then
//     guc_fini_hw; drmm actions drm_dev_init_release (drops the pci_dev ref) then bsxe_ggtt_release.
// The pci_dev refcount and release are modelled on LinuxKPI (put_device on the last ref runs
// lkpi_pci_dev_release, which runs the devres list and then sets dev->release = NULL, linux_pci.c:350-428).
// Run by tools/test-gpu-xe.py host from tests/devres/suites.json; prints the suite JSON ({"PASS", "FAIL"}).
#include <linux/device.h>
#include <stdio.h>
#include <string.h>

#include "bsxe_devres_unwind.hpp"

namespace {

unsigned checks = 0, failures = 0;
#define CHECK(c)                                                                  \
    do {                                                                          \
        ++checks;                                                                 \
        if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; } \
    } while (0)

struct Model;
Model *gM = nullptr;

struct Model {
    struct device dev;
    char order[256];
    unsigned vectors;   // glue MSI vectors registered (nmx_xnu_pci_irq_setup)
    bool released;
    bool drmPutDone;
    // drmm list of the drm device: newest first, as drmm_add_action
    void (*drmm[4])(Model *);
    unsigned drmmCount;
};

void note(const char *what) {
    strncat(gM->order, what, sizeof gM->order - strlen(gM->order) - 1);
    strncat(gM->order, " ", sizeof gM->order - strlen(gM->order) - 1);
}

void lkpiPciDevRelease(struct device *d) {
    lkpi_devres_release_free_list(d);   // linux_pci.c:361
    gM->released = true;
    d->release = nullptr;               // linux_pci.c:427
}
void getDevice(struct device *d) { ++d->kref; }
void putDevice(struct device *d) {
    if (--d->kref == 0 && d->release) d->release(d);
}

// xe / drm actions
void actGucFiniHw(void *) { note("guc_fini_hw"); }
void actIrqUninstall(void *) { note("irq_uninstall"); if (gM->vectors) --gM->vectors; }
void drmmInitRelease(Model *m) { note("drm_dev_init_release"); putDevice(&m->dev); }
void drmmGgttRelease(Model *) { note("bsxe_ggtt_release"); }
void actDrmDevPut(void *) {
    note("drm_dev_put");
    gM->drmPutDone = true;
    for (unsigned i = gM->drmmCount; i-- > 0;) gM->drmm[i](gM);   // newest first
}

void reset(Model &m) {
    memset(&m, 0, sizeof m);
    INIT_LIST_HEAD(&m.dev.devres_head);
    m.dev.kref = 1;                     // lkpifill_pci_dev
    m.dev.release = lkpiPciDevRelease;
    gM = &m;
}

// xe_pci_probe as far as it gets; `irqLeak` models a probe that set up a vector without its devm action.
int xeProbe(Model &m, int rc, bool irqLeak) {
    getDevice(&m.dev);                                  // drm_dev_init: get_device(parent)
    m.drmm[m.drmmCount++] = drmmInitRelease;            // registered first, runs last
    lkpi_devm_add_action(&m.dev, actDrmDevPut, nullptr);
    m.vectors = 1;                                      // xe_irq_install -> request_irq
    if (!irqLeak) lkpi_devm_add_action(&m.dev, actIrqUninstall, nullptr);
    lkpi_devm_add_action(&m.dev, actGucFiniHw, nullptr);
    m.drmm[m.drmmCount++] = drmmGgttRelease;            // bsxe_ggtt_reserve's drmm action
    return rc;                                          // e.g. -89 from bsxe_gate at G3
}

struct HostOps {
    struct device *dev;
    bool *orphanCalled;
    unsigned liveVectors() { return gM->vectors; }
    void releaseDevres() { lkpi_devres_release_free_list(dev); }
    unsigned orphanVectors() { *orphanCalled = true; unsigned n = gM->vectors; gM->vectors = 0; return n; }
};

// linux_pci_attach_device's out_err with/without E-LKPI-DEVRES-1
int attach(Model &m, int probeRc, bool fix, bool irqLeak, bsxe::DevresUnwindResult *r, bool *orphan) {
    int err = xeProbe(m, probeRc, irqLeak);
    if (err == 0) return 0;
    if (fix) {
        HostOps ops{&m.dev, orphan};
        *r = bsxe::devresUnwind(ops);
    }
    putDevice(&m.dev);
    return err;
}

// linux_pci_detach_device with/without E-LKPI-DEVRES-2; returns 0 or EBUSY as LinuxKPI does
int detach(Model &m, bool fix, bsxe::DevresUnwindResult *r, bool *orphan) {
    note("remove");
    if (fix) {
        HostOps ops{&m.dev, orphan};
        *r = bsxe::devresUnwind(ops);
    }
    putDevice(&m.dev);
    return m.dev.release != nullptr ? 16 : 0;
}

const char *kExpected = "guc_fini_hw irq_uninstall drm_dev_put bsxe_ggtt_release drm_dev_init_release ";

}  // namespace

int main() {
    Model m;
    bsxe::DevresUnwindResult r{};
    bool orphan = false;

    // 1. Today (no edit): abort at G3 -> nothing unwinds, pci_dev still referenced (the C2 cycle).
    reset(m);
    CHECK(attach(m, -89, false, false, &r, &orphan) == -89);
    CHECK(strcmp(m.order, "") == 0);
    CHECK(m.dev.kref == 1 && !m.released && m.vectors == 1);
    getDevice(&m.dev); lkpi_devres_release_free_list(&m.dev); putDevice(&m.dev);   // cleanup, ref held (invariant)

    // 2. With E-LKPI-DEVRES-1: every devm/drmm action runs newest first, then the last ref releases.
    reset(m); orphan = false;
    CHECK(attach(m, -89, true, false, &r, &orphan) == -89);
    CHECK(strcmp(m.order, kExpected) == 0);
    CHECK(m.dev.kref == 0 && m.released && m.vectors == 0);
    CHECK(r.vectorsBefore == 1 && r.vectorsAfter == 0 && r.vectorsOrphaned == 0 && !orphan);
    CHECK(list_empty_careful(&m.dev.devres_head));

    // 3. Today (no edit): detach after a good probe -> EBUSY "pending references", nothing ran.
    reset(m);
    CHECK(attach(m, 0, false, false, &r, &orphan) == 0);
    CHECK(detach(m, false, &r, &orphan) == 16);
    CHECK(strcmp(m.order, "remove ") == 0 && m.vectors == 1);
    getDevice(&m.dev); lkpi_devres_release_free_list(&m.dev); putDevice(&m.dev);   // cleanup

    // 4. With E-LKPI-DEVRES-2: remove, then the unwind, then the last ref; detach returns 0.
    reset(m); orphan = false;
    CHECK(attach(m, 0, true, false, &r, &orphan) == 0);
    CHECK(detach(m, true, &r, &orphan) == 0);
    char want[300];
    snprintf(want, sizeof want, "remove %s", kExpected);
    CHECK(strcmp(m.order, want) == 0);
    CHECK(m.released && m.vectors == 0 && !orphan);

    // 5. A vector without its devm action survives xe's unwind: the glue orphans it before the softc is freed.
    reset(m); orphan = false;
    CHECK(attach(m, -5, true, true, &r, &orphan) == -5);
    CHECK(r.vectorsBefore == 1 && r.vectorsAfter == 1 && r.vectorsOrphaned == 1 && orphan);
    CHECK(m.vectors == 0 && m.released);

    // 6. A second release of an empty list (lkpi_pci_dev_release after the explicit unwind) is a no-op.
    reset(m);
    lkpi_devres_release_free_list(&m.dev);
    CHECK(strcmp(m.order, "") == 0);

    // 7. Invariant: the unwind runs while the caller still holds its own pci_dev reference. Both edit points
    //    (before out_err's put_device, before detach's pci_dev_put) do; then drm_dev_init_release's put never
    //    drops the last ref inside the list walk (which would re-enter lkpi_devres_release_free_list on the
    //    list being walked: a use-after-free that ASan reported when this test's cleanup first broke the rule).
    reset(m); orphan = false;
    CHECK(attach(m, 0, true, false, &r, &orphan) == 0);
    int krefBefore = m.dev.kref;
    {
        HostOps ops{&m.dev, &orphan};
        CHECK(krefBefore == 2);   // lkpifill's ref (held by the caller) + drm_dev_init's
        r = bsxe::devresUnwind(ops);
    }
    CHECK(m.dev.kref == 1 && !m.released);   // only the caller's ref is left; its put releases
    putDevice(&m.dev);
    CHECK(m.released);

    printf("{\"suite\":\"devres-unwind\",\"PASS\":%u,\"FAIL\":%u,\"cases\":7}\n", checks - failures, failures);
    return failures ? 1 : 0;
}
