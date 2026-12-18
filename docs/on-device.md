# Working on the Surface itself

This guide describes how the build, staging, and installation tools behave when run directly from a checkout on the
Surface itself rather than from a separate development Mac.

## Set up once

```sh
git clone https://github.com/SForeKeeper/BigSurf-OSS.git && cd BigSurf-OSS
python3 -I tools/bigsurf.py bootstrap   # asks the sudo password once
python3 -I tools/bigsurf.py doctor      # what this machine has and lacks
```

`bootstrap` refuses on a machine that did not boot through OpenCore, and in a checkout whose local access file drives
the Surface from another machine. It writes the local, Git-ignored access file (mode `0600`: user, `host: localhost`,
`on_device: true`, the sudo password, and the booted ESP's GUID; see
[`config/surface-access.example.json`](../config/surface-access.example.json)), enables ssh to `localhost` for the
current user, installs the root helper, pulls the booted ESP into a local baseline directory, and extracts the machine
identity into a local `smbios.plist` (mode `0600`). A rerun keeps what is there and checks it, and fails when the local
file and the booted ESP carry different identities (it names the differing keys and fingerprints, never a value). Keep
the machine identity local and untracked. `tools/build-efi.py` takes the SMBIOS model from that local plist and has no
default model. A change of the SMBIOS model or identity is its own step (`tools/identity.py`: `mint`, `kit`,
`seed-state`), installed with `surface.py install KIT --identity-change`.

## Commands

The tools reach this machine through ssh to `localhost`, so they work the same way as from a development Mac.
Every tool goes through `tools/surface_transport.py`; `"transport": "local"` in the local access file (kept by a
bootstrap rerun) runs the same commands without ssh, as sshd would (login shell `-c`, home directory, sshd's
PATH). `BIGSURF_TRANSPORT=ssh|local` overrides the file for one command. Only an access file with
`on_device: true` may select `local`. `doctor` names the transport in use.

- `python3 -I tools/surface.py status`, `boot-check`, `pull DEST`, `fallbacks`, `lease show|take|release HOLDER`
- `python3 -I tools/surface.py tunnel`: inspects whether a Thunderbolt display tunnel exists (Thunderbolt support is
  not fully verified yet; see [`kexts/BigSurfThunderbolt/README.md`](../kexts/BigSurfThunderbolt/README.md)).
- `python3 -I tools/surface.py install KIT` (holding the lease), `boot-args VALUE` (`VALUE` must keep every token
  set now, or a key in it replaces that token; `--exact` writes `VALUE` as given)
- `python3 -I tools/provision.py ...` (`--host` defaults to `localhost` here)
- `python3 -I tools/bigsurf.py fetch [ID ...]`: fetches the pinned inputs of
  [`config/inputs.lock`](../config/inputs.lock) (about 1.2 GB with the KDK), each checked against its SHA-256, and
  the `refs/` checkouts a component names (placed by `tools/fetch-refs.sh` at their `refs.lock` pins).
- `python3 -I tools/bigsurf.py build ID` (`watchdog`, `btskip`, `amfi`, `sched`, `power`, `lpss`, `typecover`,
  `sam-clients`, `sam-wake`, `xe`, `display`, `accel`, `ace`, `chrome-gpu-launcher`, `field`) writes
  `build/<id>-<commit8>-surface` with `bigsurf-build.json` (inputs, product hashes, kext UUIDs). The kext builds take
  the Command Line Tools or Xcode ([`config/toolchain.json`](../config/toolchain.json)): Apple Clang 17 or newer and
  macOS SDK 26 or newer.
  - `build xe` compares its vendored-warning counts and compiles the glue with `-Werror` only under an Apple Clang
    major with a recorded table (21 today); under another it says so and builds, and after the first such build passes,
    `python3 -I tools/build-xe.py --record-warning-counts build/<that build>` updates
    [`kexts/BigSurfXe/build-config.json`](../kexts/BigSurfXe/build-config.json). `build xe` refuses `refs/` checkouts
    off their pins.
  - `lpss` runs four builds into one directory (`gpio/`, `i2c/`, `hid/` with the touch agents and the pen helper,
    `buttons/`), each checked against the one before; `sam-clients` checks its imports against this commit's
    `typecover` build, so `build typecover` comes first. The touch agent is linked for x86_64 macOS 12, which needs
    the toolchain's x86_64 Swift compatibility libraries
    (`lipo -info /Library/Developer/CommandLineTools/usr/lib/swift/macosx/libswiftCompatibility56.a`).
- `python3 -I tools/bigsurf.py install ID --lease-holder HOLDER` (holding the lease): installs this commit's build
  of `ID` according to [`config/components.json`](../config/components.json).
  - An ESP kext (`esp-kext`: `watchdog`, `btskip`, `amfi`, `sched`, `power`, `lpss`, `typecover`, `sam-clients`,
    `sam-wake`, `package-diag`, `wifi`, `bluetooth`) goes onto the running ESP: the ESP is pulled locally,
    `tools/prepare-kit.py` builds a staged kit adding `<Executable>-<commit8>-surface.kext` and its `Kernel.Add` entry
    (in dependency order, disabling any older enabled build of the same bundle), and `surface.py install` writes it
    with its snapshot, fallback rotation and hash checks. It ends with exit 3 (`owner: reboot`). A build whose bundles
    the ESP already enables is not written again.
  - `lpss` also runs the production touch checks (patched VoodooInput with the trackpoint opt-out, the signed pen
    helper, the I2C qualifier restricted to `MSHW0585` with its local power cycle off); `typecover` installs
    VoodooSerial, TypeCoverSAM and TypeCoverHID over the VoodooInput of `install lpss`, so `lpss` goes first;
    `sam-clients` and `sam-wake` need TypeCoverSAM (and LunarGPIO) on the ESP.
  - `xe` runs `prepare-xe-kit.py`'s build, profile (`disp`), bundle and firmware checks.
  - `wifi` (BigSurfWiFi) and `bluetooth` (BigSurfBluetooth) install only the kext; the build takes firmware from
    `refs/linux-firmware` and, for Wi-Fi, the itlwm stack from `refs/itlwm` (`fetch wifi` places both).
  - `fetch opencore` places the `ocvalidate` binary every kit is checked with.
- Daemons and apps (`provision` in [`config/components.json`](../config/components.json)): `install heartbeat` (from
  the `watchdog` build), `install field` (the field recorder `bigsurf-field`), `install ace` (BigSurf Ace: `aced` and
  its menu-bar app), `install chrome-gpu-launcher` (the Chrome GPU-sandbox launcher in `/Applications`), the `schedd`
  part of `install sched`, and the touch agents/helpers of `install lpss`. Each renders a local provision manifest from
  [`config/provision-manifest.template.json`](../config/provision-manifest.template.json), the recorded installs, and
  [`config/display-overrides/`](../config/display-overrides/), then runs `tools/provision.py`. A provision exit 3
  means `owner: reboot`, then rerun the same install. `python3 -I tools/provision.py --check-running` reads every
  component of the manifest back and exits 0 when all match; `--plan` prints its steps.
- AuxKC kexts (`auxkc`: `install display` puts `DisplayEarly` on the ESP and `org.bigsurf.Display` in the Auxiliary
  KC; `install accel` puts `org.bigsurf.Accel` in the AuxKC): `tools/stage-auxkc.py` prepares the kit from the build
  and installs it with `kmutil load --no-authorization`. The install runs while the previous build is loaded and the
  desktop is in use: `kmutil` writes the new collection (`requires a reboot`, exit 28), and the command exits 3
  (`owner: reboot`); rerunning after the reboot exits 0. `display` and `accel` share a reboot when both are installed
  before it; `install xe` comes before `install display`.
  - The install never writes boot-args.
  - Its guards require the lease, no running measurement (`dtrace`, `ktrace`), no other kext tool, nothing of ours
    waiting in `/Library/StagedExtensions`, and a `BigSurfXe` that is not busy (`BigSurfXeState` is `open`). A
    `running:N` refusal clears by itself once `BigSurfXe` finishes startup; a `quarantined` state needs a reboot.
- `python3 -I tools/bigsurf.py status` after the reboot: compares the loaded UUID (`kmutil showloaded`) against each
  installed component. Exits 0 when all match, 3 while the install's boot is still running (`owner: reboot`), 1 on a
  mismatch.
- `tools/prepare-kit.py --base DIR --kext BUNDLE --name NAME --holder HOLDER --output DIR` makes a kit by hand from
  any pulled `EFI/` or baseline directory.

## Reboots belong to the owner

A reboot ends the active session, so on the Surface nothing reboots by itself. `surface.py reboot`,
`surface.py install --reboot` and the reboot step of `provision.py` check `Boot0080`, record the reboot as pending,
and exit 3 with `owner: reboot`. After you reboot manually, `surface.py wait` reports the new boot and clears the
record (it exits 3 while the boot is unchanged), and rerunning `provision.py` resumes after its reboot step.
`measured-boot` is refused on-device; it runs from a separate development Mac.

## Safety boundaries

- Never run `bless` or Startup Disk (OpenCore `RequestBootVarRouting`). Run `surface.py boot-check` before rebooting.
- Never lock the session or put the display to sleep unattended.
- Never reboot, shut down or log out outside the guarded workflow (`shutdown`, `reboot`, `halt`, AppleScript,
  `launchctl reboot`).
- Keep local untracked state (device access, SMBIOS identity, ESP backups), `build/`, `downloads/`, and `refs/`
  local to the machine and out of commits.

## Where things go

- Run plans and evidence: `/Users/Shared/bigsurf/runs/<name>-<stamp>/`, ending with `FINAL-handoff.json` that
  `surface.py run-status` reads.
- Field reports ([`docs/field-reports.md`](field-reports.md)): a mark
  (`python3 -I tools/bigsurf.py field mark "words" [--category C]`) creates `runs/field-<UTC stamp>-<sig6>/`;
  `field packet <run>` writes its `issue.md` draft there; recorder state lives in `/Users/Shared/bigsurf/field/`; the
  readout table is `bigsurf-field readouts`.
- Memory growth telemetry: every sample (`field/telemetry/<day>.jsonl`, 30 s lit, 300 s dark) records WindowServer's
  pid and footprint (`ws_pid`, `ws_mb`, `ws_max_mb`), the Xe driver's counters (`xe_bo`, `xe_bo_mb`, `xe_ttm_mb`,
  `xe_pool_mb`, `xe_umap_mb`, `xe_kmalloc_mb`, `xe_files`), `free_mb` and `vm_pressure`.
  `python3 -I tools/bigsurf.py field mem --since 1d --every 10` prints a table with growth per hour per WindowServer
  lifetime.
- The lease (`/Users/Shared/bigsurf-lease.json`) coordinates installs across local and remote sessions: take it before
  an install and release it afterwards.

## Everyday and measurement boot arguments

The everyday preset in [`config/everyday-args.txt`](../config/everyday-args.txt) leaves the detailed GPU presentation
recorder, continuous GPU statistics, libdrm discovery logs, and per-core Power telemetry off. Public presentation and
GPU completion timing, the watchdog, the performance policy and their operational counters remain available.
CPU-frequency status fields that depend on APERF/MPERF samples can be unavailable until a boot with `-bsp-telemetry`.

The preset has no `amfi_get_out_of_my_way`: the ESP kext [`BigSurfAMFI`](../kexts/BigSurfAMFI/README.md)
(`install amfi`) gives the platform-binary stamp only to root-owned, non-group/world-writable files under
`/Library/GPUBundles/BigSurfMTLDriver.bundle/` and `/Library/Application Support/BigSurf/Bluetooth/bin/`, so
third-party apps keep stock AMFI and their TCC prompts. Its state is the `BigSurfAMFI` dictionary on the IORegistry
root (`ioreg -l -w0 | grep '"BigSurfAMFI" ='`; `State` is `scoped` in an everyday boot). `provision.py` writes the
preset only after reading a state that stamps our files (`scoped`, `global` or `failsafe-global`) in the running boot.
The kext reads two boot arguments, both absent from the preset:

- `bigsurf-amfi-scope=0` installs the gate in `global` mode (every binary gets the platform stamp, as with
  `amfi_get_out_of_my_way`, and third-party apps lose their TCC prompts).
- `-bigsurf-amfi-off` disables the kext (`State` `off`). Without `amfi_get_out_of_my_way=0x1` added alongside it,
  WindowServer refuses the Metal plugin and the Bluetooth helpers are killed, so use the two together.

Under the Surface lease, start from the current next-boot arguments so other options are preserved. On the Surface,
these commands prepare files without writing NVRAM:

```sh
/usr/sbin/nvram boot-args > pending.txt
/usr/sbin/sysctl -n kern.bootargs > running.txt
python3 -I tools/workload-run.py boot-args everyday --from pending.txt > everyday.txt
python3 -I tools/workload-run.py boot-args stats --from everyday.txt > gpu-stats.txt
python3 -I tools/workload-run.py boot-args fixed --from everyday.txt --n 360 --trace-for 90 > fixed.txt
```

- `stats` enables `bigsurf-gpu-stats=1`, including Metal pass/import and encode reports and Xe diagnostic accounting.
- `fixed` adds `bigsurf-present-trace=1`, its explicit start and duration, GPU statistics and CPU telemetry for a
  `surface.py measured-boot --boot-args-file` run.
- Use `bigsurf-drm-diag=1` for libdrm device-discovery logging. Other diagnostic runs can request
  `bigsurf-present-trace=1` or `-bsp-telemetry` individually.

For a temporary diagnostic boot, use the prepared file with `surface.py boot-args --exact --run "$(cat gpu-stats.txt)"`.
After a measurement, read the latest pending arguments, regenerate `everyday.txt`, and restore it with
`python3 -I tools/surface.py boot-args --exact "$(cat everyday.txt)"`. Confirm `nvram boot-args` for the next boot
and `sysctl -n kern.bootargs` after reboot.
