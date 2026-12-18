// SPDX-License-Identifier: MIT
// Order of the explicit devres unwind (review C2; contract in bsxe_platform.hpp). Freestanding and header-only
// so the same sequence is driven by bsxe_pci.cpp in the kernel and by fakes in the host test.
#ifndef BSXE_DEVRES_UNWIND_HPP
#define BSXE_DEVRES_UNWIND_HPP

namespace bsxe {

struct DevresUnwindResult {
    unsigned vectorsBefore;    // glue MSI vectors registered when the unwind began
    unsigned vectorsAfter;     // still registered after xe's devres actions ran (irq_uninstall should free all)
    unsigned vectorsOrphaned;  // of those, disabled and removed from their work loops by the glue
};

// Ops: liveVectors(), releaseDevres(), orphanVectors().
//  1. releaseDevres(): every devm action of the pci_dev, newest first (LinuxKPI list_add at the head, forward
//     walk); xe's run irq_uninstall (free_irq -> nmx_xnu_pci_irq_teardown), guc_fini_hw, ggtt_fini, ..., and
//     drm_dev_put, whose drmm actions include bsxe_ggtt_release and the release of drm_dev_init's pci_dev
//     reference. xe's own order is kept: the glue does not mask vectors first, because xe's fini path still
//     owns them until irq_uninstall.
//  2. Any vector still registered is disabled and removed from its work loop, before the caller frees the
//     softc that the handler argument points into.
template <class Ops>
DevresUnwindResult devresUnwind(Ops &ops) {
    DevresUnwindResult r{};
    r.vectorsBefore = ops.liveVectors();
    ops.releaseDevres();
    r.vectorsAfter = ops.liveVectors();
    if (r.vectorsAfter) r.vectorsOrphaned = ops.orphanVectors();
    return r;
}

}  // namespace bsxe

#endif
