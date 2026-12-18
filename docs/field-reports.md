# Field reports

How a problem seen in everyday use on the Surface becomes a self-contained issue
that someone without access to the device can diagnose, and how the fix is
checked afterwards.

Two roles take part. The **device session** runs on the Surface itself: it can
read live state, reproduce the problem, build and install. The **remote
session** works from a development machine without direct access to the device.
An issue is therefore written for a reader who cannot query the device live.

## When this applies

- Something goes wrong during everyday use: slowness, a stall, a crash, a device
  that stopped working, wrong behaviour, or abnormal battery drain.
- A live check reveals a crash report, a driver error, or an error counter that
  should be zero and is not.
- A remote investigation needs one more specific reading to continue work on an
  open issue.

## Collecting a report on the device

1. **Record first, analyse second.** State that explains a problem often
   disappears with time or a reboot. Before changing anything, save what the
   machine looks like now. Do not restart services, reinstall or reboot to
   "see if it helps" before the state is saved.

2. **Keep the raw material on the device.** Save it in a dated run directory
   outside the repository (see [`docs/on-device.md`](on-device.md)). Never
   commit raw run directories or local untracked state. Refer to the run
   directory by name if a later on-device session needs to inspect it.

3. **Record the exact machine configuration.** Do not make the reader guess.
   Include which source commit each installed component was built from, what was
   actually loaded and running, how the system was booted and configured, and
   the relevant hardware state (power source, displays, attached devices,
   network).

4. **Describe the symptom as experienced, then as instruments show it.** Note
   when it happens, how often, what makes it better or worse, and whether it is
   new. Then give measurements taken while it happened.

5. **Reduce before writing.** An issue should carry numbers, tables, the few log
   lines that matter and the hottest call stacks — not megabytes of raw logs.
   Use the repository's own reduction tools (`bigsurf-field` and
   `tools/bigsurf.py field ...`) where they exist.

6. **Resolve evidence to source.** Map stack frames, error sites and counters to
   `file:line` so the fix can go straight to the code and add a host test for
   that path.

7. **Separate established facts from hypotheses.** Findings are facts with their
   evidence. State suspicions explicitly along with the reading that would
   confirm or refute them, and note what could not be read and why.

8. **Rule things out on the spot.** Cheap checks that only the device can make
   (is the component loaded, is the feature on, did a guard refuse, is a cache
   empty, did a setting survive an update) save hours of remote guesswork.
   Record normal results too.

9. **Stay out of the measurement.** Know what each diagnostic costs. Take timing
   numbers without heavy probes running, and state which probes were active for
   each number.

10. **Keep fixes and reports distinct.** If you fix something on the device, the
    issue or commit should record what was observed, what was changed and what
    was verified.

## Filing

Reports are not filed automatically. Mark a problem with `bigsurf.py field mark`
and build a packet with `python3 -I tools/bigsurf.py field packet <run>` (or
`field file <run>` when configured).

Structure an issue with two sections: `## Problem` and `## Findings`.

- Search first. If an open issue already covers the symptom, add the new facts
  to its `## Findings`.
- One problem per issue. When an investigation isolates a specific root cause,
  give that cause its own issue and link it to the symptom issue.
- State acceptance in `## Problem` as a concrete instrument reading that can be
  taken on the device in ordinary use, with its expected value.
- **Sanitize before publishing.** Before posting to a public issue tracker,
  remove personal details, machine serial numbers, hardware MAC addresses,
  hostnames, local user paths, passwords, keys, tokens, and network credentials.
  Keep the tracked tree free of device-specific and personal values.

## Investigating remotely

- Start from the report's findings; do not re-ask for measurements already
  recorded.
- Root-cause from the code and pinned reference drivers (`refs/`). If the
  evidence cannot distinguish between causes, add a cheap, always-available
  readout rather than requesting an exploratory session.
- When one more device reading is needed, write a short, self-contained
  instruction: what to read, under what conditions, and what each outcome means.
- Commit fixes with host tests, and state what to install and which reading
  confirms the fix.

## Closing the loop

- Pull, build and install on the device using the repository tools
  ([`docs/on-device.md`](on-device.md)), with manual reboots.
- Check acceptance in everyday use rather than synthetic soak sessions. For an
  intermittent problem, ship the fix with a passive readout and verify it on the
  next ordinary session.
- Record the confirming reading in the issue before closing it.

## Long-running observation

Some questions (idle drain, thermal behaviour, scheduling or power policy over
real workloads) are answered only by weeks of ordinary use:

- Collect data at a low rate, locally, with a stated storage limit and measured
  overhead.
- Change one variable at a time and record when it changed so differences can be
  attributed.
- Share sanitized summaries rather than raw history when a decision depends on
  them.
- Performance on mains power (AC) takes priority over power saving.
