# Mixed-window lifecycle exercise

Run this on the Surface console user’s account under a previously acquired Surface lease. It needs the installed BigSurfGUI agent and its existing accessibility grant, the installed display helper, AC power, one built-in display, an unlocked desktop and the Xcode command-line tools. The launcher builds and signs its small AppKit helper in a fresh run directory. The Aqua job survives an SSH disconnect.

From the on-device repository, with the holder already granted this test, create a new directory for the run. Use the boot UUID and WindowServer PID verified for the visit.

```sh
RUN=/Users/Shared/bigsurf-1031-long/run-unique
python3 -I tools/window-churn/manage.py start "$RUN" \
  --lease-holder "$HOLDER" --boot "$BOOT" --windowserver-pid "$WS_PID"
python3 -I tools/window-churn/manage.py status "$RUN"
```

The default is 3,600 seconds of seeded input and 300 seconds of quiet tail. Supply `--duration-seconds 3720 --tail-seconds 180` to exercise the recurring scene again after a full hour. Change `--seed` to select another action sequence. Roughly every five minutes the driver activates TextEdit, Preview and Chess, then varies overlap, size, foreground, window count and app lifetime. It tries Calculator, Dictionary and Maps as available. The log records any substitutions. Pre-existing or reused PIDs remain outside its ownership. Documents are disposable copies under `$RUN/documents/`. The runner closes or quits owned processes normally, restores the original foreground process if its identity still matches, and removes its capped display-awake assertion at exit.

Use `python3 -I tools/window-churn/manage.py cancel "$RUN"` to request cooperative cancellation. Keep the lease through cleanup. Verify its holder before releasing it via the project lease tool. The workload will also stop if the lease, boot, WindowServer PID, unlocked console, power source, or single-display condition changes.

## Output

`run.json` holds the unpredictable nonce, seed, lease record, boot UUID, WindowServer PID, active/tail durations and unique launchd job label. `state.json` carries current phase, five-minute cycle and monotonic start, deadline and stop ticks. `initial.json` and `owned.json` record the safety boundary. The private `workload.jsonl` contains per-attempt ticks, phase, PID and window evidence, including successful focus readbacks and refused actions. `basic-telemetry.jsonl` joins the same uptime clock to 30-second WindowServer CPU, cumulative CPU time, resident KiB and Xe live BO, BO bytes, TTM pages and nmxpage bytes. Each missing reading records its error independently.

```sh
python3 -I tools/window-churn/summary.py "$RUN" --confirmed-jsonl "$RUN/confirmed-actions.jsonl" > "$RUN/transitions.json"
```

The reducer counts focus swaps only when both PIDs are known and differ. Each new, closed or cycled window needs a changed window ID or order. Movement needs a changed frame, and quit needs process disappearance. Review per-minute coverage, largest gap, per-app/phase counts and the actual matched tuples alongside the programmed duration.

## WindowServer frame reports

For a measurement that needs frame reports, boot with `bigsurf-gpu-stats=1` and pass `--require-frame-reports` to `manage.py start`. The launcher checks the actual running arguments before preparing the job and records `gpu_stats_armed` in run.json. The everyday profile supports the same real window activity and basic CPU/memory readings. See the [boot profile commands](../../docs/on-device.md#everyday-and-measurement-boot-arguments) for enabling GPU statistics and restoring the live configuration.

The ordinary sampler follows the current WindowServer PID in /tmp/nvmtl.log from its starting offset through rotation and saves completed #428 and #1031 lines in windowserver.jsonl. Retrieve the per-window import mean, maximum and slowest encode from the ten-second renderer reports alongside confirmed actions. When this run uses the external recorder, select sidecar/windowserver.jsonl instead.

```sh
python3 -I tools/window-churn/frame-reports.py "$RUN" \
  --confirmed-jsonl "$RUN/confirmed-actions.jsonl" \
  --metal "$RUN/windowserver.jsonl" > "$RUN/frame-reports.json"
```

At 120 Hz a frame has 8.33 ms. The renderer's encode maximum shows where an observed encode exceeded that time. The external latch/flip series measures actual presentation intervals on the internal display. Missing #428 records or a window without confirmed input cannot supply an active-window result.

## Bracketing the workload with another collector

Pass `--stage-only` to the same `start` command to prepare the run before any GUI input. Start a collector against the new directory, then run the following on the device once its receipt exists.

```sh
python3 -I tools/window-churn/manage.py begin "$RUN" --require-sidecar
```

An external collector writes `$RUN/sidecar/ready.json` with the same `nonce`, `boot` and integer `ws_pid` as `run.json`. It anchors samples on `state.json.start_ns` using Darwin `CLOCK_UPTIME_RAW`. This path uses the external collector’s WindowServer and memory series instead of starting the basic sampler. The #1031 operator packet documents the receipted external collector, its privileged ring-helper hash and host invocation separately from this reusable workload.
