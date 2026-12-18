# BigSurfAccel AuxKC install

BigSurfAccel is installed into the Auxiliary Kernel Collection with
`tools/stage-auxkc.py --profile accel install`. The normal path uses
`kmutil load -p`; on the tested Surface configuration it returned exit 27 and
requested approval even though CSR was `0x27f` and kext consent was disabled.

For a one-time install that asks `kmutil` to rebuild the AuxKC without
requiring authorization, explicitly pass `--no-authorization`:

```sh
python3 -I tools/stage-auxkc.py --profile accel --lease-holder D install \
  /path/to/BigSurfAccel-kit --output /path/to/new-evidence \
  --no-authorization
```

Use `--dry-run` first to inspect the exact guarded commands. The flag changes
only this install's load command to
`kmutil load --no-authorization --bundle-path /Library/Extensions/BigSurfAccel.kext`;
it changes no global security setting and does not retry the ordinary load.
The selected choice is written as `no_authorization` in the operation record.
It is available only on `install` and defaults off, preserving the existing
Display and Accel install paths.

On the Surface with macOS 26.7.1 Intel/OpenCore, the explicit command returned
exit 28 (requires reboot) and changed the AuxKC hash from
`8796240e…` to `0c448bed…`, adding BigSurfAccel without dropping existing
entries. After a plain reboot it remained unloaded until the U window opened;
then `org.bigsurf.Accel` loaded and BigSurfAccel and BigSurfAGDC attached to
BigSurfXeDrmNub. No GUI approval or global security change was needed.

## R19 Frame-mark boundary readout (#754)

Read the live, per-framebuffer `BigSurfAccelFrameMarks` property on demand:

```sh
sudo ioreg -lw0 -r -k BigSurfAccelFrameMarks
```

The property is installed when a display pipe binds. Its absence means the pipe
has not bound or readout allocation/publication failed. Root is the operator
convention here, not an access-control restriction on the registry property.
Capture before/after snapshots in the same boot and framebuffer binding for R19.

`src/Presentation.cpp` still calls `bsp::linkMark(Frame, mach_absolute_time())`
before handling each nonnull `performTransaction`, including transactions later
refused by presentation. The standalone hardware-cursor path is separate:
`bsxe_kms_op_cursor` issues `BSXE_KMS_CURSOR`, without calling this Accel mark.
A transaction without a plane-0 IOSurface is not classified as cursor-only.

The version-1 readout fields are:

- `transactions`: nonnull transactions reaching the mark boundary; `skipped`:
  `linkMark` returned false because its cached link or current callback was null.
  `marked` counts callbacks actually invoked, not accepted boosts or successful
  display commits. `transactions = marked + skipped` until saturation.
- `with_surface` and `without_surface`: disjoint subdivisions of `marked`, using
  `getPlaneIOSurface(0, 0)`. A surface-bearing mark includes its actual
  `getSurfaceID()`, even when later descriptor preparation/presentation fails.
- `no_surface_resource`: no plane-0 IOSurface, but a plane-0 resource, regardless
  of dirty bits. `no_surface_no_resource_dirty` and
  `no_surface_no_resource_clean`: neither object, with nonzero and zero dirty
  bits respectively. These three partition `without_surface`. Nonzero dirty
  bits identify only a dirty-bit-bearing transaction, not its undocumented
  meaning or the absence of other transaction state.
- `dirty_zero`, `dirty_nonzero`, `dirty_or`: zero/nonzero counts and the raw OR
  of dirty bits for issued marks, independently of surface/resource categories.
- `first_tick`, `last_tick`: first/last issued mark ticks; `clock` is
  `mach_absolute_time`, the exact tick passed to the mark callback.
- `capacity=16`, `rows`, then repeated `surface_id`, `marks`, `first_tick`,
  `last_tick`: a fixed set of recently observed surface IDs and their retained
  observation spans. On a new ID at capacity the least-recently-observed row is
  replaced. `evicted_ids` counts row replacements (not unique IDs), and
  `evicted_marks` counts observations removed from the retained rows. No marks
  are silently dropped; with-surface totals include evicted rows. An ID observed
  again after eviction starts a fresh row. IDs may also be reused by IOSurface;
  no object is retained and a row is not an object-lifetime identity.
- `saturated`: a counter addition would exceed its unsigned-64-bit limit;
  counters clamp rather than wrap. Treat deltas/accounting identities accordingly.

The #763 plugin source (`userspace/BigSurfMetal/plugin/nvmtl_samples.h`,
`NVMTLDevice.m`) emits `BigSurfEncode created=<mach_absolute_time tick>` with
`samp_n`, `samp_over`, and `samp=id@WxH:fcc4:name,...`. Compare actual IDs and
same-boot time spans to associate these mark observations with sampled-surface
names. The plugin timestamp is command-buffer creation, not a mark timestamp;
counts/spans are aggregate observations, not a per-frame event history. Retain
both readouts and their time context rather than assigning a producer from an
ID match alone.

Collect the separate standalone-cursor readout alongside it:

```sh
sudo sysctl -w debug.bigsurfxe_display_report=1
sudo ioreg -lw0 -r -k BigSurfXeDisplay
sudo sysctl -b debug.bigsurfxe_cursor_times > cursor-times.bin
```

`kexts/BigSurfXe/glue/xnu/display/bsxe_display_xnu.cpp::putCursor` supplies
`cursor-requests`, `cursor-uploads`, `cursor-commits`, `cursor-failures`, and
`cursor-deferred` in `BigSurfXeDisplay`. Its `cursor_times` handler supplies the
bounded `BSCT` binary record of slot 0's standalone cursor-commit absolute ticks.
These are separate observations, not a driver cross-link or a classification of
surface-less Accel transactions.

The registry property owns its fixed counter storage and lock, so a retained
reader remains valid after pipe teardown removes the property. Presentation is
serialized by the family pipe gate, but registry serialization runs on another
thread: a short `IOSimpleLock` protects only bounded updates (at most 16 row
examinations) or one fixed snapshot copy (under 1 KiB). IOSurface calls, the mark
callback, formatting, allocation, logging, and registry operations are outside
that lock. There is no per-frame allocation, log, or registry publication by this
readout. Serialization allocates/formats only when a reader requests it.

`python3 -I tools/test-accel.py --target presentation` runs the production boundary
and counter cases with ASan/UBSan, including null/resource/dirty combinations,
mark-skipped cases, IDs, bounded replacement/reuse, saturation, concurrent
snapshots, retained-reader teardown, and hot-path/readout-copy budgets. The Accel
build manifest already recursively hashes `.hpp` inputs under the source tree,
so `MarkBoundary.hpp` and `MarkReadout.hpp` require no build-input-list change.

## Inactive CPU presentation path

`src/Presentation.cpp` implements the display pipe callback, and
`src/ScanoutCopy.cpp` validates and copies complete BGRA frames with unequal
source/destination pitches. A synchronous `BigSurfCopyScanout` request borrows
the mapped source through return. The framebuffer endpoint must own its RAM
mapping and serialize the copy with modeset and teardown. CPU-only scanout
uses the VRAM ABI’s `phys == 0` sentinel.

The display machine still adopts no framebuffer. No production endpoint is
bound, and a nonempty presentation request without one returns not-attached.
The host tests compile the actual callback against framework and framebuffer
doubles. Before binding a live endpoint, establish completed IOSurface CPU
publication, the matching display transaction, and no producer overwrite
until completion. Mapping a descriptor or passing the family’s event check
does not establish that producer relationship.

The current Surface baseline remains the accepted headless build. This source
publishes headless Metal discovery metadata after the UAPI provider is claimed and
the accelerator starts. WindowServer remains excluded until presentation is ready.
It does not change AMFI or startup settings.

`BigSurfAccel` selects and retains the unique `BigSurfIntelFramebuffer` under its PCI device in `start`. `BigSurfAGDC` matches on the registered `BigSurfAccel` and, before starting its base class, takes that framebuffer and its PCI provider from it. Once it returns a 0x980 one-head reply, it records `BigSurfAGDC980Delivered`, `BigSurfAGDCPCIRegistryID` and `BigSurfAGDCFramebufferRegistryID` on its service. These identify the association used in that reply.
