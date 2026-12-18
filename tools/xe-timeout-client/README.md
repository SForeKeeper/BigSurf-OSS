# Bounded xe timeout client (#699 / #728)

**Not run on the Surface during implementation.** Host validation is compilation
and production argument/capture-guard tests only, not hardware acceptance.

## Build and host checks

On the development Mac, from the repository root:

```sh
make -C tools/xe-timeout-client OUT=/tmp/xe-timeout-client
python3 -I tools/tests/test_xe_timeout_client.py
file /tmp/xe-timeout-client
/tmp/xe-timeout-client --help
```

The Makefile cross-builds a standalone x86_64 Mach-O C executable and links the
existing `bsxe_io.h`, `io_fd.c`, `io_iokit.c` transport implementations against
the repository uAPI headers. It tries renderD128, then IOKit. No reference source
is compiled. There are no queue counts, job counts, loops of submissions, or
other workload options. Exactly one of `--wait` and `--die` is required.

* `--wait`: submit once, poll `DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN`, exit 0 only
  after it is nonzero. Setup/ioctl errors exit 1; invalid arguments exit 2.
* `--die`: submit once, print identity and flush it, delay approximately one
  second, then `_exit(0)` without explicit queue/VM/transport cleanup. Kernel
  file release still runs: this is the dead-owner/pending-job case, not BAN
  verification. A submission is not proof that the GPU has started the batch.
* A 30-second real-time SIGALRM deadline is armed before capture inspection and
  device open, remains armed through setup and transport close, and uses
  `_exit(124)`. No unbind/fence drain can consume another timeout. As with any
  user process, scheduling or an uninterruptible kernel hang cannot be bounded
  by a userspace alarm; that is a kernel failure to collect, not an extra wait.

Before opening the device, and immediately before EXEC, the client requires
`debug.bigsurfxe_tdr_capture` to be readable and **exactly one NUL byte**. Missing
sysctl, truncated/failed read, zero-byte reply, whitespace and existing evidence
all refuse submission. It never clears a capture. The driver also returns an
empty string while a capture is in flight, so run without another timeout test
or GPU test in parallel; this interface is not a capture reservation.

## Risk and placement

Run **at the end of an otherwise planned Surface run**, after other acceptance
work and evidence collection. GT reset bans every user queue with a started,
incomplete job at that moment (`guc_exec_queue_stop`); a live desktop
WindowServer may lose a frame or abort. The arbitration-enabled preemptible
batch normally gets banned without a GT reset. Do not run desktop workloads in
parallel. Do not run this as a host test or add repeat/confirmation boots.

The client owns one VM, one render exec queue, one BO, and exactly one EXEC with
a self-looping batch. VM binding uses the VM's default bind queue; the client
does not create a second exec queue. The batch repeatedly stores a marker,
executes MI_ARB_CHECK, passes 128 NOOPs, and jumps to its own PPGTT address.

## Surface procedure (instructions only; not executed)

Use the existing Surface operator/lease and evidence-collection workflow. Copy
the executable to the Surface using that workflow; the Surface has no developer
tools. Choose the needed mode, not both in a boot solely for completeness.

1. Before invocation, archive these readings into the run evidence directory:
   * `sysctl -b debug.bigsurfxe_tdr_capture` (preserve the exact bytes);
   * `sysctl -b debug.bigsurfxe_first_tdr`;
   * `sysctl -b debug.bigsurfxe_uapi_stats` (live binary counters);
   * `sysctl -b debug.bigsurfxe_log` and the normal BigSurfXe registry snapshot.
   Read-only sysctls may be read through the normal root-script operator if
   permissions require it. No automatic clear is permitted. If a capture is
   nonempty, preserve it and stop this procedure.
2. `first_tdr` must be empty for a fresh client identity match there: it retains
   the **first timeout of the boot** and has no reset accessor. If stale, defer
   that acceptance to the next already-planned boot, rather than reset/reboot
   just for this test or pretend the stale line names this client.
   `tdr-capture seq=1` is expected only for the first retained capture of the
   boot with no earlier timeout. Clearing a COMPLETE capture releases it but
   resets neither sequence nor `first_tdr`. Never clear old evidence to obtain
   an apparently fresh baseline.
3. At the end of the run invoke the copied executable with exactly one mode,
   saving stdout, stderr and exit status. For example, choosing timeout capture:
   `./xe-timeout-client --wait >client.txt 2>client.err`.
   Or, for the dead owner case, use `--die` instead.
4. Collect the same sysctls and normal kernel/registry evidence afterward.
   For `--die`, collect after the normal timeout interval, with the operator's
   bounded background wait rather than running another GPU job or polling
   indefinitely. Preserve existing run logs and new evidence even on failure.
   Decode the binary counter snapshots on the development Mac with the existing
   `parse_uapi_stats` in `tools/test-gpu-xe.py`; it supports version/size checks.
   Use after-minus-before for counters, not absolute counts. `job-timeouts`
   and `gt-resets` are cumulative module-lifetime `gXe` atomics in
   `glue/xnu/uapi/bsxe_uapi.cpp`; reading stats or reopening the uAPI window does
   not reset them. Compare within the same boot/module instance, without a
   reload or reboot between snapshots; keep the uAPI session unchanged. Neither
   stats reads nor window changes reset capture sequence or `first_tdr`. The live sysctl is
   preferred over the registry dictionary (which may lag by up to 1.5 seconds).

### Identity and expected readings

The client prints its actual `pid`, kernel `comm` (proc_name), and CREATE's
`eq-id`. This is a per-file queue id, **not a GuC id**. There is no current live
user queue GuC-id ioctl. Do not guess one or equate these independent ids.
Match `pid` plus `eq-id` to the fresh `debug.bigsurfxe_first_tdr` line and take
its real `guc-id` from there. `comm` is supporting evidence, not the unique key.
With an empty `first_tdr` baseline, a different owner afterward is failure of
this client's first-timeout attribution. The capture also carries owner fields.

`job-timeouts` counts invocations of `guc_exec_queue_timedout_job` (fork edit
E-D2-CNT-GUC, at its first line), not jobs, so one job adds several:

* a re-arm (`verdict=rearm`) each time the timer fires before the context has run
  `job_timeout_ms` of GPU time (`check_timeout` reads the context timestamp; a
  preemptible spinner time-sliced with WindowServer on rcs0 needs more than one
  5 s period);
* the ban (`verdict=ban`), whose cleanup (`xe_guc_exec_queue_trigger_cleanup`)
  calls `drm_sched_tdr_queue_imm`, which sets the scheduler's timeout to 0; every
  following re-arm (`drm_sched_job_timedout` puts the job back on the pending
  list and starts the timer) then runs at once: another ban invocation, then
  invocations that return at the top because the job's fence is already signalled
  (counted, no ring line), until `free_job` takes the job off the pending list.

How many of the last kind run is a race with `free_job`, so the delta is at least 1
and otherwise not fixed. In one recorded timeout run, `--wait`
added 5 (ring: rearm at t_ms 860345, ban, ban at 865347, plus two silent
signalled-fence returns), `--die` 3 (the killed queue's cleanup TDR and its
immediate re-runs). A delta that keeps growing between samples is the #677 loop,
not this.

For `--wait` (#699 timeout and #728 capture):

* Exit 0 means BAN became nonzero. The fresh first_tdr must name this pid/eq-id.
* `job-timeouts` delta >= 1 and unchanged in the next sample; `gt-resets` delta <= 1 (normally zero).
  The ring shows this guc-id's `what=job-timeout-verdict` lines: zero or more `verdict=rearm`, then `verdict=ban`.
* No repeating `GT0: trying reset`, no `ev=uapi-overrun`, no quarantine in the
  run's kernel/ring and registry evidence.
* Capture owner and real `guc-id` match the first_tdr client; `seq=1` only under
  the boot-first prerequisite above. With another valid sequence, attribute by
  owner/GuC id instead of requiring a reset-to-one sequence.
* `batch where=bo` should have `read=0` and `words=64` followed by 64 dwords.
  `where=ring` should have `words=64` and 64 dwords; the current formatter does
  **not** print `read=` for a ring capture (copied directly in phase 1).
  An error, missing data, or another location is not the requested capture
  result. BAN can precede asynchronous BO capture completion: the operator may
  wait boundedly for the matching capture, never clear it to retry.

For `--die` (#699 dead owner):

* Exit 0 means the one-second `_exit` path ran, not that BAN was observed.
  Kernel file release kills its queue; the killed-queue timeout path may skip
  #728 capture deliberately, so do not require a capture in this mode.
* Attribute any timeout through fresh first_tdr pid/eq-id and its real GuC id;
  if no timeout occurs, record that observation rather than invent a mapping.
* Where the pending-job timeout occurs, expect `job-timeouts` delta >= 1, unchanged
  in the next sample, and `gt-resets` delta <= 1. No repeating reset, uAPI overrun or quarantine.
  Record successful owner release from the normal live queue/file counters;
  an early file close can cancel work before a timeout, which needs separate
  interpretation rather than being called the --wait capture result.

Do not request physical confirmation, extra boots or recovery merely to restore
a desktop after this end-of-run test. Hardware acceptance remains outstanding.

## Source basis

* `refs/linux/drivers/gpu/drm/i915/selftests/igt_spinner.c`,
  `igt_spinner_create_request` (lines 163–197): marker store, supplied
  arbitration command, 128 NOOPs and Gen8 PPGTT BBS back to the start.
  `refs/linux/drivers/gpu/drm/i915/gt/intel_gpu_commands.h` defines the opcodes;
  MI_ARB_CHECK provides the arbitration/preemption opportunity.
* `userspace/BigSurfXe/xetool/bsxe_xe.c`, `store_once`: BO sizing, UC PAT 3,
  owned VM, bind syncobj, render queue and EXEC setup. This client feeds the bind
  syncobj into EXEC rather than performing a blocking bind fence wait.
* `kexts/BigSurfXe/vendor/linux-6.14/drivers/gpu/drm/xe/xe_exec_queue.c`:
  CREATE's per-file xa allocation at 654–658, BAN lookup at 669–696.
  `xe_guc_submit.c`, `alloc_guc_id` at 321–340: independent real GuC allocator;
  `guc_exec_queue_stop` at 1677–1727: reset collateral bans.
* `kexts/BigSurfXe/glue/xe/bsxe_tdr.c`: owner pid/eq-id and `q->guc->id`
  in timeout records, boot-first retention. `bsxe_tdr_capture.c`: killed queue
  skip, two-phase capture, retained sequence, clear and BO/ring formatting.
  `glue/xnu/service/ServiceSysctl.cpp` returns `n+1` capture bytes.
* Counter names/layout and lifetime: `glue/core/UapiStats.hpp`,
  `glue/xnu/service/BigSurfXe.cpp`; live read in `ServiceSysctl.cpp`.
