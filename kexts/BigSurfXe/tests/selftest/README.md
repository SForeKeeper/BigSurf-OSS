# Stage-1 shim self-test: host harness

The stage-1 self-test (PLAN.md X11) lives in `glue/selftest/`. It is linked into the kext and runs from stage 1
only (`BigSurfXe::runStage1`, after `nmx_port_start`). This directory builds the cases that can run on a Mac
against shim code compiled for the host, and runs them.

```
python3 -I kexts/BigSurfXe/tests/selftest/run_host.py --output <new dir>   # every variant and check below
python3 -I tools/test-gpu-xe.py host --output <new dir>                    # picks up suites.json
```

## Layout

| Path | Role |
|---|---|
| `glue/selftest/bsxe_selftest.h` | C ABI: records, `bsxe_selftest_run`, inventory, pair/key formatting |
| `glue/selftest/bsxe_port.h` | the cases' port (threads, clock, sleep, CPU, migration, emit, alloc) |
| `glue/selftest/bsxe_st_case.h` | case table (run order, class, required, host or device) |
| `glue/selftest/bsxe_st_{pm,sched,rcu,taskq}.c` | cases built in both places |
| `glue/selftest/bsxe_st_{mem,async}.c` | device-only cases |
| `glue/selftest/bsxe_port_kern.c` | kernel port (LinuxKPI kthreads, ktime, msleep, `bsxe_log_v1`) |
| `host/kenv_*.c` | wrappers that compile one vendored shim file or case file, unchanged, against `host/kinclude/` |
| `host/kinclude/` | host fake of the kernel headers. `hostkpi.h` holds every definition. Three real LinuxKPI headers and NullMoth's `machine/atomic.h` are passed through |
| `host/hostkpi_k.c`, `host/host_os.{h,c}` | fake kernel symbols built on pthreads. XNU event waits follow the rule that a thread asserted before it blocks never misses its wakeup. XNU kernel threads (`kernel_thread_start`) are detached pthreads. `printf` counts each format and how often it ran inside a critical section or pinned section |
| `host/bsxe_port_host.c`, `host/bsxe_st_host_main.cpp` | host port and driver. Each record is built with X3's `LogLine`, and the result is printed as JSON |
| `host/kobject/` | A57 kobject unwind test: `kobject_unwind.c` compiles the real `linux_kobject.c` and `linux/sysfs.h` against `stubs/kobj_env.h` (a sysctl tree fake that counts each oid free) |
| `suites.json` | the pristine-schedule control (TSan and ASan/UBSan) in X3's suite format |
| `run_host.py` | full harness: fork-edited variants, both negative controls, the checks listed below |

## What runs on the host

Unchanged shim code: FreeBSD `linux_schedule.c` (pristine, and with E-LKPI-1 from a `fork-xe.py apply` work
copy), NullMoth `bsdcompat/src/nmx_sleep.c` (sleepqueue/msleep/cv on XNU event waits), NullMoth
`bsdcompat/src/nmx_task.c` (callouts and taskqueues on XNU kernel threads; post-series, and with E-NMX-TQEXIT and
E-NMX-TQBUSY from the work copy), NullMoth `override/src/linux_rcu.c` (post-series, and with E-NMX-41 and
E-NMX-RCUPR from the work copy), FreeBSD `ck_epoch.c`, the real LinuxKPI `rcupdate.h`, `srcu.h`, `pm_runtime.h`
and NullMoth `machine/atomic.h`. `call_rcu` runs on a real `nmx_task.c` queue, `linux_irq_work_tq`, created as
`linux_work.c` creates it (one thread).

| Variant (run_host.py) | Subjects | Expected |
|---|---|---|
| forked-tsan, forked-asan | fork-edited `linux_schedule.c`, `linux_rcu.c`, `nmx_task.c` | all 15 host subtests pass (#109 added `g2h-fence-wait`); no unlock report of `linux_rcu.c` is printed while pinned, and the migration report is printed (X11-CONSOLE-PINNED) |
| sched-control-tsan | pristine `linux_schedule.c` | `sched-window-woken` fails with rc -1 (`slept-ms` reaches the 300 ms timeout); the rest pass |
| both `suites.json` entries | pristine `linux_schedule.c`, `linux_rcu.c` and `nmx_task.c` | `sched-window-woken` fails with rc -1 and `taskq-drain-busy` with rc -4; the rest pass |
| rcu-control-asan | `linux_rcu.c` whose unlock uses the current CPU's record (FreeBSD's code, before NullMoth-Xe 0040) | `rcu-srcu-migrate` fails with rc -2 (`synchronize_srcu` stuck); the rest pass |
| taskq-control-tsan | the work copy's `nmx_task.c` with E-NMX-TQBUSY undone (one `tq_running` per queue) | `taskq-drain-busy` fails with rc -4 (`busy=0 cancel=0 a-done-at-drain=0`); the rest pass |
| rcupr-control-asan | the work copy's `linux_rcu.c` with E-NMX-RCUPR undone | every subtest passes, and the migration report is printed while pinned (X11-CONSOLE-PINNED) |
| kobject-forked-asan | the work copy's `linux_kobject.c` and `linux/sysfs.h` (E-LKPI-KOBJ-REF, E-LKPI-SYSFS-OID) | xe's gt0/engines/<class>/.defaults tree unwound in xe's devm order: each oid freed once, every kobject released once; add-fail, never-added (cdev), kset-child and freq-throttle (#109: freq0 with the named group throttle) pass |
| kobject-control-asan | pristine `linux_kobject.c` and `linux/sysfs.h` | `engines-unwind` (4 double frees, the stage 6 panic) and `add-fail` (oid removed twice) fail; the rest pass |

The controls of the two X11R3 fork edits are made by undoing that one edit's rows in the work copy
(X11-TASKQ-CONTROL-MUTATION, X11-RCUPR-CONTROL-MUTATION check that every row was found).

Other checks: X11-FIDELITY, X11-INCLUDES, X11-PM-FIRST-ON-AUDIT, X11-V1-PARSE and X11-TREE-UNCHANGED.

- X11-FIDELITY: the real header lines whose behaviour the fake copies still read that way.
- X11-INCLUDES: the `.d` files of every variant are checked. The only vendored headers they may contain are the
  pass-through headers and ck.
- X11-PM-FIRST-ON-AUDIT: `glue/xnu` contains no `registerPowerDriver`, `joinPMtree` or `nmx_port_power` call.
- X11-V1-PARSE: every record line passes `tools/test-gpu-xe.py`'s v1 parser.
- X11-TREE-UNCHANGED: the harness's inputs are the same before and after the run.

The host fake keeps three XNU properties the subjects depend on:

1. A wakeup is never lost once a thread has asserted its wait.
2. `sched_pin` cannot pin a thread, so a sleeping reader may resume on another CPU.
3. Two threads never share a CPU number while one of them holds a spin lock.

The third point matters because `nmx_sleep.c` keeps the pending sleep in a per-CPU slot. The host gives every
thread its own virtual CPU, and a migration moves the thread to a fresh one.

TSan: races are suppressed only where one side is a ConcurrencyKit `ck_pr_md_*` load or store. These are volatile
accesses ordered by explicit fences, which TSan cannot model. The host builds ck with `CK_USE_CC_BUILTINS=1`. The
kext uses the x86_64 inline assembly.

## What runs only on the device, and why

| Subtest | Why not on the host |
|---|---|
| clock-jiffies | `jiffies`/`ktime` come from NullMoth's XNU clock (`nmx_time.c`, `mach_absolute_time`). A host fake would only test itself |
| kmalloc-align, drmm-free-type | the subject is NullMoth `nmx_malloc.c`. It defines `malloc`/`free`/`realloc` (FreeBSD malloc(9)) over `IOMalloc`/`IOMallocAligned`, and those names would replace libc's in a host process, sanitizer runtimes included. A21 is confirmed from source: `free()` reads the size and type from its own header or big-block record and uses the type argument only in a panic message. The device case proves it, including the contigmalloc (> one page) path |
| vmap-multi-run, vmap-wc-multi-run | the subject is `nmx_xnu_map_pages` (NullMoth-Xe 0012: one IOMemoryDescriptor per physical run plus IOMultiMemoryDescriptor) and `pmap_kextract`/`pmap_find_phys`. Both are IOKit/pmap |
| wc-page-attr | the subject is the NullMoth page pool (`nmx_page.c`): page records, `nmx_kva_to_page`, the clflush in `pmap_invalidate_cache_range`, and NullMoth-Xe 0033/0034 in `highmem.h`/`page.h`. Its pages come from the XNU page pool |
| workqueue, delayed-work, completion, timer | FreeBSD `linux_work.c` and NullMoth `linux_compat.c` run on NullMoth `nmx_task.c`/callouts (XNU `thread_call`). `linux_compat.c` alone pulls in most of LinuxKPI |
| taskq-cancel-busy | `cancel_work_sync`/`flush_work` on `system_wq` need `linux_work.c` and the rest of LinuxKPI (as above). The host runs the same contract one layer down: `taskq-drain-busy` calls the `taskqueue_cancel`/`taskqueue_poll_is_busy`/`taskqueue_drain` sequence `linux_work.c` uses (checked by X11-FIDELITY) on the real `nmx_task.c` |
| g2h-fence-wait (host part) | xe's G2H wait (#109) on the device uses `alloc_ordered_workqueue`, `flush_work` and a LinuxKPI `mutex` (sx). The host runs the same case with the `taskqueue_poll_is_busy`/`taskqueue_drain` body of `linux_flush_work` on the real `nmx_task.c`, an `mtx`, and `wait_event_timeout` as LinuxKPI's macro text (X11-FIDELITY) over the real `linux_schedule.c` |
| dma-fence | drm-kmod `dma-fence.c` needs the full LinuxKPI header set (kref, trace stubs, RCU, waits). Faking it would test the fake |
| printk-pe (informational, req=0) | the subject is the shim's kernel `snprintf` (NullMoth-Xe 0030: no `%pV`). The host libc formatter is a different function |

The kernel-target compile of every `glue/selftest/*.c` file is done by `tools/build-xe.py` (group `selftest`,
glue warnings with `-Werror`). T-SELFTEST-BUILD is that compile plus the link. Execution happens in D1 stage 1.
The device cases' failure codes are listed at the top of each case file.

## Limits

- Whether a Surface CPU actually migrates a reader is up to XNU. `rcu-srcu-migrate` reports skipped
  (`why=no-migration`) when the reader resumes on the CPU where it locked.
- Inside an RCU or SRCU read section, NullMoth's `sched_pin` keeps interrupts off. `rcu-gp-waits` starts its
  grace-period helper before the reader and lets the reader release it from inside the section, so the reader
  holds interrupts off for at most `READER_HOLD_MAX_MS` (5 ms) + 2 ms and never waits for the case thread; a
  helper that did not start in time is retried with fresh threads (`tries`, up to 3, then rc -8).
  `rcu-srcu-migrate` sleeps inside a sleepable section with interrupts off, as NullMoth's xe does; the host
  cannot model interrupts, so these bounds are checked only by reading the code (X11R2 evidence).
- The host has no interrupts. X11-CONSOLE-PINNED models XNU's rule (no console output with interrupts off;
  RELEASE drops the line, DEVELOPMENT panics) by counting `printf` calls made while the calling thread is inside
  `critical_enter` or `sched_pin`, which is where NullMoth's `nmx_critical_enter` turns interrupts off. Only the
  two `linux_rcu_read_unlock` reports are checked. Other shim prints inside critical sections, such as
  `nmx_rcu_report_stall` after a 2 s grace period, are listed in the details and not checked. A print after
  `sched_unpin` still runs with interrupts off when the caller holds another pin (for example a spin lock).
- `taskq-drain-busy` needs B to start on the queue's second thread while A runs. On the host and on XNU a
  two-thread queue always has that thread idle, so rc -3 means the queue lost a thread.
- `taskq-cancel-busy` (device) skips with `why=b-after-a` when A's 50 ms sleep ended before B finished.
- Host deadlines for grace periods and the reader's wait are 5 s instead of 1 s and 5 ms (`kenv_st_rcu.c`), so
  a loaded build machine cannot starve a sanitizer thread into a false failure. One such false failure was seen before the change.
