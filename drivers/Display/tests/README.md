# Offline display validation

The Display host suites compile production code against small IOKit, MMIO and
platform-function doubles. They exercise the inherited RAM scanout and the
KMS-owned runtime path; they do not contain an alternate native modeset, AUX,
PPS, PWM, link-training or panel-lifecycle model.

Run the complete offline inventory into a new evidence directory:

```sh
python3 -I tools/test-display.py --output build/display-validation-001
```

One run builds and audits both bundles:

- `org.bigsurf.DisplayEarly` (`early`), which captures the inherited plane,
  allocates and fills the RAM scanout, redirects the firmware plane once, and
  later handles BigSurfXe claim/reclaim;
- `org.bigsurf.Display` (`adopt`), which adopts that scanout as one fallback
  mode and exposes KMS heads after BigSurfXe binds.

The runner verifies pinned inputs, runs the ASan+UBSan host binaries, compiles
the ABI probe with candidate kernel flags, checks virtual slots against the
release ABI inventory, builds unloaded x86_64 kexts, and runs exact-KDK KPI
preflight. Each stage records its command, output, exit status and hashes.
`--host-only` deliberately omits the KDK and kext-build stages.

## Retained production coverage

`HostTests.cpp` covers the code used before KMS takeover:

- checked range and scanout arithmetic, above-4-GiB allocations, console and
  aperture qualification, descriptor lifetime and RAM handoff;
- inherited plane capture, redirect, latch, rollback and retirement;
- inherited timing, watermarks, DDB, clocks, resources, policy and PMDemand;
- inherited C10 message transport and active-clock readout;
- probe ownership, takeover fallback, display exclusion and claim/reclaim;
- operation-count budgets for the retained hardware paths.

The MMIO doubles implement posting reads, delayed completion, W1C behavior and
failure injection. Test oracles use independent literal register values rather
than importing or executing code from `refs/`.

`FramebufferTests.cpp` covers the Auxiliary-KC framebuffer and its KMS bridge:

- adoption refusal and success, one inherited fallback mode and aperture;
- boot-hold lifetime, stop/callback serialization and timer vblank;
- KMS bind/unbind, framebuffer import, flips, vblank and timer fallback when
  KMS is absent or refuses the binding;
- dependent heads, connector modes, EDID, backlight, gamma, display power and
  takeover notifications;
- copy-endpoint validation and stop-time command-gate behavior.

Exact `bigsurf-xe-display=1` admission is intentionally absent from these
fixtures. BigSurfXe performs its hardware prechecks by default; tests that need
a one-boot refusal use the persistent display guard contract instead.

## Boundaries

Offline tests cannot establish IOKit provider arbitration on the Surface,
physical GGTT ownership, real display interrupts, link stability, panel power,
image quality, FIFO-underrun absence or WindowServer behavior. Those are read
from the concrete instruments in the frozen Surface verification plan after the
host suites and both kext builds pass.
