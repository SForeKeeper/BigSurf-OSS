# BigSurfXe — offline xe port (D0)

Linux 6.14 `xe` (display probing off) built as an x86_64 XNU kext for 25G241,
behind the NullMoth FreeBSD-LinuxKPI-style shim, for the Arc 130V iGPU
(PCI 8086:64a0, 00:02.0). Roadmap: GitHub #96 (D0, offline build) and #97
(D1, first staged load). **D0 is offline only: nothing in this tree is ever
loaded, signed or installed by its tools, and no build or host check
establishes safe Surface operation.** D1 needs the Surface and is not started.

`CFBundleIdentifier org.bigsurf.BigSurfXe`, executable and `IOClass`
`BigSurfXe`, version 0.1.0. One personality on `IOResources`
(`IOResourceMatch IOKit`, `IOMatchCategory BigSurfXe`), the shape BigSurfPower
uses, so OpenCore `Kernel/Add` loads it. No `IOPCIMatch`, `IOPCIPrimaryMatch`,
`IOPCIClassMatch` or `IOPCIDevice` anywhere. Libraries:
`com.apple.kpi.{bsd,iokit,libkern,mach,unsupported}` 8.0.0 and
`com.apple.iokit.IOPCIFamily` 2.9; no IOACPIFamily or IOGraphicsFamily.

## Arming

`bigsurf-gpu-stats=1` enables Xe exec-phase histograms, BO/wait and stall
timing, and fence-producer attribution. The default is off. Read the boolean
`BigSurfXeGPUStats` on the BigSurfXe IOService to verify the active setting.
The PID-scoped userptr capture and display-report lock capture have separate
arms. The operational counters and physical flip feedback remain available.

`probe()` returns no match unless the boot-arg **`bigsurfxe=1`** is present.
Without it the kext is inert: disarming is a boot-args change and needs no ESP
edit. An armed service starts `armed-idle` and touches no hardware; `start()`
calls no IOPCIDevice method. Work happens only when root writes a stage number
to `debug.bigsurfxe_stage`, one stage at a time, on a worker thread (the sysctl
only enqueues). D0 builds refuse every request above stage 1 (`EINVAL`,
`ev=refused`).

A stage that reaches stage 2 or later sets an NVRAM guard
(`bigsurfxe-guard`) once and clears it at the end of stage 6 or abort: two
NVRAM writes per session, never periodic ones. A guard present at `start()`
makes the service `guarded` and refuses stages until
`debug.bigsurfxe_clear_guard=1`, so a boot after a freeze keeps the desktop and
the evidence.

## Stages

| Stage | Runs | Ends |
| --- | --- | --- |
| 1 shim | Shim self-test, no device; embedded GuC SHA-256 re-hashed | stage end |
| 2 probe | Read-only identity/handover probe, newbus attach, `xe_pci_probe` through `xe_ggtt_init_early` with the firmware framebuffer and BigSurf ranges ballooned | gate G2 (before `xe_gt_init_hwconfig`) |
| 3 GuC | hwconfig, PAT (pre-checked against the scanout's entry, then read back), MSI, GGTT init, GuC load, CT, default LRC jobs | gate G3 (after GT0 `xe_gt_init`) |
| 4 engines | media GT, rest of probe **without** `drm_dev_register`, one migrate clear, GGTT TLB invalidation | `xe_pci_probe` returns |
| 5 store | `MI_STORE_DATA_IMM` on every uabi engine into WC and WB BOs, render engine (rcs0) last; a timed-out store is snapshotted (seqnos, GuC queue state, ring/GuC registers), then one 16 s wait on the parked fences and one rcs0 retry | stage end |
| R | RC6 sub-stage, only via `debug.bigsurfxe_rc6=1` after stage 5; pings bcs0 | stage end |
| 6 release | Teardown and handback (refused while jobs are pending or xe is wedged); firmware scanout verified | stage end |

Watchdogs: 1 120 s, 2 30 s, 3 90 s, 4 60 s, 5 60 s, 6 60 s, R 150 s, U 30 s per open and close item.
| U window | D2 only (profile `d2`): `debug.bigsurfxe_uapi=1` after stage 5 registers the DRM device and opens the uAPI gate; `=0` revokes the gate and unregisters it | `open`, then armed-idle |

Sub-stage U (D2, #98) exists only in
builds of profile `d2` (`build-xe.py --stage-profile d2`: `-DBSXE_UAPI=1`,
`glue/xnu/uapi/bsxe_devfs.cpp` in place of the vendored
`nmx_devfs.cpp`); `d0`/`d1` builds compile none of it and publish the D1 shapes.
Every profile runs xe with Linux's `wedged_mode=1` (#100): a job timeout bans the guilty queue
and resets the engine or GT as on Linux; boot-arg `bigsurf-xe-wedged-mode=2` restores D2's OD4 (any timeout
wedges). The ring line `what=wedged-mode wanted=N mode=N` records the value at module init.
The open is admitted only from armed-idle with stage 5 passed, R passed or not
run, the guard written this session and nothing quiescing, once per boot. While
the window is `open`, 6, 99 and R are refused `EBUSY` (`reason=uapi-open`);
after a window began they stay refused while the gate still has opens, user
mappings or entries in flight (`reason=uapi-live`). A release while open is
allowed and freezes the gate (closes free BigSurf records only). A 1 Hz monitor
quarantines the session (`quarantined:8:<progress>`, rc `-1027`) when a non-wait
entry is in flight over 10 s or a wait over its deadline plus 5 s.

### D2 node transport (K2, PLAN section 5.2)

`glue/xnu/uapi/bsxe_devfs.cpp` keeps NullMoth's design (one cdevsw, clone
nodes: node minors 0-255, one open minor 256-65535 per `open()`, NullMoth-Xe
0014's free rule, the `irq_check` repair, counted as `irq-leaks`) and wraps every
entry point in the uAPI gate and an open-record reference:

- `glue/core/UapiGate`: modes closed/open/revoked/frozen; open is the only mode
  that admits open, ioctl, wait and mmap entries, close is always admitted (in
  frozen it frees BigSurf records only and never calls the driver); 256 in-flight
  slots `{thread, tid, kind, start, deadline, minor}` feed the monitor's
  `oldest()` (worst excess over 10 s, or over a wait's deadline + 5 s); `quiet()`
  = no open, no user mapping, nothing in flight.
- `glue/core/OpenTable`: 1024 records keyed by open minor; each holds a task
  reference (`task_reference` at open, `task_deallocate` at close), so identity
  is the task and a reused pid cannot alias a record; `ENFILE` when full; a
  close marks the record closing and waits for its in-flight entries.
- `glue/core/UapiFilter`: the section 5.2.3 allowlist in rule order, built by
  name from the vendored `drm.h`/`xe_drm.h`/`nmx_drm_uapi.h`
  (`glue/xnu/uapi/bsxe_uapi_lkpi.c`, `glue/include/bsxe_uapi_cmds.h`). Rule 1
  (`IOCPARM_LEN > 4096`, or a known number with another word) answers SYSFS
  GET/PUT (`ENOTTY`, addendum A-T1-1); PRIME and syncobj fd transfer
  `EOPNOTSUPP`; OBSERVATION `EACCES`; DEBUG_DUMP root only; anything else
  `ENOTTY`, the first 8 distinct words logged `ev=uapi-refused cmd= n=`. A wait's
  deadline comes from its arguments (syncobj absolute, user fence relative unless
  `ABSTIME`; `INT64_MAX` none) on the boot clock (`mach_absolute_time`, NullMoth's
  `ktime_get`). `ETIME` (101) and `ERESTART` are counted. 32-bit callers are
  refused at open (`EINVAL`); MUNMAP only from the opener's task (`EINVAL`).
- Page guard in `nmx_xnu_map_user`: every page must be outside BAR2 with the
  BAR2 bounds known (`bsxe_map_phys_check`) and a registered page of the
  NullMoth pool (`bsxe_page_owned`, E-D2-PAGEOWN; TTM's pages come from it);
  otherwise `EFAULT` and `umap-refused-bar2` / `umap-refused-foreign`.
- Nodes: drm-kmod creates each minor's node in `drm_minor_alloc`
  (`drm_sysfs_minor_alloc` → `drm_dev_alias` → `make_dev_s` →
  `nmx_xnu_devfs_make`) when xe creates its `drm_device`, i.e. at xe probe, not
  at `drm_dev_register`. The d2 transport therefore only records the node there
  and publishes it in `/dev` while the gate is open (`uapiNodesApply`), so
  `/dev/dri/renderD128` (0660 root:admin) and `card0` (0600 root:wheel, OD6;
  E-D2-NODEMODE) exist exactly while the window is open. Any other node is
  refused.
- Fork edits (profile d2 only, `#if BSXE_UAPI`): E-D2-CDEV-REF (`open_find`
  reference, close waits), E-D2-NODEMODE, E-D2-PAGEOWN,
  E-D2-BINDFLAGS (PREFETCH refused; DUMPABLE and UNMAP_ALL kept for ANV),
  E-D2-VMFLAGS (no fault-mode VM) and the counters E-D2-CNT-VM/BO/EXECQ/DEV/
  JOB/GUC/GT/SYNCOBJ/TTM/SA behind `bo-live`, `vm-live`, `execq-live`,
  `syncobj-live`, `xe-files-live`, `jobs-*`, `job-timeouts`, `wedged`,
  `gt-resets`, `engine-resets`, `engine-reset-failures`, `gt-reset-failures`, `ttm-pages-live`, `suballocs` and
  `suballoc-fences`
  (`glue/xnu/uapi/bsxe_uapi.cpp`). MAP_USERPTR is xe's own path (OD9's refusal
  was dropped for D3: WindowServer imports host memory through ANV); NullMoth
  pins the pages on the binding thread (`shim/nullmoth/override/xe/nmx_xe_hmm.c`)
  until xe frees the VMA. E-NMX-FICTITIOUS batches registry updates and
  reclaims page records after their final hold.
- ABI (section 5.2.6): `bsxe_uapi_abi_values[]` in the d2 object is the kernel
  view of every uAPI struct size, the offsets userland relies on and every
  command word; `audit-xe.py` T-UAPI-ABI compares it with the same table
  compiled for userland (`tests/uapi/abi_user.c`, x86_64) and with T1's
  `userspace/BigSurfXe/tests/abi_probe.c`.

Node lifetime and the second `drm_dev_unregister` (section 5.2.5). U's open
calls `drm_dev_register`, its close `drm_dev_unregister`; stage 6's
`xe_device_remove` still calls `drm_dev_unplug` (6.14 `xe_device.c:797`), which
calls `drm_dev_unregister` again (`vendor/drm-kmod/drivers/gpu/drm/drm_drv.c:488-498`).
The second call is a no-op on everything the first one undid, from source:

1. `dev->registered = false` (`drm_drv.c:1036`) is idempotent.
2. `drm_panic_unregister` is the empty inline (`drm_crtc_internal.h:328`;
   `CONFIG_DRM_PANIC` is in `config_off`), `drm_client_dev_unregister` too
   (`drm_client_event.h:15`; `CONFIG_DRM_CLIENT` off).
3. `DRIVER_MODESET` is not in xe's features (`xe_device.c:255-257`; display is
   never probed, E-DISP-1), so `drm_modeset_unregister_all` and
   `remove_compat_control_link` return at their feature check
   (`drm_drv.c:910`); xe has no `unload`.
4. `drm_minor_unregister` (`drm_drv.c:217-231`) returns when
   `!device_is_registered(minor->kdev)`. LinuxKPI's `device_is_registered` is
   `kdev->bsddev != NULL` (`linuxkpi/common/include/linux/device.h:496`) and the
   first call's `device_del` set `bsddev = NULL` (`device.h:559-570`), so the
   second call skips the `xa_store`, `device_del`, `dev_set_drvdata` and
   `drm_debugfs_unregister` (whose FreeBSD body, `drm_sysctl_cleanup`, is
   guarded by `dev->sysctl == NULL` anyway, `drm_sysctl_freebsd.c:155-160`).
5. `drm_debugfs_dev_fini` is the empty inline (`drm_internal.h:206`;
   `CONFIG_DEBUG_FS` off).
The nodes are not touched by either call: they belong to the minors and go with
`drm_minor_alloc_release` → `drm_dev_alias_free` at the drm device's final put
(`drm_drv.c:114-127`, stage 6's devres unwind). In D1 (never registered) the one
unplug call takes the same path with `bsddev` still set, which is what stage 6
has run on the Surface. The window never re-registers (one window per boot), so
`device_add` after `device_del` (with `bsddev == NULL`) cannot happen.

### D2 IOKit route for sandboxed callers (K3, PLAN section 5.3)

App Sandbox has no rule for `/dev/dri`; it imports `(system-graphics)`, which
allows `iokit-open-service` on registry class `IOAccelerator` and
`iokit-open-user-client` on connection `IOAccelerator` (macOS 27.0.1
`system.sb:225-233`; the 25G241 copy on the Surface is still to be read). K3
used that class; A-HW1-1 gave it up because OpenCore cannot inject an
IOAccelerator subclass (IOGraphicsFamily is not in the Boot KC), so whether a
sandboxed caller may open the IOService provider is open (HW1 decides). So:

- `glue/xnu/uapi/BigSurfXeAccel`: `BigSurfXeAccel : IOService` (A-HW1-1: K3's
  `IOAccelerator` base needs IOGraphicsFamily, which is not in the Boot KC, and
  OpenCore's vtable patching of the subclass failed in boot b12; userland
  matches the class name), no property of its own. U's open body
  attaches it under the service (`uapiAccelPrepare`, BigSurfXeU `accel` = 1 or a
  negative errno; not a U failure), the gate's Open registers it, revoke and
  freeze terminate it. Its `newUserClient` admits type `'BSXD'` only
  (`kIOReturnUnsupported`), 64-bit callers (`kIOReturnBadArgument`) in group
  admin or root (`kIOReturnNotPrivileged`), then makes one
  `IOAccelBigSurfXeDRMClient`, whose `start` opens `dri/renderD128` through
  `nmx_xnu_uc_open` (an OpenTable record for the calling task, the same gate,
  filter and counters as the device file).
- Selector 0 = one ioctl (addendum A-T1-8): scalar in = command word, struct
  in/out = `IOCPARM_LEN(cmd)` bytes by the word's direction, scalar out = errno
  (negative kernel codes such as `ERESTART` become `EINTR`), copied out only on
  errno 0; `IOCPARM_LEN > 4096` is `ENOTTY` (rule 1) without the argument being
  read; a shape that contradicts the word is `kIOReturnBadArgument`. Synchronous
  on the caller's thread, so nested user pointers are copied from the caller.
- Lifetime: the provider's termination revokes clients (`ENXIO`) but keeps their
  open records, like live fds of a removed node; `clientClose`/`clientDied`
  close once after calls in flight drain. Rules in `glue/core/DrmClientCore`
  (host suites `uapi-drm-client`, `-tsan`).
- ABI (25G241 KDK): IOService's vtable has 269 entries, IOUserClient's 303.
  `audit-xe.py` T-ABI-VTABLE compares the compiled probe subclasses with
  `__ZTV9IOService` / `__ZTV12IOUserClient`, T-ABI-STRUCT the
  `IOExternalMethodArguments` offsets with the kernel DWARF, T-ABI-OVERRIDE
  requires every overridden SDK virtual in `tests/abi/slots.json`.
- `Info.plist` declares only Boot KC libraries in every profile (build-xe.py
  copies one file). `audit-xe.py` T-BOOTKC fails a candidate that declares a
  library outside the Boot KC or imports any IOGraphicsFamily export.

Write N to run stages `highest+1..N`, stopping at the first failure; 99 aborts
from the current gate. Each stage has a watchdog (`thread_call`) that on
overrun **quarantines** instead of panicking: MSI source disabled, results
published with `-1008`, no teardown, guard kept, everything refused until
reboot. `xe.wdog_panic=1` in `debug.bigsurfxe_env` restores a panic. A scanout
check (pipe/plane registers, GGTT PTE hash, frame counter; BAR0 MMIO only, no
pipe CRC, no pixel read) runs after every stage.

Fork edits fixed for D0/D1: `probe_display=false`; stolen size 0 and no BAR2
ioremap; HuC/GSC firmware paths empty; GGTT reservations in
`xe_ggtt_init_early` plus a re-check before the initial clear; driver FLR
suppressed (and counted); `skip_guc_pc` with RC6 off and no max-frequency
request; power gating off unless `xe.pg=1`; `drm_dev_register` skipped; MSI
only (no INTx fallback); the LinuxKPI lost-wakeup fix. The single list is
`fork_edits.py`.

## Reporting

Kernel log lines (`IOLog`, at most 900 bytes):

```
BigSurfXe: v1 seq=<n> t_ms=<ms> stage=<0-8> ev=<event> rc=<int> [k=v ...] [dropped=<n>]
```

Events: `arm guard begin step gate end scanout wdog late irq-first handback
abort cfg-slow cfg-refused refused gfx0-busy`, and in profile `d2`
`uapi-open uapi-close uapi-overrun uapi-refused`. Keys are `[a-z][a-z0-9_.-]{0,31}`, values
`[A-Za-z0-9_.:/+-]`, hex lowercase `0x…`. Only `v1` lines are contract; xe and
drm messages share the ring unprefixed.

Sysctls (flat under `debug.`): `bigsurfxe_stage`, `_rc6`, `_running`,
`_progress`, `_state` (`armed-idle`, `running:<s>`, `gated:<s>`,
`failed:<s>:<rc>`, `quarantined:<s>:<progress>`, `guarded:<s>:<progress>`,
`released`, `released-held` = released by sleep/power before the handback, takes only 99;
`open` = the D2 window is open), `_results` (int32[8], index = stage, 7 = R; 0 not run, 1 pass,
negative failure; int32[9] with 8 = U in profile `d2`), `_summary` (`s1=1 s2=1 s3=-60 … r=0`, plus `u=` in `d2`),
`_wdog`, `_env`,
`_clear_guard`, `_log` (last 256 KiB). IORegistry on the service:
`BigSurfXeVersion`, `BigSurfXeState`, `BigSurfXeStage`, `BigSurfXeResults`,
one dictionary per stage (`BigSurfXeS1Shim` … `BigSurfXeS6Release`,
`BigSurfXeRc6`, each with `result`, `elapsed-ms`, `progress`, `wdog-s`,
`seq-begin`, `seq-end`, `cfg-reads`, `cfg-max-us`), `BigSurfXeScanout`,
`BigSurfXeIrq`, `BigSurfXeGuard` and `BigSurfXeCfg` (below). Profile `d2` adds
`debug.bigsurfxe_uapi` (RW 0/1), `debug.bigsurfxe_uapi_stats` (opaque
`struct bsxe::UapiStats` v3, 816 bytes, `glue/core/UapiStats.hpp`), the stage
dictionary `BigSurfXeU` and `BigSurfXeUapi` (the window's counters; republished
by the monitor when one changed). `crit-max-us`/`crit-over-1ms` (E-D2-CRIT,
timed only with `bigsurf-gpu-stats=1`, 0 otherwise) and
`lkpi-thread-records`/`lkpi-proc-records` (E-D2-THREC) count from shim start.
`tools/test-gpu-xe.py` holds the parser for all of these.

With an open render window, GPU power level 1 or higher, and a nonzero
`bigsurf-gpu-boost`, the optional boot argument `bigsurf-gpu-animation-boost=1`
selects animation hints as the sole trigger for raising GT0's minimum.
The root launchd sender in `userspace/animation-boost/` recognizes configured
shortcuts, Mission Control corners and Dock swipes in the console session. Build and
stage its executable, launcher and job with `make -C kexts/BigSurfXe/userspace/animation-boost install DESTDIR=/path/to/kit`.
With those files installed, launchd starts the job at boot. The launcher exits on
boots without the option. Input and Dock observation use the existing macOS
permissions. The sender logs the available observers and each action's source,
start and return times (uptime ns), and errno.

The sender writes integer 1 to `debug.bigsurfxe_animation_hint`. An accepted write
observed GT0 at RP0 within 4 ms. The event tap then forwards the original input.
Workspace launch and Dock Exposé callbacks arrive asynchronously. Their lead
relative to the first GPU submission must be measured on the installed OS.
One action holds the temporary minimum for 200 ms from the hint. Only another
action renews it. A failed restore is retried up to four attempts. The reported
boost remains outstanding until a restore succeeds or the GT enters fixed-clock fallback.

`debug.bigsurfxe_gpu_power` reports `animation-only`, `animation-hints`,
`last-hint-ns` and `last-rp0-ns`. The two timestamps are the start and confirming
actual-clock sample of the last accepted hint. Read `act` from `debug.bigsurfxe_gt_freq`
for the clock during the frame. Boots without the option use the late-wait trigger.

## Hazards (#36)

The boot framebuffer lives in stolen memory reached only through BAR2. While a
CPU draws through it, a PCI config read of 00:02.0 from another CPU can stall
40-600 ms with interrupts unserviceable and TLB-flush IPIs missed; the captured
path is the same `IOPCIDevice::configRead*` path the shim uses. Rules:

- Never CPU-access stolen memory or BAR2; BAR2 is sized, never mapped.
  Firmware scanout and `drivers/Display` ownership stay untouched.
- One config funnel (`glue/xnu/platform/bsxe_pci.cpp`): every 00:02.0 access is
  timed with interrupts enabled and counted; an access over 1 ms logs
  `ev=cfg-slow reg= width= rw= us= tag=` and enters a 32-entry slow ring.
  IOPCIDevice calls outside the funnel are timed with `BSXE_TIMED_PCI`.
- Static registers (header, BARs, `GMCH_CTRL`, capability headers, MSI control)
  are read at most once per boot; identity and BARs come from IORegistry
  properties and `getBus/Device/FunctionNumber`, not config reads. GGC is read
  through the BAR0 MMIO mirror.
- COMMAND guard: COMMAND is read once and cached; writes that only set bits
  already set are dropped; any write clearing Memory Space, I/O Space or Bus
  Master is **refused** (`ev=cfg-refused`), including LinuxKPI's
  `pci_disable_io` at teardown, which would cut WindowServer's BAR2 decode.
- After probe, the compiled xe set does no config access; suspend/resume,
  runtime PM, d3cold and SR-IOV paths are never invoked (the glue never joins
  the PM tree).
- `BigSurfXeCfg`: `reads`, `writes`, `cached`, `refused`, `over-1ms`, `max-us`,
  `buckets` (<10 µs, <100 µs, <1 ms, <10 ms, <100 ms, ≥100 ms), `slow` (up to
  32 `{reg,width,rw,us,stage,tag}`). A stage with `over-1ms > 0` still passes
  on its own checks, but the run is marked `cfg-slow` for #36.
- BAR0 MMIO blocks (GGTT scan, scanout checks, stage-6 scrub) are timed per
  4096 reads; whether they stall behind BAR2 traffic is not known.

Run conditions for every D1 stage (checked by `test-gpu-xe.py remote`): idle
desktop (`displaysleep 0`, `sleep 0`, screensaver idle 0, WindowServer below
5 % CPU over 5 s, no app launches, no touching the device); uptime ≥ 180 s
and `debug-gpus` `tgp` present (GPUWrangler's own config-reading pass is
over); `tlbto_us=0` kept in boot-args; no display change, sleep/wake,
`kextload`/`kmutil` or `ioreg -l` of GFX0 during a stage.

RAM scanout (#102): stage 2 reads the
`BigSurfRamScanout*` properties of the `BigSurfDisplayEarly` child of GFX0.
Without them (no nub, or a boot-arg refusal `refused-*`) `tlbto_us=0` is still
required and S2 is unchanged; with neither, stage 2 fails `-1030`
(`tlbto-guard=none`). A `redirected` nub with `Contract=1`, `PowerIdle`, a
yielded open, one lit plane on its RAM through system PTEs with its PAT index,
the same boot-arg window and `pat-xe-match=1` admits the boot without
`tlbto_us=0` (`tlbto-guard=ram`) and forces the full GGTT scan, so the GOP's
firmware entries stay ballooned through stage 6. Any other DisplayEarly state
or a failed cross-check is `-1030`; a held open stays `-1006`.
Runtime source switching (#103) may put the plane on `BigSurfRamScanoutAlias`
instead of `BigSurfRamScanoutGpu`. Stage 2 accepts either published binding;
the active binding must contain the scanout inside the same GGTT window and
retain the published RAM physical address and PAT index.

### D2 harness (H1, PLAN section 5.9)

A d2 kit is `prepare-xe-kit.py --profile d2` on a `build-xe.py --stage-profile d2`
build (the build.json must say `stage_profile: d2`, `uapi: true`; name, serial
and boot-args as in D1; the kit records the profile). The D2 steps run in the
boot in which D1 stages 1-5 passed, each into its own evidence directory:

1. `stage-xe.py push-userland build/bsxe-probe-NNN` copies the userland kit
   (`userspace/BigSurfXe/bundle/build.py`: x86_64 `bsxe-xe`, `bsxe-vk`, B1's
   libdrm and ANV, the ICD manifest and `BigSurfXeProbe.app`) to
   `~/bigsurf-xe/<kit id>/` over ssh, verifies every SHA-256 and installs
   nothing; an id already present with other contents is refused.
2. `test-gpu-xe.py remote --uapi open` takes the D1 run conditions plus
   `RUN-D1-STAGE5-PASSED` and `RUN-KIT-PROFILE-D2` (admission rows, which
   `--force-precheck` cannot override), writes `debug.bigsurfxe_uapi=1`, polls
   until `open`, and records `debug.bigsurfxe_uapi_stats`, `/dev/dri`,
   `ioreg -a -r -c BigSurfXeAccel -d 2` and `window.json` (the boot's baseline).
3. `test-gpu-xe.py uapi --test xe|vk --window <open dir> --userland <kit>
   [--sandboxed] [--rounds R] [--kill-after S] -- ARGS` runs one tool from the
   pushed kit with a clean environment, streams the kernel log during the run,
   reads the counters before and after (waiting until the gate is quiet) and
   applies the leak rule: every `*-live` counter except `ttm-pages-live` and
   `page-pool-live` back at its window-open value (A-K2-7), pools and
   `malloc-inuse` identical after rounds 2..R when R >= 3, `lkpi-proc-records`
   growth <= processes and `lkpi-thread-records` <= 64 per process, no growth of
   `job-timeouts wedged gt-resets irq-leaks crit-over-1ms umap-refused-*`, jobs
   done = jobs submitted. `--sandboxed` runs `BigSurfXeProbe.app`, whose
   wrapper (the only entitled executable: `com.apple.security.app-sandbox`, no
   hardened runtime) execs the tool inside App Sandbox; the harness requires the
   wrapper's sandbox_check and container HOME, the container directory and the
   signed entitlements on the Surface.
4. `test-gpu-xe.py remote --uapi close --window <open dir>` writes
   `debug.bigsurfxe_uapi=0` and checks the gate quiet, nodes and accelerator
   gone, the window-long leak rule, `crit-over-1ms` and BigSurfXeCfg reads
   unchanged over the window, then `remote --stage 6` hands back as in D1.

## Layout

| Path | Contents |
| --- | --- |
| `Info.plist` | identity, matching and libraries above |
| `vendor/` | pristine Linux 6.14 xe, drm-kmod DRM/TTM/scheduler/dma-buf, FreeBSD LinuxKPI and headers |
| `shim/nullmoth/` | NullMoth `d96eaca` xkpi with NullMoth-Xe patches 0001-0050 applied |
| `fork_edits.py` | the anchored build-time edit list (data) |
| `provenance.tsv`, `NOTICE`, `LICENSES/` | origin, hash and licence per vendored file; upstream notices and texts |
| `firmware/` | `firmware.lock` (name, size, SHA-256 of `xe/lnl_guc_70.bin`) and `LICENSE.xe`; no blob |
| `glue/include/` | `bsxe_hooks.h` (C ABI between fork edits and glue), `bsxe_xe_compat.h`, `bsxe_build_compat.h` |
| `glue/xe/` | module params/init and the GGTT/PAT/FLR/power-gate hooks, compiled with xe |
| `glue/core/` | freestanding C++17 (no exceptions, RTTI, STL or `new`): stage machine, watchdog, log line, results, balloon planner, scanout comparator, DMAR/DMA policy, SHA-256, firmware table, config stats |
| `glue/xnu/` | `service/` (IOService, sysctls, worker, guard), `platform/` (PCI funnel, DMA, firmware lookup), `probe/` (D1), `uapi/` (D2 node transport, profile d2 only) |
| `glue/stages/`, `glue/selftest/` | D1 stage bodies; stage-1 self-test cases |
| `build-config.json`, `dependencies.lock`, `target-profile.json`, `kpi-allow.txt` | units, defines and warnings; MacKernelSDK pin; 25G241 KDK profile; allowed undefined symbols |
| `tests/` | host suites (`*/suites.json`), golden log, ABI probe |

C symbols use the `bsxe_` prefix; C++ lives in namespace `bsxe`. Kext C++ is
`gnu++17`, host tests `-std=c++17`.

## Build and offline checks

Toolchain: Xcode 27.2, SDK 27.2, clang 21, the pinned MacKernelSDK and the
hash-checked 25G241 KDK. The build clears `SDKROOT`, copies `vendor/`,
`shim/` and `glue/` into `<output>/src` keeping kext-relative paths, applies
the fork edits there, generates the WA tables, embeds the GuC blob from
`refs/linux-firmware` after the hash check, compiles the glue with `-Werror`
and 0 warnings (vendored units' warnings are counted per file and flag in
`build.json`, T-WARN-VENDORED, and explained in `build-config.json`
`vendored_warning_notes`), links `ld -r` then the kext, and writes `build.json` (`candidate_only: true`,
`hardware_qualified: false`). Output paths must be new. It never loads, signs
or installs.

```sh
python3 -I tools/vendor-xe.py verify
python3 -I tools/fork-xe.py check --work <work tree>
python3 -I tools/preflight-xe.py inputs \
  --developer-dir /Applications/Xcode.app/Contents/Developer \
  --deps build/typecover-deps --kdk build/kdk-25G241-expanded/KDK.pkg/Payload
python3 -I tools/build-xe.py \
  --developer-dir /Applications/Xcode.app/Contents/Developer \
  --deps build/typecover-deps --kdk build/kdk-25G241-expanded/KDK.pkg/Payload \
  --output build/xe-NNN
python3 -I tools/test-xe.py
python3 -I tools/test-gpu-xe.py host --output build/xe-host-NNN
python3 -I tools/test-gpu-xe.py host --with-build --output build/xe-host-NNN
```

`test-gpu-xe.py host` runs, in order and into one evidence directory:
preflight (`verify_inputs`, `check_firmware`), `vendor-xe verify` twice
(T-PROV; same result and an unchanged tree), `fork-xe apply` then `check` on a
scratch copy of `vendor/` and `shim/` (T-FORK presence by edit id), with
`--with-build` two builds into fresh directories (T-REPRO: identical binary and
input digest) followed by `audit_dependencies` (T-NOREFS, T-GPL, T-CONFIG),
`audit_candidate` (T-KPI, T-ALLOW, T-SHADOW, T-PLIST, T-CLOSURE),
`audit_abi` (T-ABI, T-ABI-COVER, UUID) and `audit_evidence` (T-FORK-OBJ, T-FW),
then every `tests/*/suites.json` suite under ASan/UBSan or TSan (sources
relative to this directory, run with `BSXE_TESTS_DIR=<this dir>/tests`) and every
`tools/tests/test_*xe*.py`. It writes `report.json`, `summary.json` and
`summary.txt` with the source hashes, per-step stdout/stderr and the D0
acceptance table. `vendor-xe populate` also runs twice into a scratch copy and
must reproduce the committed tree, and `tests/selftest/run_host.py` (the
fork-applied lost-wakeup, RCU and taskqueue variants plus controls) counts as a
host suite. The audits are re-run on the first build with build-xe's own arguments.
A tool or input that does not exist yet is reported `missing` and a skipped
test `skipped`/`partial`, never a pass; the run passes when nothing that ran
failed and the sources did not change during it. D0 is accepted only by a
`--with-build` run in which every check passes, no step fails, no source
changes during the run, and there is no Surface step.

Not host-testable, and stated in the report's limitations: the lost-wakeup fix
under FreeBSD sleepqueues, and any IOKit, MMIO, DMA, GuC, interrupt or
config-space behaviour.

## Provenance policy

- `refs/` is reading material: nothing in it is built, run or imported, and
  Python that reads it runs with `python3 -I`. Files are copied into `vendor/`
  and `shim/` with their origin, commit and hash in `provenance.tsv`; to change
  a version, edit `refs.lock` (`ref` and `commit` together) and re-run
  `vendor-xe.py populate`.
- Vendored copies are never edited in the repository. Every change is an
  anchored entry in `fork_edits.py` with an asserted count, applied at build
  time to the work copy and marked `/* BigSurf <id>: … */`. Where a NullMoth XNU
  file needs a rewrite (`nmx_pci.cpp`, `nmx_dma.cpp`), a BigSurf file in
  `glue/xnu/platform/` replaces it whole and keeps its notice header; the
  pristine copy stays vendored and is not compiled.
- Compile fixes go into `glue/include/bsxe_build_compat.h` or a new fork edit,
  never into `vendor/` or `shim/`.
- The GuC firmware is not committed; only its lock and licence are. Source only,
  personal use: no binaries are distributed, so upstream terms reduce to keeping
  the notices in `NOTICE` and `LICENSES/` and on each file.
