#!/usr/bin/env python3
"""Deploy and inspect test kits on the Surface. Run with python3 -I.

The only supported way to change the Surface's ESP or boot-args. Every install
starts from what is on the ESP, adds one kit, keeps a dated backup of the
previous config.plist, and verifies every written file by hash.

A kit is a directory with:
  kit.json      {"name", "holder", "risk": "unattended"|"attended", "description", "expect": [...]}
  config.plist  the complete OpenCore config to install
  ACPI/         optional; new AML tables that config.plist needs and the ESP lacks
  Kexts/        optional; bundles that config.plist needs and the ESP lacks
  OpenCore.efi  optional; replaces EFI/OC/OpenCore.efi, only a build named in OPENCORE_BUILDS

Commands:
  install-helper          one-time: install the root helper and its sudoers rule (asks sudo once)
  status                  read-only summary of the running system, the ESP the helper resolves,
                          the Boot0080 check and the lease
  boot-check              read-only: exit 1 unless Boot0080 is on the disk OpenCore booted from
                          (without boot-path: names Pci(0xD,0x0)); reboot runs it first
  lease show|take|release one lane holds the Surface at a time
  pull DEST               copy the ESP (EFI/ and OpenCore logs) to DEST
  install KIT [--esp ext|int] [--identity-change] [--while-armed]
                          install a kit (needs the lease); --reboot to reboot afterwards. Every config
                          it writes gets ExposeSensitiveData bit 0 (OpenCore publishes boot-path) and
                          picker entries for the ESP's role (EFI/BigSurf/role; an ESP without one is
                          the external ESP and gets the file). --esp picks the ESP by role: the one
                          booted, or internal_disk.esp / external_disk.esp in the device facts file
                          (private/surface-access.json, README "Device facts file"). A config whose
                          PlatformInfo identity differs from the ESP's (by fingerprint) is refused unless
                          --identity-change is given, and refused with it while hibernation is armed or an
                          image is pending (Platform ID2). Every install is refused while an image is pending,
                          and while armed unless the kit is a hibernation-run kit (HibernateMode NVRAM,
                          HibernationFixup) and --while-armed is given (#681; restore and esp seed check the same)
  esp seed --esp GUID [--dry-run] --lease-holder H [--identity-change] [--while-armed]
                          #660 M6: copy the booted ESP's EFI/OC, EFI/OC-fallback-1..2 and EFI/BigSurf (no
                          EFI/BOOT) to the target ESP only: GUID must equal internal_disk.esp in the device
                          facts file (refused when that is missing), GPT name BSESP, no EFI/Microsoft, not the
                          booted one, boot-path present; empty or seeded by a previous run; every file verified by
                          hash on both sides, configs with the internal picker entries, role internal,
                          EFI/BigSurf/seed.json last; a rerun writes nothing; --dry-run prints the plan
  restore [--identity-change] [--while-armed]
                          install the baseline kit (private/baseline)
  promote KIT             make KIT the new baseline after it passed
  prune [--kit KIT]       delete ESP kexts, config backups and logs nothing uses (archived first)
  clean-run DIR           host-only: delete every file in run folder DIR (under private/) except its *.md
                          reports; the run's agent runs it once the report is written
  fallbacks [setup [--dry-run] | rotate | fix-opencore [--dry-run] [--lease-holder H]]
                          fix-opencore (#676) replaces only OpenCore.efi in each slot that holds a stock
                          build of OPENCORE_FIXES with its fixed build (verified, renamed into place);
                          the list shows each slot's OpenCore.efi as stock/patched/unknown and its SMBIOS
                          model, noting a slot whose identity differs from EFI/OC's
                          list the bootable fallbacks EFI/OC-fallback-1..2 (install and restore rotate
                          them; rotate does it without a kit); setup writes EFI/BigSurf (shell,
                          OpenControl, the script that creates their firmware boot entries, and
                          use/undo/list.nsh) and adds the OpenCore picker entries "BigSurf: restore
                          fallback N" to EFI/OC's and every fallback's config.plist (install adds
                          them to every kit's config)
  boot-args VALUE [--exact] [--run] [--inert-ok]
                          set NVRAM boot-args (needs the lease); the everyday tokens of
                          private/surface-everyday-args.txt are appended unless VALUE
                          already sets them or --exact is given; without --exact it refuses
                          a VALUE that would drop a token set now (another lane's argument).
                          The booted EFI/OC/config.plist's NVRAM.Add boot-args follows. Every fallback
                          config applies (NVRAM.Delete+Add) the everyday value of when it was made;
                          --run marks VALUE as a run's, so the next fallback still gets the everyday
                          value; without --run VALUE is the new everyday value. A VALUE that arms
                          BigSurfXe but never starts its stage 1 is refused without --inert-ok
  session-recover        after a WindowServer death leaves the login hung on the old gui/501
                          domain, boot that domain out and wait for the new session; does
                          nothing to a healthy session
  reboot | wait | collect DEST
                          On the Surface itself (the access file says "on_device": true, written by
                          tools/bigsurf.py bootstrap) reboot never reboots: it checks Boot0080, records
                          the pending reboot and exits 3 with "owner: reboot"; after the owner's reboot,
                          wait sees the new boot and clears the record (exit 3 while the boot is unchanged)
  stall-window2 --seconds N --output DIR
                          #705, after measured-boot --stall-window2 deferred: arm the scheduler window
                          against the directory window 1 left, fetch it into DIR/early (refused.txt, rc 3,
                          when that directory holds no early.ktrace), print window2-*.txt's receipt
  balanced-idle --lease-holder HOLDER --out DIR
                          #754, capture RAPL energy and package temperature across one 120-second
                          quiet window in the running balanced AC session with frame boost enabled
  tdr-readiness           #730, read-only: whether the next client job timeout can be captured with its owner
                          (BigSurfXe's capture sysctl, bigsurf-heartbeat's spool, the plugin's breadcrumb
                          registrations). Provokes no timeout and starts nothing; JSON verdict ready |
                          capture-waiting | no-owner | not-ready
  measured-boot --boot-args-file F --tag T --out DIR [--workload-cmd CMD] [--at-uptime N]
                [--hold-seconds S] [--lock-retries R] [--quit-user-apps [--keep APP]...]
                          one measured boot (needs the lease): exact boot-args read back,
                          boot-check's Boot0080 check, reboot and wait (logged), the console
                          session; a lock at the first console reading reboots again (R times,
                          default 1), a lock after an unlock is the result locked-after-unlock.
                          CMD runs on the host
                          at uptime max(N, unlock + 30) (default N 180); S > 0 compares the
                          WindowServer pid and new WindowServer/.panic reports up to console + S.
                          Writes DIR/summary.json; last line MEASURED T rc= result= up_start=
                          Refused before the boot-args write and the reboot (rc 2, result
                          setup-failed): a CMD that calls tools/workload-run.py (itself or in the
                          script it runs) whose --n, --latest-start and tokens do not fit F and N,
                          e.g. N after the present-trace window's latest start
                          --quit-user-apps: at that uptime first `surface-gui.py quit-user-apps`
                          (#118 empty-desktop scene; DIR/quit-user-apps.json and .txt): exit
                          non-zero -> result apps-not-quit (rc 6), no workload; then CMD starts
                          with MEASURED_UP_START = the uptime after the quits. CMD is the run's
                          protocol (e.g. mbootc11.sh); TextEdit is quit, so CMD's own open of it
                          gets a fresh launch. Report: frame-budget.py's Scene line says
                          "empty desktop" or "not comparable"
                          --stall-boot (#705): append trace=<events> trace_typefilter=<desc>
                          to the boot-args so XNU traces kdebug from boot (no wrap, KDOPT_ATBOOT),
                          then collect DIR/early/early.ktrace (`ktrace dump -E` to an explicit raw
                          file), DIR/early/bigsurf-stall.tgz (the stall recorder's files) and the
                          readbacks; the session is ended with `ktrace reset` and `ktrace info` read
                          back before anything else starts. --stall-collect-at N does that at uptime
                          N, ahead of the workload gate (N=300 with --at-uptime 378); without it the
                          collection runs after CMD/S. Default filter S0x0140,C0x07,S0x0523,S0x0522,
                          S0x0501,S0x0502 (MACH sched, thread names, IOHID, keyboard, workloop,
                          interrupt event source), 500000 events. One reboot; no extra boot.
                          Window 2 follows it: once window 1's dump has ended the boot session, the
                          scheduler class alone (S0x0140, sized at 7588200 events) is armed for
                          window+2 s and read into DIR/early/window2.ktrace; a run whose window 1
                          wrote no early.ktrace refuses there (refused.txt, rc 3) without arming.
  tunnel [--connect]      read-only: whether a Thunderbolt tunnel exists (the Thunderbolt root ports' Link
                          Status and the BigSurfThunderbolt readout, #966). rc 1 and "tunnel absent with a
                          display attached" when a display's USB side is there and no tunnel is: the display
                          hardware has no sink in this boot. --connect (needs the lease) first has
                          BigSurfThunderbolt send the firmware's connect topology command
  root-script FILE [--no-receipt]
                          run the local sh script FILE on the Surface as root (password on stdin).
                          Refused (rc 2) unless private/helper-receipts/<sha256 of FILE>.json exists
                          (see helper-receipt); --no-receipt runs it anyway, with a warning on stderr
                          and a "root-script: --no-receipt" line in the run's stdout
  audio-tone --owner-present
                          #981 Audio A6b: ask the BigSurfAudio kext (bigsurfaudio=6) for its one tone test:
                          a 2 s 1 kHz tone at -20 dBFS under the kext's ceiling (audio-ceiling: at
                          level 0 it is 30 dB lower and FU21 is at -30 dB), measured on the
                          microphones. Refused (rc 2, nothing sent) without --owner-present: the owner
                          is at the Surface and has been told "tone now". Nothing else starts the tone;
                          a boot plays nothing. Sends tools/surface-audio-command.py as root, then
                          prints the kext's BigSurfAudioTone keys. rc 0 played, 1 refused or failed by
                          the kext, 3 no BigSurfAudioDriver service
  audio-ps0 --owner-present
                          #859 Audio A6: ask the BigSurfAudio kext (bigsurfaudio=6) for its muted PS0
                          phase alone, before any tone: FU21 volume written and read back, PDE23 (the
                          amplifier's power domain) to PS0 with both FU21 mutes on, the MCU-ready wait,
                          Linux's nine analog writes, PDE23 back to PS3. No stream starts, no tone is
                          generated and no mute is taken off: nothing is heard. Refused (rc 2, nothing
                          sent) without --owner-present: the owner is at the Surface. Sends
                          tools/surface-audio-command.py as root, prints the kext's BigSurfAudioPS0 and
                          BigSurfAudioCeiling keys and one verdict line: PASS (PDE23 0 then 3, mutes
                          1/1, no fault latched; a register that read back another value is printed
                          and decides nothing, as Linux reads none back), REFUSED or FAIL (ended at
                          PS3 muted, fault latched). rc 0 PASS, 1 any other verdict, 3 no
                          BigSurfAudioDriver service
  audio-fault clear --owner-present
                          #859 Audio A6: clear the BigSurfAudio kext's fault latch. A fault stop (an
                          underrun, a lost stream interrupt, a bus error, a NAK, a detach, a failed
                          start) latches: until this command the kext requests no PDE23 PS0 and unmutes
                          nothing (the tone is refused, the output engine runs muted). Refused (rc 2,
                          nothing sent) without --owner-present: the owner is at the Surface and has
                          read the fault (FaultLatchReason in the BigSurfAudioCeiling keys, which the
                          command prints). The next start then verifies the amplifier before it powers
                          it. rc as audio-tone
  audio-ceiling show | raise --owner-present [--units N | --from-level L --target T] | lower [--level L]
                          #983 Audio A7a: the BigSurfAudio kext's output ceiling, one level in 0.75 dB
                          units, 0..80. Everyday DSP playback starts at 80 in every build, --diagnostics
                          or not (both gain stages at unity with the volume slider at maximum; the DSP
                          stages' cue tone always plays at level 0). A fault resets the
                          ceiling to 0 until the next boot or a raise; an idle detach keeps it. show prints the kext's
                          BigSurfAudioCeiling keys. raise sends one request for N levels (1..4,
                          default 4 = 3 dB, the most the kext takes in one request, 10 s after the
                          last one): one command is one step. Refused (rc 2, nothing sent) without --owner-present: the
                          owner is at the Surface and listening. lower sets the level to L (default 0) and
                          needs no flag. rc as audio-tone; a refusal by the kext's rules is rc 1
  run-status DIR          read-only, no ssh: a header line (boots, lease, start/end times) and one
                          line per case (id, status, evidence) from DIR's FINAL-handoff.json, else
                          its newest *handoff*.json (DIR or DIR/operator; DIR may be the JSON file)
  helper-receipt FILE --host-run-log LOG [--no-device-commands]
                          record that FILE, at its exact sha256, was run on the host against recorded
                          Surface output: writes private/helper-receipts/<sha256>.json with LOG's
                          contents and the fixtures it names. LOG is the log file that
                          `python3 -I tools/surface_doubles.py run --log LOG FILE` writes; refused
                          (rc 2, nothing written) unless it holds a `surface-double: served
                          fixtures/surface/NAME.txt sha256=...` line for a fixture as it is in
                          tools/tests/fixtures/surface/. --no-device-commands: the helper calls no
                          device command (recorded; root-script warns when it runs the helper)
  hibernate status|arm [--image-file F]|disarm
                          #681 H1.1, read-only status: pmset, kern.hibernate*, the storage poller on
                          the image disk's registry path, the hibernation NVRAM variables, Boot0080,
                          the ESP config's HibernateMode, HibernationFixup, bigsurf-s4, the boot's ACPI
                          sleep states (#940: system sleep needs S0 or S3; acpi=0x1000000 keeps S0), the
                          power key, boot-arg darkwake (#965: darkwake=2 promotes a restore to full wake)
                          and the resume trace of the last cycle (NVRAM bigsurf-resume-trace, the CMOS
                          stage BigSurfPower found at start; kexts/BigSurfPower/README.md).
                          arm (needs the lease) saves the pmset block in /Users/Shared/bigsurf-hibernate-
                          pmset.json and sets hibernatemode 25, hibernatefile F, standby 1 (#941: the
                          sleep policy then picks Standby, which writes the image), sleep/autopoweroff/
                          powernap 0, disablesleep 0; it refuses an image disk without a
                          poller, a Surface already armed and a boot without S0 or S3 (#940). disarm
                          puts the saved block back.
                          F defaults to /var/vm/sleepimage (macOS's own), on the internal SURFACE container;
                          arm also refuses an image off the boot disk or without room for a RAM image.
Access details come from the Git-ignored private/surface-access.json.
"""
import argparse
import atexit
import datetime
import hashlib
import io
import json
import os
import pathlib
import plistlib
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import uuid
import importlib.util

ROOT = pathlib.Path(__file__).resolve().parent.parent
_spec = importlib.util.spec_from_file_location('surface_transport', pathlib.Path(__file__).with_name('surface_transport.py'))
surface_transport = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(surface_transport)
ACCESS = ROOT / 'private/surface-access.json'
BASELINE = ROOT / 'private/baseline'
DEPLOYS = ROOT / 'private/deploys'
OCVALIDATE = ROOT / 'build/oc/Utilities/ocvalidate/ocvalidate'
HELPER = '/usr/local/libexec/bigsurf-esp'
MOUNT = '/Volumes/BIGSURF-ESP'
LEASE = '/Users/Shared/bigsurf-lease.json'
EVERYDAY_ARGS = ROOT / 'private/surface-everyday-args.txt'
REBOOT_LOG = ROOT / 'private/surface-reboots.jsonl'
RECEIPTS = ROOT / 'private/helper-receipts'
REBOOT_PENDING = ROOT / 'private/surface-reboot-pending.json'
OC_BUILD = ROOT / 'build/oc/X64/EFI/OC'
# OpenCore.efi builds a kit may install (sha256 -> name). The previous EFI/OC, with its
# OpenCore.efi, becomes fallback 1 before the new one is written.
OPENCORE_BUILDS = {
    '11ba0b763d765fb82187214d1fa2ee5a9330f851461c12e34d532b7b91097875': 'OpenCore 1.0.8 DEBUG',
    # tools/build-efi.py fix_opencore_676: OcShrinkMemoryMap no longer leaves a stale last descriptor.
    '264bea17d8afb3b491346685bbf91b621023642190635a88fe113d0a6f0fcfc8': 'OpenCore 1.0.8 DEBUG + #676 shrink fix',
}


def fix_opencore_676(data):
    """tools/build-efi.py fix_opencore_676 (it checks the input and output hashes itself)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location('build_efi', pathlib.Path(__file__).with_name('build-efi.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.fix_opencore_676(data)


# Stock OpenCore.efi builds that have a fixed counterpart: stock sha256 -> (fixed sha256, fixer). A stock
# build here is never written to an ESP again (#676): a kit may not carry it, a rotation stores the fixed
# build in the new fallback, `fallbacks fix-opencore` replaces it in the existing slots, and esp seed refuses it.
OPENCORE_FIXES = {
    '11ba0b763d765fb82187214d1fa2ee5a9330f851461c12e34d532b7b91097875':
        ('264bea17d8afb3b491346685bbf91b621023642190635a88fe113d0a6f0fcfc8', fix_opencore_676),
}
OPENCORE_INCOMING = 'OpenCore.efi.incoming'
ACPI_STAGE = '.bigsurf-aml-incoming'
# Bootable copies of earlier EFI/OC trees. OpenCore takes its storage root from the
# directory of the OpenCore.efi the firmware loaded (Application/OpenCore/OpenCore.c,
# OcBootstrap), so EFI/OC-fallback-N/OpenCore.efi reads its own config.plist, Drivers,
# ACPI and Kexts. A second OpenCore started from OpenCore's picker or shell aborts
# ("Found previous image"), so each slot is started by its own firmware boot entry.
FALLBACK_SLOTS = 2
FALLBACK_PREFIX = 'OC-fallback-'
FALLBACK_NEW = 'OC-fallback-new'
FALLBACK_META = 'fallback.json'
FALLBACK_SUMS = 'SHA256SUMS'
RESCUE = 'BigSurf'
# Each ESP of ours names its role in EFI/BigSurf/role (#654 M1). The UEFI shell cannot read a
# file into a variable, so the scripts select an ESP by the marker EFI/BigSurf/role-NAME that is
# written with it; the picker entries pass the role of the ESP whose config they are in.
ROLES = {'ext': 'external', 'int': 'internal'}
ROLE_FILE = 'role'
SEED_NAME = 'BSESP'  # Required GPT name before seeding the internal ESP.
GUID_RE = re.compile(r'[0-9A-Fa-f]{8}-(?:[0-9A-Fa-f]{4}-){3}[0-9A-Fa-f]{12}')
ENTRIES_NSH = '\r\n'.join([
    '@echo -off',
    '# BigSurf: add the firmware boot entries for the ESP fallbacks. Run once, from',
    "# OpenCore's UEFI Shell, with the fsN that holds \\EFI\\OC-fallback-1:",
    '#   fs0:\\EFI\\BigSurf\\entries.nsh fs0',
    'if "%1" == "" then',
    '  echo "usage: entries.nsh fsN"',
    '  goto END',
    'endif',
    'if not exist %1:\\EFI\\BigSurf\\role then',
    '  echo "BigSurf: %1 has no EFI\\BigSurf\\role, so surface.py did not set it up. Nothing was changed."',
    '  goto END',
    'endif',
    'echo "BigSurf: adding the firmware entries of %1, role:"',
    'type %1:\\EFI\\BigSurf\\role',
    '# OpenRuntime routes Boot#### writes to its own namespace while OpenCore runs.',
    '%1:\\EFI\\BigSurf\\OpenControl.efi disable',
    '# On the internal ESP (#660 M6; or bcdedit from Windows started by the firmware, README',
    '# "First firmware entry"): OpenCore itself first in the firmware order.',
    'if exist %1:\\EFI\\BigSurf\\role-internal then',
    '  bcfg boot add 0 %1:\\EFI\\OC\\OpenCore.efi "BigSurf OpenCore"',
    'endif',
] + [f'bcfg boot add 99 %1:\\EFI\\{FALLBACK_PREFIX}{n}\\OpenCore.efi "BigSurf fallback {n}"'
     for n in range(1, FALLBACK_SLOTS + 1)] + [
    'bcfg boot add 99 %1:\\EFI\\BigSurf\\OpenShell.efi "BigSurf UEFI shell"',
    'bcfg boot dump',
    '# the real Boot#### list, readable later from macOS (surface.py pull) although RequestBootVarRouting hides it',
    'bcfg boot dump -v > %1:\\EFI\\BigSurf\\bcfg-dump.txt',
    '%1:\\EFI\\BigSurf\\OpenControl.efi restore',
    ':END',
    '']).encode()
# OpenCore picker entries that restore a fallback into EFI/OC: OpenShell runs a script from
# EFI/BigSurf, which copies EFI/OC-fallback-N/config.plist over EFI/OC/config.plist (prune keeps
# every kext a fallback's config names) and resets. Every config the tool installs gets them.
FALLBACK_LABEL = 'label.txt'
PICKER_PREFIX = 'BigSurf: '
REPLACED = 'config.plist.replaced-'


def nsh(lines):
    return '\r\n'.join(['@echo -off'] + lines + ['']).encode()


# The UEFI shell has no hash command, so a script only checks that the slot is complete. A slot
# directory exists only after the tool verified its copy by hash and renamed it into place.
FIND_ESP = [
    '# Find the ESP: the one file system with \\EFI\\BigSurf\\use.nsh and \\EFI\\OC\\OpenCore.efi and, when',
    '# the caller set BSROLE, the marker \\EFI\\BigSurf\\role-%BSROLE%. With two such file systems the script',
    '# cannot tell which one booted, so it changes nothing; it acts only on an ESP with EFI\\BigSurf\\role.',
    'set -v BSESP none',
    'set -v BSMORE none',
    'for %z run (0 31)',
    '  if exist fs%z:\\EFI\\BigSurf\\use.nsh then',
    '    if exist fs%z:\\EFI\\OC\\OpenCore.efi then',
    '      set -v BSHIT yes',
    '      if not "%BSROLE%" == "none" then',
    '        if not exist fs%z:\\EFI\\BigSurf\\role-%BSROLE% then',
    '          set -v BSHIT no',
    '        endif',
    '      endif',
    '      if "%BSHIT%" == "yes" then',
    '        if "%BSESP%" == "none" then',
    '          set -v BSESP fs%z:',
    '        else',
    '          set -v BSMORE fs%z:',
    '        endif',
    '      endif',
    '    endif',
    '  endif',
    'endfor',
    'if "%BSESP%" == "none" then',
    '  echo "BigSurf: no file system holds EFI\\BigSurf and EFI\\OC\\OpenCore.efi for role %BSROLE%. Nothing was changed."',
    '  echo "Type exit to return to the OpenCore picker."',
    '  exit /b 1',
    'endif',
    'if not "%BSMORE%" == "none" then',
    '  echo "BigSurf: %BSESP% and %BSMORE% both hold EFI\\BigSurf and EFI\\OC\\OpenCore.efi. Nothing was changed."',
    '  echo "Type exit to return to the OpenCore picker."',
    '  exit /b 1',
    'endif',
    'if not exist %BSESP%\\EFI\\BigSurf\\role then',
    '  echo "BigSurf: %BSESP% has no EFI\\BigSurf\\role, so surface.py did not set it up. Nothing was changed."',
    '  echo "Type exit to return to the OpenCore picker."',
    '  exit /b 1',
    'endif',
    'echo "BigSurf: ESP %BSESP%, role:"',
    'type %BSESP%\\EFI\\BigSurf\\role',
    'set -v BSOC %BSESP%\\EFI\\OC',
]


def role_arg(n):
    # BSROLE from argument N; picker entries made before the role existed pass none.
    return ['set -v BSROLE none', f'if not "%{n}" == "" then', f'  set -v BSROLE %{n}', 'endif']


STAY = '  echo "Type exit to return to the OpenCore picker."'
# Resuming old memory after a config restore would mix two configurations.
# boot.efi reads boot-image, and OpenCore's NVRAM hibernation mode derives
# boot-image-key from IOHibernateRTCVariables (OpenCorePkg, OcBootManagementLib/AppleHibernate.c).
# Clear all three variables in the Apple boot GUID before copying the config.
# Recovery must still copy and restart if deletion fails. The scripts report
# possible survivors assuming a successful dmpstore lookup means the variable
# exists. OpenShell's exit status for this lookup is unverified.
APPLE_BOOT_GUID = '7C436110-AB2A-4BBB-A880-FE41995C9F82'
HIBERNATE_VARS = ('boot-image', 'boot-image-key', 'IOHibernateRTCVariables')
DROP_HIBERNATE_IMAGE = [
    'echo "BigSurf: dropping any pending hibernation image (No matching variables means there is none)."',
    'for %y in ' + ' '.join(HIBERNATE_VARS),
    f'  dmpstore %y -guid {APPLE_BOOT_GUID}',
    '  if %lasterror% eq 0 then',
    f'    dmpstore -d %y -guid {APPLE_BOOT_GUID}',
    f'    dmpstore %y -guid {APPLE_BOOT_GUID}',
    '    if %lasterror% eq 0 then',
    '      echo "BigSurf: %y is still present; the next boot may resume a hibernation image. Going on."',
    '    else',
    '      echo "BigSurf: deleted %y."',
    '    endif',
    '  endif',
    'endfor',
]
USE_NSH = nsh([
    '# BigSurf: make fallback N (1 is the newest) the setup EFI\\OC boots, then restart.',
    '# Run by the picker entries "BigSurf: restore fallback N (ROLE)". By hand: fs0:\\EFI\\BigSurf\\use.nsh N [ROLE]',
    'set -v BSN none',
    'for %y in ' + ' '.join(str(n) for n in range(1, FALLBACK_SLOTS + 1)),
    '  if "%1" == "%y" then',
    '    set -v BSN %y',
    '  endif',
    'endfor',
    'if "%BSN%" == "none" then',
    f'  echo "BigSurf: give use.nsh a fallback number from 1 to {FALLBACK_SLOTS}. Nothing was changed."',
    STAY,
    '  exit /b 1',
    'endif',
] + role_arg(2) + FIND_ESP + [
    f'set -v BSSLOT %BSESP%\\EFI\\{FALLBACK_PREFIX}%BSN%',
    f'for %y in config.plist {FALLBACK_SUMS} OpenCore.efi',
    '  if not exist %BSSLOT%\\%y then',
    f'    echo "BigSurf: fallback %BSN% is empty or incomplete, it has no %y. Nothing was changed."',
    '  ' + STAY,
    '    exit /b 1',
    '  endif',
    'endfor',
] + DROP_HIBERNATE_IMAGE + [
    '# Keep the last four replaced configs: replaced-1 is the newest.',
] + [line for n in (3, 2, 1) for line in (
    f'if exist %BSOC%\\{REPLACED}{n} then',
    f'  cp -q %BSOC%\\{REPLACED}{n} %BSOC%\\{REPLACED}{n + 1}',
    'endif')] + [
    f'cp -q %BSOC%\\config.plist %BSOC%\\{REPLACED}1',
    'if %lasterror% ne 0 then',
    '  echo "BigSurf: could not save EFI\\OC\\config.plist. Nothing was restored."',
    STAY,
    '  exit /b 1',
    'endif',
    'cp -q %BSSLOT%\\config.plist %BSOC%\\config.plist',
    'if %lasterror% ne 0 then',
    '  echo "BigSurf: copying the fallback failed. Putting the previous config.plist back."',
    f'  cp -q %BSOC%\\{REPLACED}1 %BSOC%\\config.plist',
    STAY,
    '  exit /b 1',
    'endif',
    'echo "BigSurf: EFI\\OC now boots the setup of fallback %BSN%:"',
    f'if exist %BSSLOT%\\{FALLBACK_LABEL} then',
    f'  type %BSSLOT%\\{FALLBACK_LABEL}',
    'endif',
    f'echo "The replaced config is EFI\\OC\\{REPLACED}1. BigSurf: undo last restore puts it back."',
    'echo "Restarting in 5 seconds."',
    'stall 5000000',
    'reset',
])
UNDO_NSH = nsh([
    '# BigSurf: put back the config.plist the last restore replaced, then restart.',
    '# Run by the picker entry "BigSurf: undo last restore (ROLE)". By hand: fs0:\\EFI\\BigSurf\\undo.nsh [ROLE]',
] + role_arg(1) + FIND_ESP + [
    f'if not exist %BSOC%\\{REPLACED}1 then',
    f'  echo "BigSurf: there is no EFI\\OC\\{REPLACED}1, so there is nothing to undo."',
    STAY,
    '  exit /b 1',
    'endif',
] + DROP_HIBERNATE_IMAGE + [
    f'cp -q %BSOC%\\{REPLACED}1 %BSOC%\\config.plist',
    'if %lasterror% ne 0 then',
    '  echo "BigSurf: copying the replaced config failed. Check EFI\\OC\\config.plist before restarting."',
    STAY,
    '  exit /b 1',
    'endif',
    f'rm -q %BSOC%\\{REPLACED}1',
] + [line for n in (2, 3, 4) for line in (
    f'if exist %BSOC%\\{REPLACED}{n} then',
    f'  cp -q %BSOC%\\{REPLACED}{n} %BSOC%\\{REPLACED}{n - 1}',
    f'  rm -q %BSOC%\\{REPLACED}{n}',
    'endif')] + [
    'echo "BigSurf: EFI\\OC\\config.plist is the one the last restore replaced."',
    'echo "Restarting in 5 seconds."',
    'stall 5000000',
    'reset',
])
LIST_NSH = nsh([
    '# BigSurf: show what each fallback holds and which replaced configs undo can put back.',
] + role_arg(1) + FIND_ESP + [
    'for %y in ' + ' '.join(str(n) for n in range(1, FALLBACK_SLOTS + 1)),
    f'  if exist %BSESP%\\EFI\\{FALLBACK_PREFIX}%y\\config.plist then',
    '    echo "BigSurf: restore fallback %y -"',
    f'    if exist %BSESP%\\EFI\\{FALLBACK_PREFIX}%y\\{FALLBACK_LABEL} then',
    f'      type %BSESP%\\EFI\\{FALLBACK_PREFIX}%y\\{FALLBACK_LABEL}',
    '    endif',
    '  else',
    '    echo "BigSurf: restore fallback %y - empty"',
    '  endif',
    'endfor',
    'for %y in 1 2 3 4',
    f'  if exist %BSOC%\\{REPLACED}%y then',
    f'    echo "EFI\\OC\\{REPLACED}%y is kept. Undo puts back replaced-1."',
    '  endif',
    'endfor',
    'echo "Type exit to return to the OpenCore picker."',
])
SCRIPTS = {'use.nsh': USE_NSH, 'undo.nsh': UNDO_NSH, 'list.nsh': LIST_NSH}


def picker_tools(role='external'):
    """The Misc.Tools entries for an ESP with ROLE. OpenCore hands Arguments to the tool as its
    load options. The shell skips the first word as its image name or reads it as an option, so
    it is an option either way; the first word that is not an option is the command it runs at
    start. It maps every file system first and adds each fsN:\\ to its path, so EFI\\BigSurf\\...
    is found on the ESP without naming fsN; the role argument makes the script pick the ESP with
    that role's marker."""
    def tool(name, script, comment):
        return {'Arguments': f'-nostartup -nostartup -noversion EFI\\{RESCUE}\\{script} {role}', 'Auxiliary': False,
                'Comment': comment, 'Enabled': True, 'Flavour': 'OpenShell:UEFIShell:Shell', 'FullNvramAccess': False,
                'Name': f'{PICKER_PREFIX}{name} ({role})', 'Path': 'OpenShell.efi', 'RealPath': False, 'TextMode': False}
    return [tool(f'restore fallback {n}', f'use.nsh {n}',
                 f'Copy EFI\\{FALLBACK_PREFIX}{n}\\config.plist over EFI\\OC\\config.plist and restart')
            for n in range(1, FALLBACK_SLOTS + 1)] + [
        tool('undo last restore', 'undo.nsh', f'Put back EFI\\OC\\{REPLACED}1 and restart'),
        tool('list fallbacks', 'list.nsh', 'Show what each fallback holds')]


def with_picker_entries(data, role='external'):
    """DATA (a config.plist) with the BigSurf picker entries for ROLE at the end of Misc.Tools and
    bit 0 of Misc.Security.ExposeSensitiveData set (OpenCore then publishes boot-path, which
    names the ESP it started from), the other bits kept. Earlier BigSurf entries are replaced;
    every other tool is kept in order. Unchanged bytes when both are already in place."""
    config = plistlib.loads(data)
    tools = config['Misc'].get('Tools', [])
    wanted = [t for t in tools if not str(t.get('Name', '')).startswith(PICKER_PREFIX)] + picker_tools(role)
    security = config['Misc'].setdefault('Security', {})
    expose = int(security.get('ExposeSensitiveData', 0))
    if tools == wanted and expose & 1:
        return data
    config['Misc']['Tools'] = wanted
    security['ExposeSensitiveData'] = expose | 1
    return plistlib.dumps(config)


# Boot-args in OpenCore configs. NVRAM.Add sets a variable only when it is absent; listed in NVRAM.Delete it is
# deleted first and so applied at every boot (Configuration.tex, NVRAM "Add"). WriteFlash then stores it
# non-volatile, so the next default boot keeps it too.
# - A fallback's config (EFI/OC-fallback-N, and what "restore fallback N" copies over EFI/OC) lists boot-args in
#   Delete and adds the everyday value captured when the slot was made: booting or restoring it puts that value
#   back whatever NVRAM holds (2026-11-21: an inert value in NVRAM boot-looped through fallbacks 1-3).
# - The live EFI/OC/config.plist never lists boot-args in Delete: the NVRAM value persists, as the direct writers
#   expect (the build-installer package's inert/everyday step, bigsurf-nir-deadman's revert, a manual nvram).
#   Its Add carries the value set now (the default after an NVRAM reset), and while a run's value is set
#   (surface.py boot-args --run) the everyday value as the comment key EVERYDAY_MARK ('#' keys are comments,
#   Configuration.tex "valid key"), which the next fallback made from it applies.
APPLE_BOOT_GUID = '7C436110-AB2A-4BBB-A880-FE41995C9F82'
EVERYDAY_MARK = '#BigSurf everyday boot-args'


def config_boot_args(config):
    """(Add boot-args, applied at every boot, everyday mark) of a config dict."""
    nvram = config.get('NVRAM', {})
    add = nvram.get('Add', {}).get(APPLE_BOOT_GUID, {})
    value = add.get('boot-args')
    value = value.decode(errors='replace') if isinstance(value, bytes) else value
    return value, 'boot-args' in nvram.get('Delete', {}).get(APPLE_BOOT_GUID, []), add.get(EVERYDAY_MARK)


def with_boot_args(data, value, applied, everyday=None):
    """DATA (a config.plist) with NVRAM.Add boot-args VALUE; APPLIED lists boot-args in NVRAM.Delete (a fallback),
    else it is taken out of Delete (the live config). EVERYDAY (live config only): the everyday value while VALUE is
    a run's, kept as EVERYDAY_MARK; None or VALUE itself removes the mark. Every other NVRAM entry is kept.
    Unchanged bytes when all of that is in place. Refuses an empty VALUE: a config must carry boot-args."""
    if not (value or '').split():
        die('refused: a config without boot-args (the everyday value could not be captured; nvram boot-args is '
            'empty or unreadable)')
    value = ' '.join(value.split())
    mark = ' '.join(everyday.split()) if everyday and everyday.split() != value.split() and not applied else None
    config = plistlib.loads(data)
    if config_boot_args(config) == (value, applied, mark):
        return data
    nvram = config.setdefault('NVRAM', {})
    add = nvram.setdefault('Add', {}).setdefault(APPLE_BOOT_GUID, {})
    add['boot-args'] = value
    add.pop(EVERYDAY_MARK, None)
    if mark:
        add[EVERYDAY_MARK] = mark
    if applied or APPLE_BOOT_GUID in nvram.get('Delete', {}):
        delete = nvram.setdefault('Delete', {}).setdefault(APPLE_BOOT_GUID, [])
        delete[:] = [name for name in delete if name != 'boot-args'] + (['boot-args'] if applied else [])
    return plistlib.dumps(config)


def nvram_boot_args():
    """NVRAM boot-args now ('' when unset)."""
    result = ssh_run('nvram boot-args')
    if result.returncode and b'boot-args' not in result.stderr:   # unset prints "nvram: Error getting variable"
        die(f'cannot read the current boot-args ({result.returncode}): {result.stderr.decode(errors="replace")}')
    return result.stdout.decode(errors='replace').rstrip('\n').split('\t', 1)[-1] if not result.returncode else ''


def manifest_boot_args(meta):
    """The boot-args a fallback.json recorded ('boot-args<TAB>VALUE' from nvram, as rotate_fallbacks stores it)."""
    text = meta.get('boot_args') or ''
    return text.split('\t', 1)[1] if text.startswith('boot-args\t') else ''


def boot_token(value, key):
    return next((t.split('=', 1)[1] if '=' in t else '' for t in value.split() if t.split('=', 1)[0] == key), None)


def leaves_xe_unstarted(value):
    """True when VALUE arms BigSurfXe (bigsurfxe=1) but its stage 1 never starts: that waits for
    bigsurf-accel-boot=1, which matches the BigSurfIntelFramebuffer that only bigsurf-display=2 probes
    (BigSurfXe.cpp start). Such a boot ran the 2026-11-21 panic loop."""
    return boot_token(value, 'bigsurfxe') == '1' and not (
        boot_token(value, 'bigsurf-accel-boot') == '1' and boot_token(value, 'bigsurf-display') == '2')


def write_boot_args(value, run=False, current=None, check=True):
    """NVRAM boot-args := VALUE, and the booted ESP's EFI/OC/config.plist NVRAM.Add with it. RUN: VALUE is a run's;
    the everyday value (the live config's mark, else NVRAM now: CURRENT when the caller read it) is kept as the mark.
    Without RUN, VALUE is the everyday value and the mark goes. The fallbacks are never written: restoring
    fallback 1 brings back the everyday value of before the run."""
    with mounted('rw'):
        esp = MOUNT + '/EFI/OC'
        old = ssh(f'cat {esp}/config.plist')
        everyday = None
        if run:
            everyday = config_boot_args(plistlib.loads(old))[2] or (nvram_boot_args() if current is None else current)
            if not everyday.split():
                die('boot-args --run: no everyday value to record (NVRAM boot-args is empty); nothing was written')
        new = with_boot_args(old, value, False, everyday)
        if new != old:
            ocvalidate(new)
            put_files(esp, {'config.plist.incoming': new}, mkdir=False)
            ssh(f'cd {esp} && cp config.plist config.plist.before-boot-args-{stamp()} '
                '&& mv config.plist.incoming config.plist && sync')
            if sha256(ssh(f'cat {esp}/config.plist')) != sha256(new):
                die('EFI/OC/config.plist did not verify after writing boot-args; NVRAM was not written')
    return helper('boot-args', value, check=check)


def label_text(label):
    return ('  ' + label.encode('ascii', 'replace').decode() + '\r\n').encode()
OUR_CLASSES = ('VoodooUARTController', 'SurfaceSerialHubDriver', 'SurfaceHIDDevice',
               'SAMTelemetry', 'BigSurfGPIO', 'VoodooI2CController', 'BigSurfPower',
               'BigSurfWiFi', 'BigSurfBluetooth', 'BigSurfFramebuffer', 'BigSurfIntelFramebuffer', 'BigSurfAGDC')


DIAGNOSTIC_KEYS = {'bigsurf-present-trace', 'bigsurf-present-trace-after', 'bigsurf-present-trace-for',
                   'bigsurf-gpu-stats', '-bsp-telemetry', 'bigsurf-drm-diag', 'phyreadmaxus', 'tracephyreadus'}


def with_everyday_args(value, everyday):
    """VALUE plus each everyday token whose key VALUE does not set.

    A token's key is the text before '='. A lane's boot-args file lists what the lane tests;
    tokens every boot needs (the CPU frequency policy) live in one file, so a lane file that
    never heard of them cannot drop them."""
    tokens = value.split()
    # Old local everyday files can still carry diagnostic tokens. A run must request them in VALUE.
    keys = DIAGNOSTIC_KEYS.union(token.split('=', 1)[0] for token in tokens)
    added = [token for token in everyday.split() if token.split('=', 1)[0] not in keys]
    return ' '.join(tokens + added), added


def dropped_boot_args(current, value):
    """The tokens of the current boot-args whose key VALUE does not set: what writing VALUE would remove."""
    keys = {token.split('=', 1)[0] for token in value.split()}
    return [token for token in current.split() if token.split('=', 1)[0] not in keys]


def set_boot_args(value, exact=False, run=False, inert_ok=False):
    """surface.py boot-args. Without --exact, VALUE gets the everyday tokens it lacks and must keep every token set
    now (another lane's arguments): a write that would drop one is refused and nothing changes. --exact writes VALUE
    as given. --run: VALUE is for a run's boots, not the new everyday value (write_boot_args). A VALUE whose boot
    leaves xe stage 1 unstarted (leaves_xe_unstarted) is refused without --inert-ok."""
    if not exact and EVERYDAY_ARGS.exists():
        value, added = with_everyday_args(value, EVERYDAY_ARGS.read_text())
        if added:
            print('everyday tokens appended: ' + ' '.join(added), file=sys.stderr)
    current = nvram_boot_args()
    if not exact:
        dropped = dropped_boot_args(current, value)
        if dropped:
            die('boot-args: this value would drop ' + ' '.join(dropped) + ', set now; nothing was written. Add them '
                'to VALUE (a key VALUE sets replaces its token), or pass --exact to write VALUE as given')
    if leaves_xe_unstarted(value) and not inert_ok:
        die('boot-args: this value arms BigSurfXe (bigsurfxe=1) without bigsurf-accel-boot=1 and bigsurf-display=2, '
            'so xe stage 1 never starts in its boot; nothing was written. Pass --inert-ok (with --run for an inert '
            'install boot) if that boot is meant')
    print(write_boot_args(value, run, current).decode().strip())


def die(message):
    sys.exit('surface: ' + message)


def access():
    if not ACCESS.exists():
        die(f'{ACCESS} is missing (host, user, sudo_password)')
    return json.loads(ACCESS.read_text())


# Exit status of a command that needs the owner to reboot the Surface: on the device itself a reboot would end the
# session that asked for it, so the tools record it as pending and stop (docs/on-device.md).
OWNER_REBOOT = 3


def on_device():
    """True when this checkout runs on the Surface itself: the access file says so (tools/bigsurf.py bootstrap)."""
    return access().get('on_device') is True


def recorded_esp(which, required=False):
    """The partition GUID of BigSurf's ESP on the internal or external disk (WHICH), from the device facts file
    (README "Device facts file": internal_disk.esp, external_disk.esp). None when not recorded, unless REQUIRED,
    which refuses; a value that is not a partition GUID is always refused."""
    a = access()
    if 'esp' in a:
        die(f'{ACCESS}: the "esp" entry is replaced by internal_disk.esp and external_disk.esp '
            '(README "Device facts file"); move the GUIDs there')
    key = f'{which}_disk'
    guid = (a.get(key) or {}).get('esp')
    if guid is None:
        if required:
            die(f'{ACCESS} records no {key}.esp (the partition GUID of the target ESP, README "Device facts file"); '
                'nothing was written')
        return None
    if not GUID_RE.fullmatch(str(guid)):
        die(f'{key}.esp in {ACCESS} is not a partition GUID: {guid!r}')
    return str(guid).upper()


def target():
    a = access()
    return f"{a['user']}@{a['host']}"


def transport():
    """The way to the Surface the access file names (tools/surface_transport.py: ssh, or local on the device)."""
    try:
        return surface_transport.transport(access())
    except surface_transport.TransportError as e:
        die(str(e))


def ssh_run(command, data=None, timeout=300):
    return transport().run(command, data, timeout)


def ssh(command, data=None, check=True, timeout=300):
    result = ssh_run(command, data, timeout)
    if check and result.returncode:
        die(f'remote command failed ({result.returncode}): {command}\n{result.stderr.decode(errors="replace")}')
    return result.stdout


def helper(*args, check=True):
    return ssh('sudo -n ' + HELPER + ' ' + ' '.join(shlex.quote(a) for a in args), check=check)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def tree_hashes(path):
    return {str(f.relative_to(path)): sha256(f.read_bytes()) for f in sorted(path.rglob('*')) if f.is_file()}


def remote_hashes(directory):
    out = ssh(f'cd {shlex.quote(directory)} 2>/dev/null && find . -type f -exec shasum -a 256 {{}} + || true').decode()
    hashes = {}
    for line in out.splitlines():
        digest, name = line.split(None, 1)
        hashes[name[2:]] = digest
    return hashes


def stamp():
    return datetime.datetime.now().strftime('%Y%m%dT%H%M%S')


def read_lease():
    raw = ssh(f'cat {LEASE} 2>/dev/null || true').strip()
    return json.loads(raw) if raw else None


def require_lease(holder):
    lease = read_lease()
    if not lease:
        die('nobody holds the lease; run: surface.py lease take HOLDER')
    if lease['holder'] != holder:
        die(f"the lease is held by {lease['holder']} since {lease['since']}")


def record_esp():
    """#643: leave the ESP record aced reads (tools/surface_record.py); a failure only prints a warning."""
    try:
        import importlib.util
        spec = importlib.util.spec_from_file_location('surface_record',
                                                      pathlib.Path(__file__).with_name('surface_record.py'))
        record = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(record)
        line = record.update(ssh_run, lambda: access().get('sudo_password'),
                             lambda: sha256(ssh(f'cat {MOUNT}/EFI/OC/config.plist')), read_fallbacks, deploy_of)
    except Exception as error:
        line = f'warning: esp record not written: {error}'
    print(line, file=sys.stderr)


def esp_snapshot():
    import importlib.util
    spec = importlib.util.spec_from_file_location('esp_snapshot', pathlib.Path(__file__).with_name('esp_snapshot.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def save_esp(record, data):
    """The ESP as it was before a change, in RECORD: esp-before.manifest.json, .config.plist and
    a .delta.tar of the files the newest earlier record's snapshot does not hold
    (tools/esp_snapshot.py). When the snapshot fails or does not rebuild to DATA's hashes,
    the whole tar is written as esp-before.tar instead. Returns the path written."""
    snap = esp_snapshot()
    manifest = snap.paths(record, 'esp-before')[0]
    try:
        snap.write(record, 'esp-before', data, snap.base_for(record), source='esp-before.tar')
        snap.verify(manifest, *snap.tar_sums(data))
        return manifest
    except Exception as error:
        for path in snap.paths(record, 'esp-before'):
            path.unlink(missing_ok=True)
        print(f'warning: ESP snapshot failed ({error}); keeping the whole tar', file=sys.stderr)
        (record / 'esp-before.tar').write_bytes(data)
        return record / 'esp-before.tar'


def mounted(mode, guid=None):
    class Mount:
        def __enter__(self):
            try:
                helper('mount-' + mode, *(('--guid', guid) if guid else ()))
            except BaseException:
                # A mount that failed part-way (or lost the link) can still leave the ESP mounted.
                ssh_run(f'sudo -n {HELPER} unmount')
                raise
            return MOUNT

        def __exit__(self, *exc):
            # The record describes the booted system's ESP (the one mounted without --guid), after a clean change.
            if mode == 'rw' and guid is None and exc[0] is None:
                record_esp()
            if ssh_run(f'sudo -n {HELPER} unmount').returncode:
                print(f'warning: {MOUNT} did not unmount; run: surface.py status (it retries)', file=sys.stderr)
    return Mount()


def pull_esp(dest):
    dest = pathlib.Path(dest)
    dest.mkdir(parents=True, exist_ok=False)
    with mounted('ro'):
        data = ssh(f'cd {MOUNT} && tar -cf - EFI $(ls opencore-*.txt 2>/dev/null)')
    (dest / 'esp.tar').write_bytes(data)
    with tarfile.open(fileobj=io.BytesIO(data)) as archive:
        for member in archive.getmembers():
            if member.name.startswith('/') or '..' in pathlib.PurePath(member.name).parts:
                die(f'unsafe path in ESP archive: {member.name}')
        archive.extractall(dest)
    return dest


def load_kit(path):
    kit = pathlib.Path(path)
    meta = json.loads((kit / 'kit.json').read_text())
    for key in ('name', 'holder', 'risk', 'description'):
        if key not in meta:
            die(f'kit.json lacks {key}')
    if meta['risk'] not in ('unattended', 'attended'):
        die('risk must be unattended or attended')
    config = plistlib.loads((kit / 'config.plist').read_bytes())
    return kit, meta, config


def ocvalidate(data):
    if not OCVALIDATE.exists():
        print(f'warning: {OCVALIDATE} not found; ocvalidate skipped')
        return
    with tempfile.TemporaryDirectory() as tmp:
        path = pathlib.Path(tmp) / 'config.plist'
        path.write_bytes(data)
        result = subprocess.run([str(OCVALIDATE), str(path)], capture_output=True, text=True)
    if result.returncode:
        die('ocvalidate failed:\n' + result.stdout + result.stderr)


def kit_opencore(kit):
    """The kit's OpenCore.efi bytes, or None; only a build named in OPENCORE_BUILDS."""
    path = kit / 'OpenCore.efi'
    if not path.exists():
        return None
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() not in OPENCORE_BUILDS:
        die(f'{path} (sha256 {hashlib.sha256(data).hexdigest()}) is not a build named in OPENCORE_BUILDS')
    if sha256(data) in OPENCORE_FIXES:
        die(f'{path} is the stock {OPENCORE_BUILDS[sha256(data)]}; a kit carries its fixed build '
            f'{OPENCORE_FIXES[sha256(data)][0][:16]} (tools/build-efi.py patch-opencore)')
    return data


def opencore_kind(digest):
    """stock (a build with a fixed counterpart), patched (any other named build) or unknown."""
    return 'stock' if digest in OPENCORE_FIXES else 'patched' if digest in OPENCORE_BUILDS else 'unknown'


def opencore_label(digest):
    return f"{OPENCORE_BUILDS.get(digest, 'unknown build')} ({opencore_kind(digest)}, {str(digest)[:16]})"


def fixed_opencore(data):
    """The fixed counterpart of a stock OpenCore.efi, checked against OPENCORE_FIXES and OPENCORE_BUILDS."""
    stock = sha256(data)
    if stock not in OPENCORE_FIXES:
        die(f'OpenCore.efi {stock} has no fixed counterpart in OPENCORE_FIXES')
    want, fix = OPENCORE_FIXES[stock]
    fixed = fix(data)
    if sha256(fixed) != want or opencore_kind(want) != 'patched':
        die(f'the fix of OpenCore.efi {stock[:16]} gave {sha256(fixed)[:16]}, not the patched build {want[:16]}')
    return fixed


def with_file(tree, name, digest):
    """TREE (fallback_tree) with NAME's hash replaced by DIGEST, its sums and tree hash recomputed."""
    hashes = dict(tree['hashes'], **{name: digest})
    sums = ''.join(f'{h}  {n}\n' for n, h in hashes.items())
    return dict(tree, hashes=hashes, sums=sums, tree_sha256=sha256(sums.encode()))


def with_opencore(tree, digest):
    """TREE (fallback_tree) with OpenCore.efi's hash replaced by DIGEST."""
    return with_file(tree, 'OpenCore.efi', digest)


def validate(kit, data, config, esp_kexts, esp_acpi):
    ocvalidate(data)
    local = {p.name for p in (kit / 'Kexts').glob('*.kext')} if (kit / 'Kexts').exists() else set()
    for entry in config['Kernel']['Add']:
        if entry.get('Enabled') and entry['BundlePath'] not in local | esp_kexts:
            die(f"config enables {entry['BundlePath']}, which is neither in the kit nor on the ESP")
    acpi = {}
    existing = {name.casefold(): digest for name, digest in esp_acpi.items()}
    names = set()
    for path in sorted((kit / 'ACPI').glob('*')):
        if path.suffix.casefold() != '.aml':
            continue
        name = path.name
        key = name.casefold()
        if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]*', name) or path.is_symlink() or not path.is_file():
            die(f'invalid kit ACPI file: {path}')
        if key in names:
            die(f'{name} occurs twice in the kit ACPI directory')
        names.add(key)
        table = path.read_bytes()
        if key in existing:
            if sha256(table) != existing[key]:
                die(f'{name} exists on the ESP with different content; give the new AML a new name')
        else:
            acpi[name] = table
    for entry in config.get('ACPI', {}).get('Add', []):
        if entry.get('Enabled') and entry['Path'].casefold() not in names | existing.keys():
            die(f"config enables ACPI/{entry['Path']}, which is neither in the kit nor on the ESP")
    return local, acpi


def stage_acpi(tables):
    """Verify AML outside EFI/OC so a fallback does not copy the staged files."""
    directory = f'{MOUNT}/{ACPI_STAGE}'
    put_files(directory, tables)
    expected = {name: sha256(table) for name, table in tables.items()}
    staged = remote_hashes(directory)
    for name, digest in expected.items():
        if staged.get(name) != digest:
            die(f'ACPI/{name} did not verify after staging')
    return expected


def publish_acpi(esp, expected):
    """Move the verified AML into place after rotation, before activating the config."""
    directory = f'{MOUNT}/{ACPI_STAGE}'
    target = f'{esp}/ACPI'
    swap = ' && '.join(f'mv -n {directory}/{name} {target}/{name}' for name in expected)
    ssh(f'mkdir -p {target} && {swap} && sync')
    installed = remote_hashes(target)
    for name, digest in expected.items():
        if installed.get(name) != digest:
            die(f'ACPI/{name} did not verify after copying')
    ssh(f'rmdir {directory}', check=False)


def summarize(old, new):
    def kexts(c):
        return [e['BundlePath'] for e in c['Kernel']['Add'] if e.get('Enabled')]
    lines = []
    removed = [k for k in kexts(old) if k not in kexts(new)]
    added = [k for k in kexts(new) if k not in kexts(old)]
    if removed:
        lines.append('kexts disabled: ' + ', '.join(removed))
    if added:
        lines.append('kexts enabled: ' + ', '.join(added))
    for section in ('ACPI', 'Booter', 'DeviceProperties', 'Misc', 'NVRAM', 'PlatformInfo', 'UEFI'):
        if old.get(section) != new.get(section):
            lines.append(f'{section} changed')
    if {k: v for k, v in old['Kernel'].items() if k != 'Add'} != {k: v for k, v in new['Kernel'].items() if k != 'Add'}:
        lines.append('Kernel (other than Add) changed')
    return lines or ['no change in enabled kexts or other sections']


def macho_uuid(data):
    """LC_UUID of a 64-bit Mach-O, or of the x86_64 slice of a fat one."""
    if data[:4] == b'\xca\xfe\xba\xbe':
        for i in range(struct.unpack('>I', data[4:8])[0]):
            cputype, _, offset, size, _ = struct.unpack('>5I', data[8 + 20 * i:28 + 20 * i])
            if cputype == 0x01000007:
                return macho_uuid(data[offset:offset + size])
        return None
    if data[:4] != b'\xcf\xfa\xed\xfe':
        return None
    at = 32
    for _ in range(struct.unpack('<I', data[16:20])[0]):
        cmd, size = struct.unpack('<II', data[at:at + 8])
        if cmd == 0x1b:
            return str(uuid.UUID(bytes=data[at + 8:at + 24])).upper()
        at += size
    return None


def macos_junk(name):
    """AppleDouble and Finder files macOS leaves on FAT; OpenCore never opens them."""
    return any(part.startswith('._') or part == '.DS_Store' for part in name.split('/'))


def fallback_tree(archive_bytes):
    """What a fallback keeps of the EFI/OC tree in an ESP archive (tar -cf - EFI): every file OpenCore
    can open (OpenCore.efi, Drivers, Tools, ACPI, config.plist and the enabled kexts Kernel.Add names),
    without the config backups, disabled kexts and unreferenced kexts."""
    with tarfile.open(fileobj=io.BytesIO(archive_bytes)) as archive:
        members = {m.name[len('EFI/OC/'):]: m for m in archive.getmembers()
                   if m.isfile() and m.name.startswith('EFI/OC/') and not macos_junk(m.name)}
        if 'config.plist' not in members:
            die('EFI/OC/config.plist is missing on the ESP')
        config = plistlib.loads(archive.extractfile(members['config.plist']).read())
        entries = config['Kernel']['Add']
        bundles = {e['BundlePath'].split('/')[0] for e in entries if e.get('Enabled')}

        def kept(name):
            parts = name.split('/')
            if len(parts) == 1:
                return not name.startswith('config.plist.')
            return parts[0] != 'Kexts' or (len(parts) > 2 and parts[1] in bundles)
        files = {n: m for n, m in sorted(members.items()) if kept(n)}
        hashes = {n: sha256(archive.extractfile(m).read()) for n, m in files.items()}
        kexts = []
        for e in entries:
            base = 'Kexts/' + e['BundlePath']
            info = files.get(base + '/' + e.get('PlistPath', 'Contents/Info.plist'))
            exe = files.get(base + '/' + e['ExecutablePath']) if e.get('ExecutablePath') else None
            meta = plistlib.loads(archive.extractfile(info).read()) if info else {}
            kexts.append({'bundle': e['BundlePath'], 'enabled': bool(e.get('Enabled')), 'present': info is not None,
                          'id': meta.get('CFBundleIdentifier'), 'version': meta.get('CFBundleVersion'),
                          'uuid': macho_uuid(archive.extractfile(exe).read()) if exe else None})
    sums = ''.join(f'{h}  {n}\n' for n, h in hashes.items())
    roots = sorted({'/'.join(n.split('/')[:2]) if n.startswith('Kexts/') else n.split('/')[0] for n in files})
    return {'hashes': hashes, 'sums': sums, 'tree_sha256': sha256(sums.encode()), 'roots': roots,
            'kexts': kexts, 'size': sum(m.size for m in files.values())}


def deploy_of(config_sha, skip=None, data=None):
    """The newest deploy record that installed this config.plist. With DATA (its bytes), a config that differs
    from a record's only in boot-args (surface.py boot-args rewrote it after the install) matches too."""
    records = [r for r in sorted(DEPLOYS.glob('*'), reverse=True) if r != skip and (r / 'config.plist').exists()]
    for record in records:
        if sha256((record / 'config.plist').read_bytes()) == config_sha:
            return record
    if data is not None:
        want = without_boot_args(data)
        for record in records:
            try:
                if without_boot_args((record / 'config.plist').read_bytes()) == want:
                    return record
            except Exception:
                continue
    return None


def without_boot_args(data):
    """A config dict without the Apple boot-args entries with_boot_args writes (Add value, mark, Delete name)."""
    config = plistlib.loads(data)
    nvram = config.get('NVRAM', {})
    add = nvram.get('Add', {}).get(APPLE_BOOT_GUID, {})
    add.pop('boot-args', None)
    add.pop(EVERYDAY_MARK, None)
    delete = nvram.get('Delete', {}).get(APPLE_BOOT_GUID)
    if delete is not None:
        delete[:] = [n for n in delete if n != 'boot-args']
    for part in ('Add', 'Delete'):   # an entry with_boot_args created and nothing else uses
        if part in nvram and not nvram[part].get(APPLE_BOOT_GUID, True):
            del nvram[part][APPLE_BOOT_GUID]
    return config


def esp_free():
    return int(ssh(f"df -k {MOUNT} | tail -1 | awk '{{print $4}}'").split()[0]) * 1024


def slot_dir(n):
    return f'{MOUNT}/EFI/{FALLBACK_PREFIX}{n}'


def read_fallbacks():
    """{slot: fallback.json} for the slots on the mounted ESP ({} when it cannot be read)."""
    names = ssh(f'ls {MOUNT}/EFI').decode().split()
    slots = {}
    for n in range(1, FALLBACK_SLOTS + 1):
        if f'{FALLBACK_PREFIX}{n}' in names:
            try:
                slots[n] = json.loads(ssh(f'cat {slot_dir(n)}/{FALLBACK_META}'))
            except (SystemExit, ValueError):
                slots[n] = {}
    return slots


def slot_hashes(directory):
    return {n: h for n, h in remote_hashes(directory).items()
            if n not in (FALLBACK_META, FALLBACK_SUMS, FALLBACK_LABEL) and not macos_junk(n)}


def slot_size(directory):
    out = ssh(f"cd {shlex.quote(directory)} 2>/dev/null && find . -type f -exec stat -f '%z %N' {{}} + || true").decode()
    total = 0
    for line in out.splitlines():
        sz, name = line.split(None, 1)
        rel = name[2:]
        if rel not in (FALLBACK_META, FALLBACK_SUMS, FALLBACK_LABEL) and not macos_junk(rel):
            total += int(sz)
    return total


def rotate_fallbacks(archive_bytes, record, everyday=None):
    """Make the EFI/OC tree in ARCHIVE_BYTES (taken from the mounted ESP just now) fallback 1
    and shift 1..FALLBACK_SLOTS-1; the oldest slot is dropped. A tree that already is a slot moves to slot 1
    instead of being copied again. The copy is built under a temporary name, verified by hash
    and renamed into place; renames are the only steps that touch existing slots.
    The slot's config.plist applies EVERYDAY at every boot (with_boot_args; default: the archived config's
    everyday mark, else NVRAM boot-args now), so it is the archived config with that change."""
    efi = MOUNT + '/EFI'
    tree = fallback_tree(archive_bytes)
    with tarfile.open(fileobj=io.BytesIO(archive_bytes)) as archive:
        archived_config = archive.extractfile('EFI/OC/config.plist').read()
    if everyday is None:
        everyday = config_boot_args(plistlib.loads(archived_config))[2] or nvram_boot_args()
    slot_config = with_boot_args(archived_config, everyday, True)
    source_sha = tree['hashes']['config.plist']
    if slot_config != archived_config:
        tree = with_file(tree, 'config.plist', sha256(slot_config))
    fixed, stock = None, tree['hashes'].get('OpenCore.efi')
    if stock in OPENCORE_FIXES:
        # #676: a stock OpenCore.efi never becomes a fallback; the slot gets its fixed build instead.
        with tarfile.open(fileobj=io.BytesIO(archive_bytes)) as archive:
            fixed = fixed_opencore(archive.extractfile('EFI/OC/OpenCore.efi').read())
        tree = with_opencore(tree, sha256(fixed))
    slots = read_fallbacks()
    before = {n: m.get('label', '?') for n, m in slots.items()}
    ssh(f'rm -rf {efi}/{FALLBACK_NEW}')
    same = [n for n, m in sorted(slots.items()) if m.get('tree_sha256') == tree['tree_sha256']]
    if same:
        top = same[0]
        action = f'EFI/OC already is fallback {top}' + ('' if top == 1 else '; moved to slot 1')
        if top == 1:
            return {'action': action, 'before': before, 'after': before}
        ssh(f'mv {slot_dir(top)} {efi}/{FALLBACK_NEW}')
    else:
        need = tree['size'] + len(tree['sums']) + (1 << 20)
        dropped = ''
        if esp_free() < need and FALLBACK_SLOTS in slots:
            ssh(f'rm -rf {slot_dir(FALLBACK_SLOTS)} && sync')
            del slots[FALLBACK_SLOTS]
            dropped = f'; dropped {before[FALLBACK_SLOTS]} first for space'
        free = esp_free()
        if free < need:
            die(f'the ESP has {free} bytes free and a fallback needs {need}; run surface.py prune')
        source = deploy_of(source_sha, skip=record, data=archived_config)
        kit = json.loads((source / 'kit.json').read_text())['name'] if source and (source / 'kit.json').exists() else 'unknown'
        archived = stamp()
        when = datetime.datetime.strptime((source.name if source else archived)[:15], '%Y%m%dT%H%M%S')
        label = f"{when:%Y-%m-%d %H:%M} {kit if source else 'unrecorded (no deploy record installed it)'}"
        manifest = {'label': label, 'kit': kit, 'source_record': source.name if source else None,
                    'archived_by': record.name, 'archived': archived, 'config_sha256': tree['hashes']['config.plist'],
                    'source_config_sha256': source_sha,
                    'tree_sha256': tree['tree_sha256'], 'size': tree['size'],
                    'boot_args': ssh('nvram boot-args 2>/dev/null || true').decode().strip(),
                    'boot_args_applied': ' '.join(everyday.split()), 'kexts': tree['kexts']}
        new = f'{efi}/{FALLBACK_NEW}'
        roots = ' '.join(shlex.quote(r) for r in tree['roots'])
        ssh(f'mkdir {new} && cd {efi}/OC && COPYFILE_DISABLE=1 tar -cf - {roots} | (cd {new} && tar -xf -)')
        if slot_config != archived_config:
            put_files(new, {'config.plist': slot_config}, mkdir=False)
        if fixed is not None:
            put_files(new, {'OpenCore.efi': fixed}, mkdir=False)
            manifest['opencore_fixed'] = {'from': stock, 'to': sha256(fixed)}
        ssh(f'cat > {new}/{FALLBACK_SUMS}', data=tree['sums'].encode())
        ssh(f'cat > {new}/{FALLBACK_META}', data=(json.dumps(manifest, indent=1) + '\n').encode())
        ssh(f'cat > {new}/{FALLBACK_LABEL}', data=label_text(label))
        ssh('sync')
        if slot_hashes(new) != tree['hashes']:
            ssh(f'rm -rf {new}', check=False)
            die('the new fallback did not verify after copying; EFI/OC and the existing fallbacks are unchanged')
        top = FALLBACK_SLOTS
        action = 'EFI/OC copied to fallback 1' + dropped + ('; its stock OpenCore.efi stored as the fixed build'
                                                           if fixed is not None else '')
        if top in slots:
            ssh(f'rm -rf {slot_dir(top)}')
            action += f'; dropped {before[top]}'
    moves = [f'mv {slot_dir(n)} {slot_dir(n + 1)}' for n in range(top - 1, 0, -1) if n in slots]
    ssh(' && '.join(moves + [f'mv {efi}/{FALLBACK_NEW} {slot_dir(1)}', 'sync']))
    after = {n: m.get('label', '?') for n, m in read_fallbacks().items()}
    return {'action': action, 'before': before, 'after': after}


def rescue_files():
    return {'OpenShell.efi': (OC_BUILD / 'Tools/OpenShell.efi').read_bytes(),
            'OpenControl.efi': (OC_BUILD / 'Tools/OpenControl.efi').read_bytes(),
            'entries.nsh': ENTRIES_NSH, **SCRIPTS}


def ensure_rescue(dry_run=False):
    """Keep EFI/BigSurf holding OpenShell.efi (started by the 'BigSurf UEFI shell' boot
    entry), OpenControl.efi, entries.nsh, which creates the boot entries once, and the
    scripts the picker entries run (use.nsh, undo.nsh, list.nsh). Returns the files written
    (or that would be written)."""
    for need in ('Tools/OpenShell.efi', 'Tools/OpenControl.efi', 'Drivers/OpenRuntime.efi'):
        if not (OC_BUILD / need).exists():
            die(f'{OC_BUILD / need} is missing; build OpenCore from refs.lock into build/oc')
    # OpenControl drives the OpenRuntime that OpenCore loaded; they must come from one build.
    esp_runtime = ssh(f'shasum -a 256 {MOUNT}/EFI/OC/Drivers/OpenRuntime.efi').split()[0].decode()
    if esp_runtime != sha256((OC_BUILD / 'Drivers/OpenRuntime.efi').read_bytes()):
        die(f'{OC_BUILD} is not the OpenCore build on the ESP (OpenRuntime.efi differs)')
    wanted = rescue_files()
    directory = f'{MOUNT}/EFI/{RESCUE}'
    present = remote_hashes(directory)
    changes = sorted(n for n, data in wanted.items() if present.get(n) != sha256(data))
    if dry_run or not changes:
        return changes
    put_files(directory, {n: wanted[n] for n in changes})
    present = remote_hashes(directory)
    if any(present.get(n) != sha256(data) for n, data in wanted.items()):
        die(f'EFI/{RESCUE} did not verify after copying')
    return changes


def put_files(directory, files, mkdir=True):
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode='w') as archive:
        for name, data in files.items():
            info = tarfile.TarInfo(name)
            info.size = len(data)
            archive.addfile(info, io.BytesIO(data))
    ssh(('mkdir -p ' + directory + ' && ' if mkdir else '') + f'cd {directory} && tar -xf - && sync',
        data=buffer.getvalue())


def esp_role(want=None):
    """The role of the mounted ESP from EFI/BigSurf/role, and whether the file is there. An ESP
    without the file is the external ESP the tools have always written (it gets the file on the
    next write); an internal ESP gets its file from esp seed, so one without it is refused."""
    text = ssh(f'cat {MOUNT}/EFI/{RESCUE}/{ROLE_FILE} 2>/dev/null || true').decode(errors='replace').split()
    role = text[0] if text else None
    if role is not None and role not in ROLES.values():
        die(f'EFI/{RESCUE}/{ROLE_FILE} names an unknown role {role!r}')
    if role is None and want == 'internal':
        die(f'the mounted ESP has no EFI/{RESCUE}/{ROLE_FILE}; an internal ESP is initialised by surface.py esp seed')
    if want and role and role != want:
        die(f'the mounted ESP has the role {role}, not {want}')
    return role or 'external', role is not None


def role_files(role):
    text = (role + '\r\n').encode()
    return {ROLE_FILE: text, f'{ROLE_FILE}-{role}': text}


def ensure_role(role, dry_run=False):
    """Write EFI/BigSurf/role and its marker role-ROLE when missing. An ESP never changes its role.
    Returns the files written (or that would be written)."""
    directory = f'{MOUNT}/EFI/{RESCUE}'
    present = remote_hashes(directory)
    other = sorted(n for n in present if n.startswith(ROLE_FILE + '-') and n != f'{ROLE_FILE}-{role}')
    if other:
        die(f'EFI/{RESCUE} already holds {", ".join(other)}; an ESP keeps its role')
    wanted = role_files(role)
    changes = sorted(n for n, data in wanted.items() if present.get(n) != sha256(data))
    if dry_run or not changes:
        return changes
    put_files(directory, {n: wanted[n] for n in changes})
    present = remote_hashes(directory)
    if any(present.get(n) != sha256(data) for n, data in wanted.items()):
        die(f'EFI/{RESCUE}/{ROLE_FILE} did not verify after copying')
    return changes


def ensure_picker_config(dry_run=False, role='external'):
    """Add the picker entries and ExposeSensitiveData bit 0 to the installed EFI/OC/config.plist,
    keeping the old one as a dated backup. True when it changed (or would change)."""
    esp = MOUNT + '/EFI/OC'
    old = ssh(f'cat {esp}/config.plist')
    new = with_picker_entries(old, role)
    if new == old or dry_run:
        return new != old
    ocvalidate(new)
    put_files(esp, {'config.plist.incoming': new}, mkdir=False)
    ssh(f'cd {esp} && cp config.plist config.plist.before-picker-entries-{stamp()} '
        '&& mv config.plist.incoming config.plist && sync')
    if sha256(ssh(f'cat {esp}/config.plist')) != sha256(new):
        die('EFI/OC/config.plist did not verify after adding the picker entries')
    return True


def ensure_slots(dry_run=False, role='external'):
    """Give every fallback its label.txt and the picker entries in its config.plist, so that a
    restored fallback keeps the entries. A slot made before the entries existed gets its
    config.plist, SHA256SUMS and fallback.json rewritten together and verified. A slot whose config does not
    apply boot-args at every boot gets the value its fallback.json recorded when it was made (with_boot_args);
    one without a recorded value is left so and named in a warning. Returns the slots changed (or that would
    change)."""
    changed = []
    for n, meta in sorted(read_fallbacks().items()):
        directory = slot_dir(n)
        files = {}
        if ssh(f'cat {directory}/{FALLBACK_LABEL} 2>/dev/null || true') != label_text(meta.get('label', '?')):
            files[FALLBACK_LABEL] = label_text(meta.get('label', '?'))
        old = ssh(f'cat {directory}/config.plist')
        new = with_picker_entries(old, role)
        if not config_boot_args(plistlib.loads(new))[1]:
            recorded = manifest_boot_args(meta)
            if recorded.split():
                new = with_boot_args(new, recorded, True)
                meta['boot_args_applied'] = ' '.join(recorded.split())
            else:
                print(f'warning: fallback {n} recorded no boot-args; it keeps the NVRAM value when restored',
                      file=sys.stderr)
        sums = {}
        if new != old:
            for line in ssh(f'cat {directory}/{FALLBACK_SUMS}').decode().splitlines():
                digest, name = line.split(None, 1)
                sums[name] = digest
            sums['config.plist'] = sha256(new)
            text = ''.join(f'{h}  {k}\n' for k, h in sums.items())
            meta.update(config_sha256=sums['config.plist'], tree_sha256=sha256(text.encode()),
                        picker_entries_added=stamp())
            files.update({'config.plist': new, FALLBACK_SUMS: text.encode(),
                          FALLBACK_META: (json.dumps(meta, indent=1) + '\n').encode()})
        if not files:
            continue
        changed.append(n)
        if dry_run:
            continue
        put_files(directory, files, mkdir=False)
        if sums and slot_hashes(directory) != sums:
            die(f'fallback {n} did not verify after adding the picker entries')
    return changed


def read_sums(directory):
    sums = {}
    for line in ssh(f'cat {directory}/{FALLBACK_SUMS} 2>/dev/null || true').decode().splitlines():
        digest, name = line.split(None, 1)
        sums[name] = digest
    return sums


def sums_text(sums):
    return ''.join(f'{h}  {k}\n' for k, h in sums.items())


def fix_fallback_opencore(dry_run=False, holder=None):
    """#676: give every fallback slot whose OpenCore.efi is a stock build in OPENCORE_FIXES its fixed build, and
    change nothing else OpenCore reads. Per slot: the slot must verify against its SHA256SUMS and fallback.json and
    its config.plist must pass ocvalidate; the fixed build is written as OpenCore.efi.incoming, read back by hash and
    renamed over OpenCore.efi (so the slot always holds one complete build), then SHA256SUMS and fallback.json are
    rewritten the same way and every other file is compared with its hash from before. A slot whose OpenCore.efi
    already is a patched build is left alone; one interrupted after the rename gets its SHA256SUMS finished; an
    unknown build or a slot that does not verify is refused (exit 1 after the other slots). Returns the lines."""
    if not dry_run:
        if holder:
            require_lease(holder)
        elif not read_lease():
            die('take the lease before changing the fallbacks')
    lines, refused, done = [], [], []
    record = None
    with mounted('ro' if dry_run else 'rw'):
        slots = read_fallbacks()
        if not slots:
            die('no fallbacks on the ESP')
        for n, meta in sorted(slots.items()):
            directory, name = slot_dir(n), f'fallback {n}'
            leftovers = [k for k in remote_hashes(directory) if k.endswith('.incoming')]
            if leftovers and not dry_run:
                ssh(f'cd {directory} && rm -f ' + ' '.join(shlex.quote(k) for k in leftovers) + ' && sync')
            sums = read_sums(directory)
            present = {k: v for k, v in slot_hashes(directory).items() if not k.endswith('.incoming')}
            on_disk, listed = present.get('OpenCore.efi'), sums.get('OpenCore.efi')
            if (not sums or set(present) != set(sums) or not listed
                    or any(present[k] != sums[k] for k in sums if k != 'OpenCore.efi')
                    or sha256(sums_text(sums).encode()) != meta.get('tree_sha256')):
                refused.append(f'{name}: does not verify against its {FALLBACK_SUMS} and {FALLBACK_META}; left alone')
                continue
            if on_disk != listed:
                if OPENCORE_FIXES.get(listed, (None,))[0] != on_disk:
                    refused.append(f'{name}: OpenCore.efi {str(on_disk)[:16]} is not what {FALLBACK_SUMS} lists '
                                   f'({listed[:16]}) nor its fixed build; left alone')
                    continue
                stock, want, fixed = listed, on_disk, None   # renamed by an interrupted run; finish the sums
            elif opencore_kind(on_disk) == 'patched':
                lines.append(f'{name}: already {opencore_label(on_disk)}; unchanged')
                continue
            elif opencore_kind(on_disk) == 'unknown':
                refused.append(f'{name}: OpenCore.efi {on_disk[:16]} is not a build named in OPENCORE_BUILDS; left alone')
                continue
            else:
                data = ssh(f'cat {directory}/OpenCore.efi')
                if sha256(data) != on_disk:
                    refused.append(f'{name}: OpenCore.efi read over ssh does not match its sha256; left alone')
                    continue
                stock, fixed = on_disk, fixed_opencore(data)
                want = sha256(fixed)
            try:
                ocvalidate(ssh(f'cat {directory}/config.plist'))
            except SystemExit as error:
                refused.append(f'{name}: config.plist fails ocvalidate ({error}); left alone')
                continue
            verb = 'would replace' if dry_run else 'replaced'
            line = f'{name}: {verb} OpenCore.efi {stock} -> {want}'
            if dry_run:
                lines.append(line + ('' if fixed is not None else ' (only the sums are left to write)'))
                continue
            if record is None:
                record = DEPLOYS / f'{stamp()}-fallback-opencore'
                record.mkdir(parents=True)
                save_esp(record, ssh(f'cd {MOUNT} && tar -cf - EFI'))
            if fixed is not None:
                put_files(directory, {OPENCORE_INCOMING: fixed}, mkdir=False)
                if remote_hashes(directory).get(OPENCORE_INCOMING) != want:
                    ssh(f'rm -f {directory}/{OPENCORE_INCOMING} && sync', check=False)
                    die(f'{name}: the fixed OpenCore.efi did not read back by hash; the slot is unchanged')
                ssh(f'cd {directory} && mv {OPENCORE_INCOMING} OpenCore.efi && sync')
            new_sums = dict(sums, **{'OpenCore.efi': want})
            text = sums_text(new_sums)
            meta.update(tree_sha256=sha256(text.encode()),
                        opencore_fixed={'from': stock, 'to': want, 'at': stamp(), 'by': record.name})
            files = {FALLBACK_SUMS: text.encode(), FALLBACK_META: (json.dumps(meta, indent=1) + '\n').encode()}
            put_files(directory, {k + '.incoming': v for k, v in files.items()}, mkdir=False)
            got = remote_hashes(directory)
            if any(got.get(k + '.incoming') != sha256(v) for k, v in files.items()):
                die(f'{name}: {FALLBACK_SUMS} / {FALLBACK_META} did not read back; OpenCore.efi is the fixed build, '
                    'rerun to finish')
            ssh(f'cd {directory} && mv {FALLBACK_SUMS}.incoming {FALLBACK_SUMS} '
                f'&& mv {FALLBACK_META}.incoming {FALLBACK_META} && sync')
            if slot_hashes(directory) != new_sums:
                die(f'{name}: the slot does not match its hashes from before with OpenCore.efi {want[:16]}')
            lines.append(line)
            done.append({'slot': n, 'from': stock, 'to': want})
    if record is not None:
        (record / 'fallback-opencore.json').write_text(json.dumps({'replaced': done, 'refused': refused}, indent=1) + '\n')
        lines.append(f'record: {record}')
    if refused:
        print('\n'.join(lines))
        die('refused:\n' + '\n'.join(refused))
    return lines


def rotate_only():
    """Rotate the fallbacks without installing a kit (fills slot 1 the first time)."""
    if not read_lease():
        die('take the lease before rotating the fallbacks')
    record = DEPLOYS / f'{stamp()}-fallback-rotate'
    with mounted('rw'):
        record.mkdir(parents=True)
        before = ssh(f'cd {MOUNT} && tar -cf - EFI')
        save_esp(record, before)
        rotation = rotate_fallbacks(before, record)
    (record / 'fallbacks.json').write_text(json.dumps(rotation, indent=1) + '\n')
    print('fallbacks: ' + rotation['action'])


def fallbacks(setup=False, dry_run=False):
    if setup and not dry_run and not read_lease():
        die('take the lease before writing EFI/BigSurf')
    with mounted('rw' if setup and not dry_run else 'ro'):
        role, tagged = esp_role()
        if setup:
            # The role file goes first: the new scripts act only on an ESP that has it.
            written = ensure_role(role, dry_run)
            verb = 'would write' if dry_run else 'wrote'
            print(f'EFI/{RESCUE}: {verb} {", ".join(written)} ({role})' if written else f'EFI/{RESCUE}/{ROLE_FILE}: {role}')
            changes = ensure_rescue(dry_run)
            verb = 'would write' if dry_run else 'wrote'
            print(f'EFI/{RESCUE}: {verb} {", ".join(changes)}' if changes else f'EFI/{RESCUE} is up to date')
            verb = 'would add' if dry_run else 'added'
            print(f'EFI/OC/config.plist: {verb} the picker entries' if ensure_picker_config(dry_run, role)
                  else 'EFI/OC/config.plist has the picker entries')
            slots = ensure_slots(dry_run, role)
            verb = 'would update' if dry_run else 'updated'
            print(f'fallbacks: {verb} the label and picker entries of ' + ', '.join(map(str, slots)) if slots
                  else 'fallbacks: labels and picker entries are up to date')
            if dry_run:
                print(ENTRIES_NSH.decode().replace('\r\n', '\n'), end='')
            return
        rows = []
        for n, meta in sorted(read_fallbacks().items()):
            sums = read_sums(slot_dir(n))
            present = slot_hashes(slot_dir(n))
            ok = bool(sums) and present == sums and sha256(sums_text(sums).encode()) == meta.get('tree_sha256')
            enabled = sum(1 for k in meta.get('kexts', []) if k.get('enabled'))
            rows.append((f"fallback {n}: BigSurf fallback {n} ({meta.get('label', '?')}) from {meta.get('source_record')}, "
                         f"archived {meta.get('archived')} by {meta.get('archived_by')}, {meta.get('size', 0) / 1e6:.1f} MB, "
                         f"{enabled} kexts enabled, {'verified' if ok else 'DOES NOT VERIFY'} "
                         f"{str(meta.get('tree_sha256'))[:16]}, OpenCore.efi {opencore_label(present.get('OpenCore.efi'))}",
                         ssh(f'cat {slot_dir(n)}/config.plist 2>/dev/null || true')))
        rescue = remote_hashes(f'{MOUNT}/EFI/{RESCUE}')
        current = ssh(f'cat {MOUNT}/EFI/OC/config.plist')
        efi_oc = sha256(ssh(f'cat {MOUNT}/EFI/OC/OpenCore.efi'))
        free = esp_free()
    # Platform ID2: each tree's SMBIOS model, and whether it carries EFI/OC's identity (by fingerprint).
    oc_model, oc_fp = slot_identity(current)
    print(f'EFI/OC: OpenCore.efi {opencore_label(efi_oc)}, model {oc_model}')
    rows = [f'{row}, model {model}' + ('' if fp == oc_fp else ', another identity than EFI/OC') + slot_boot_args_note(data)
            for row, (model, fp), data in ((row, slot_identity(data), data) for row, data in rows)]
    print('\n'.join(rows) or 'no fallbacks on the ESP')
    print(f'ESP role: {role}' + ('' if tagged else f' (no EFI/{RESCUE}/{ROLE_FILE} yet; the next install writes it)'))
    print(f'EFI/{RESCUE}: ' + (', '.join(sorted(rescue)) or 'missing; run surface.py fallbacks setup'))
    print('picker entries in EFI/OC/config.plist: ' +
          ('yes' if with_picker_entries(current, role) == current else 'no; run surface.py fallbacks setup'))
    print(f'ESP free: {free / 1e6:.1f} MB')


def slot_boot_args_note(data):
    """What a fallback's config does with boot-args, for the fallbacks list."""
    try:
        value, applied, _ = config_boot_args(plistlib.loads(data))
    except Exception:
        return ', boot-args unreadable'
    return f', boot-args applied ({len(value.split())} tokens)' if applied and value else \
        ', boot-args NOT applied (surface.py fallbacks setup adds the recorded value)'


def identity_tools():
    """tools/identity.py: the PlatformInfo identity fingerprints (Platform ID2)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location('surface_identity', pathlib.Path(__file__).with_name('identity.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def slot_identity(data):
    """(model, fingerprint) of a config.plist's bytes; ('none', None) when it cannot be read."""
    try:
        model, fp = identity_tools().identity_of(plistlib.loads(data))
    except Exception:
        return 'unreadable', None
    return model or 'none', fp


def hibernation_blockers(remote):
    """What keeps an ESP write waiting (#681), from what `hibernate status` reads, as (kind, text): 'armed' for
    the arm record or a power source whose hibernatemode is not 0, 'pending' for a hibernation variable in NVRAM
    (an image is pending), 'unreadable' when pmset does not answer."""
    out = []
    if remote.read_state():
        out.append(('armed', f'hibernation is armed ({HIBERNATE_STATE})'))
    try:
        custom, _ = pmset_readings(remote)
    except HibernateRefusal as error:
        return out + [('unreadable', str(error))]
    for source, values in sorted(custom.items()):
        if values.get('hibernatemode', '0') != '0':
            out.append(('armed', f"{source} hibernatemode {values['hibernatemode']}"))
    for name in HIBERNATE_VARS:
        if remote.text(f'nvram {APPLE_BOOT_GUID}:{name}'):
            out.append(('pending', f'{APPLE_BOOT_GUID}:{name} is set (a hibernation image is pending)'))
    return out


def hibernation_kit(config):
    """A hibernation-run config (tools/prepare-hibernate-kit.py): Misc.Boot.HibernateMode NVRAM and an enabled
    HibernationFixup in Kernel.Add."""
    boot = config.get('Misc', {}).get('Boot', {})
    return boot.get('HibernateMode') == 'NVRAM' and any(
        e.get('Enabled') and e.get('BundlePath') == 'HibernationFixup.kext' for e in config.get('Kernel', {}).get('Add', []))


def hibernation_gate(new, while_armed=False, switch=None, remote=None):
    """#681 H1.1a: refuse to write the config NEW to an ESP while a hibernation image is pending (the next boot
    would restore it under the new config), and while hibernation is armed (a hibernate before the install's
    reboot would do the same) unless NEW is itself a hibernation-run kit and WHILE_ARMED (--while-armed) is
    given. An identity SWITCH (its log line) is refused in either state."""
    blockers = hibernation_blockers(remote or SurfaceHibernate())
    if not blockers:
        return
    pending = [text for kind, text in blockers if kind != 'armed']
    armed = [text for kind, text in blockers if kind == 'armed']
    clear, why = 'surface.py hibernate disarm first', ''
    if pending:
        clear = 'reboot (the boot restores or drops the image), then surface.py hibernate disarm'
    elif switch:
        why = '; an identity switch waits for disarm'
    elif not while_armed:
        why = '; only a hibernation-run kit installs while armed, with --while-armed'
    elif not hibernation_kit(new):
        why = '; the config lacks Misc.Boot.HibernateMode NVRAM or HibernationFixup (not a hibernation-run kit)'
    else:
        return
    head = f'{switch}: refused while ' if switch else 'refused while '
    die(head + '; '.join(pending + armed) + why + f' ({clear}); nothing was written')


def identity_guard(current, new, allowed, target='the ESP'):
    """Platform ID2: refuse the config NEW when its PlatformInfo identity (serial, MLB, UUID, ROM, model) differs
    from CURRENT's, compared by fingerprint so no value is printed, unless ALLOWED (--identity-change). Returns the
    log line of a switch, else None; hibernation_gate refuses a switch while hibernation is armed or pending."""
    ident = identity_tools()
    (old_model, old_fp), (new_model, new_fp) = ident.identity_of(current), ident.identity_of(new)
    if old_fp == new_fp:
        return None
    line = f'identity change: {old_model} {old_fp} -> {new_model} {new_fp}'
    if not allowed:
        die(f'{line}: the config carries another machine identity than {target}. An identity switch is its own '
            'step (tools/identity.py, Platform ID3): pass --identity-change to make it; nothing was written')
    return line


def install(path, reboot=False, holder=None, esp_role_wanted=None, identity_change=False, while_armed=False):
    kit, meta, _ = load_kit(path)
    require_lease(holder or meta['holder'])
    # --esp ext|int: the ESP with that role, by its GUID in the device facts file when recorded,
    # else the booted one; either way its role file must agree before anything is written.
    want = ROLES[esp_role_wanted] if esp_role_wanted else None
    guid = recorded_esp(want) if want else None
    record = DEPLOYS / f"{stamp()}-{meta['name']}"
    now = nvram_boot_args()
    # Every read (role, existing kexts, the before-snapshot, hash comparisons) runs on a read-only
    # mount; the ESP is mounted read-write only for the write phase, so a link lost while reading
    # never leaves it mounted read-write.
    with mounted('ro', guid):
        role, tagged = esp_role(want)
        esp = MOUNT + '/EFI/OC'
        current = plistlib.loads(ssh(f'cat {esp}/config.plist'))
        # A run's boot-args are set (boot-args --run): the everyday value is the live config's mark, else NVRAM now.
        mark = config_boot_args(current)[2]
        everyday = mark or now
        # What goes on the ESP is the kit's config with the picker entries for this ESP's role,
        # ExposeSensitiveData bit 0 (a kit need not carry either) and the boot-args set now in NVRAM.Add, with the
        # mark carried over (with_boot_args: the live config never deletes boot-args).
        data = with_boot_args(with_picker_entries((kit / 'config.plist').read_bytes(), role), now, False, mark)
        config = plistlib.loads(data)
        esp_kexts = set(ssh(f'ls {esp}/Kexts').decode().split())
        local, acpi = validate(kit, data, config, esp_kexts, remote_hashes(f'{esp}/ACPI'))
        identity_line = identity_guard(current, config, identity_change, f'the {role} ESP')
        hibernation_gate(config, while_armed, identity_line)
        opencore = kit_opencore(kit)
        if opencore is not None and sha256(ssh(f'cat {esp}/OpenCore.efi')) == sha256(opencore):
            opencore = None  # already installed
        record.mkdir(parents=True)
        before = ssh(f'cd {MOUNT} && tar -cf - EFI')
        save_esp(record, before)
        (record / 'summary.txt').write_text('\n'.join(summarize(current, config)) + '\n')
        shutil.copy2(kit / 'kit.json', record / 'kit.json')
        (record / 'config.plist').write_bytes(data)
        new = []
        for name in sorted(local):
            mine = tree_hashes(kit / 'Kexts' / name)
            if name in esp_kexts:
                if remote_hashes(f'{esp}/Kexts/{name}') != mine:
                    die(f'{name} exists on the ESP with different content; give the new build a new name')
            else:
                new.append(name)
    with mounted('rw', guid):
        staged_acpi = stage_acpi(acpi) if acpi else {}
        rotation = rotate_fallbacks(before, record, everyday)
        (record / 'fallbacks.json').write_text(json.dumps(rotation, indent=1) + '\n')
        if staged_acpi:
            publish_acpi(esp, staged_acpi)
        # The role file goes before the scripts: the new scripts act only on an ESP that has it.
        role_written = ensure_role(role)
        if (OC_BUILD / 'Tools/OpenControl.efi').exists():
            try:
                ensure_rescue()
            except SystemExit as error:
                print(f'warning: EFI/{RESCUE} not updated: {error}', file=sys.stderr)
        try:
            ensure_slots(role=role)
        except SystemExit as error:
            print(f'warning: fallback labels and picker entries not updated: {error}', file=sys.stderr)
        buffer = io.BytesIO()
        with tarfile.open(fileobj=buffer, mode='w') as archive:
            for name in new:
                archive.add(kit / 'Kexts' / name, arcname=f'Kexts/{name}')
            info = tarfile.TarInfo('config.plist.incoming')
            info.size = len(data)
            archive.addfile(info, io.BytesIO(data))
            if opencore is not None:
                info = tarfile.TarInfo('OpenCore.efi.incoming')
                info.size = len(opencore)
                archive.addfile(info, io.BytesIO(opencore))
        backup = f"config.plist.before-{meta['name']}-{stamp()}"
        swap = ' && mv OpenCore.efi.incoming OpenCore.efi' if opencore is not None else ''
        ssh(f'cd {esp} && tar -xf - && cp config.plist {backup} && mv config.plist.incoming config.plist{swap} && sync',
            data=buffer.getvalue())
        for name in new:
            if remote_hashes(f'{esp}/Kexts/{name}') != tree_hashes(kit / 'Kexts' / name):
                die(f'{name} did not verify after copying')
        if sha256(ssh(f'cat {esp}/config.plist')) != sha256(data):
            die('config.plist did not verify after copying')
        if opencore is not None and sha256(ssh(f'cat {esp}/OpenCore.efi')) != sha256(opencore):
            die('OpenCore.efi did not verify after copying; fallback 1 holds the previous EFI/OC')
    log = [f"installed {meta['name']} ({meta['risk']}) for {holder or meta['holder']}", f'backup on ESP: EFI/OC/{backup}',
           'new kexts: ' + (', '.join(new) or 'none'),
           *(['new ACPI: ' + ', '.join(acpi)] if acpi else []), 'fallbacks: ' + rotation['action'],
           'OpenCore.efi: ' + (OPENCORE_BUILDS[sha256(opencore)] if opencore is not None else 'unchanged'),
           f'ESP role: {role}' + (f' (wrote EFI/{RESCUE}/' + f', EFI/{RESCUE}/'.join(role_written) + ')' if role_written else '')
           ] + ([identity_line] if identity_line else []) + summarize(current, config)
    (record / 'install.log').write_text('\n'.join(log) + '\n')
    print('\n'.join(log))
    print(f'record: {record.relative_to(ROOT)}')
    if reboot:
        if meta['risk'] == 'attended':
            print('risk is attended: make sure the owner is at the Surface')
        request_reboot()


def reboot_event(event):
    REBOOT_LOG.parent.mkdir(parents=True, exist_ok=True)
    event = {'recorded_utc': datetime.datetime.now(datetime.timezone.utc).isoformat(), **event}
    with REBOOT_LOG.open('a') as stream:
        stream.write(json.dumps(event) + '\n')
        stream.flush()
        os.fsync(stream.fileno())


def boot_probe(timeout=8):
    try:
        result = transport().run('sysctl -n kern.bootsessionuuid; sysctl -n kern.boottime', text=True,
                                 timeout=timeout, connect_timeout=5)
        lines = result.stdout.strip().splitlines()
        return lines if result.returncode == 0 and len(lines) >= 2 else None
    except subprocess.TimeoutExpired:
        return None


# How long the reboot request's ssh session may stay open. The helper's reboot does not return before the machine goes
# down, and a slow shutdown (sometimes ending in a watchdog panic) held the session past ssh's 300 s in run Z8, so the
# tool raised TimeoutExpired although the Surface rebooted. The session dies with the machine; wait() then watches for
# the new boot.
REBOOT_ISSUE_TIMEOUT = 30


def issue_reboot():
    """Sends the helper's reboot and returns how the session ended: 'returned' (exit 0), 'dropped' (ssh's 255: the
    connection went down with the machine) or 'held open' (still open after REBOOT_ISSUE_TIMEOUT, left to the
    shutdown). Any other exit is the helper refusing: die with its output."""
    command = 'sudo -n ' + HELPER + ' reboot'
    try:
        result = ssh_run(command, timeout=REBOOT_ISSUE_TIMEOUT)
    except subprocess.TimeoutExpired:
        return 'held open'
    if result.returncode == 0:
        return 'returned'
    if result.returncode == 255:
        return 'dropped'
    die(f'reboot refused ({result.returncode}): {command}\n{result.stderr.decode(errors="replace")}')


def request_reboot():
    ok, message = read_boot_check()
    if not ok:
        die(f'not rebooting: {message}. Set the default in the OpenCore picker (Ctrl+Enter on macOS).')
    before = boot_probe() or boot_probe(timeout=20)
    if not before:
        die('not rebooting: the current boot (kern.bootsessionuuid) cannot be read, so its end could not be told '
            'from a new boot')
    request = {'event': 'reboot_requested', 'request_id': str(time.time_ns()),
               'requested_epoch': time.time(), 'old_boot_uuid': before[0] if before else None}
    device = on_device()
    if device:
        request['on_device'] = True
    reboot_event(request)
    temporary = REBOOT_PENDING.with_suffix('.tmp')
    temporary.write_text(json.dumps(request) + '\n')
    temporary.replace(REBOOT_PENDING)
    if device:
        reboot_event({'event': 'reboot_left_to_owner', 'request_id': request['request_id']})
        print(f'owner: reboot. {message}. The reboot is recorded as pending ({REBOOT_PENDING.name}); after it, '
              'run: python3 -I tools/surface.py wait')
        sys.exit(OWNER_REBOOT)
    session = issue_reboot()
    reboot_event({'event': 'reboot_issued', 'request_id': request['request_id'], 'session': session})
    return session


def wait(timeout=900):
    start = time.monotonic()
    request = json.loads(REBOOT_PENDING.read_text()) if REBOOT_PENDING.exists() else {}
    if on_device():
        return wait_on_device(request)
    attempts = 0
    time.sleep(min(20, timeout))
    while time.monotonic() - start < timeout:
        attempts += 1
        probe = boot_probe(timeout=min(8, max(.1, timeout - (time.monotonic() - start))))
        if probe and (not request.get('old_boot_uuid') or probe[0] != request['old_boot_uuid']):
            elapsed = round(time.monotonic() - start, 3)
            event = {'event': 'ssh_ready', 'request_id': request.get('request_id'),
                     'wait_seconds': elapsed, 'probe_attempts': attempts,
                     'boot_uuid': probe[0], 'boot_time': probe[1],
                     'reboot_to_ssh_seconds': round(time.time() - request['requested_epoch'], 3)
                         if request else None}
            reboot_event(event)
            if request:
                REBOOT_PENDING.unlink(missing_ok=True)
            print(f'online after {int(elapsed)} s; boot time {probe[1]}')
            print(f'reboot timing log: {REBOOT_LOG}')
            return
        time.sleep(min(10, max(0, timeout - (time.monotonic() - start))))
    reboot_event({'event': 'ssh_timeout', 'request_id': request.get('request_id'),
                  'wait_seconds': round(time.monotonic() - start, 3), 'probe_attempts': attempts})
    die(f'not reachable after {timeout} s: the Surface needs someone at the device')


def wait_on_device(request):
    """wait on the Surface itself: one reading of the boot session. A new boot since the pending request clears it;
    the same boot means the owner has not rebooted yet (exit OWNER_REBOOT)."""
    probe = boot_probe() or boot_probe(timeout=20)
    if not probe:
        die(f'the boot session (kern.bootsessionuuid) cannot be read through {transport().describe()}')
    if request.get('old_boot_uuid') and probe[0] == request['old_boot_uuid']:
        print(f'owner: reboot (requested at {request.get("requested_epoch")}; this is still the boot it was '
              'requested in)')
        sys.exit(OWNER_REBOOT)
    reboot_event({'event': 'ssh_ready', 'request_id': request.get('request_id'), 'on_device': True,
                  'boot_uuid': probe[0], 'boot_time': probe[1],
                  'reboot_to_ssh_seconds': round(time.time() - request['requested_epoch'], 3) if request else None})
    REBOOT_PENDING.unlink(missing_ok=True)
    print(f'new boot {probe[0]}; boot time {probe[1]}' if request else f'no reboot pending; boot {probe[0]}')


def collect(dest):
    dest = pathlib.Path(dest)
    dest.mkdir(parents=True, exist_ok=False)
    commands = {
        'system.txt': 'sw_vers; uname -a; uptime; sysctl kern.boottime hw.activecpu; nvram boot-args',
        'kexts.txt': "kmutil showloaded --list-only 2>/dev/null | grep -v com.apple",
        'ioreg.txt': ' ; '.join(f'ioreg -r -l -c {c} 2>/dev/null' for c in OUR_CLASSES),
        'kernel-errors.txt': '/usr/bin/log show --last boot --style compact --predicate '
                             + shlex.quote('process == "kernel" AND (messageType == error OR eventMessage CONTAINS[c] "panic")')
                             + ' 2>/dev/null | tail -400',
        'nvram.plist': 'nvram -x -p',
    }
    for name, command in commands.items():
        (dest / name).write_bytes(ssh(command, check=False, timeout=600))
    print(f'collected into {dest}')


def config_bundles(data, enabled_only=True):
    """The kext bundle directories a config.plist's Kernel.Add names."""
    entries = plistlib.loads(data).get('Kernel', {}).get('Add', [])
    return {e['BundlePath'].split('/')[0] for e in entries if e.get('BundlePath') and (e.get('Enabled') or not enabled_only)}


# clean-run: a run's agent deletes its run folder's artifacts once the run's report is written. Only the
# folder's *.md reports stay; private/'s own files (the access file, coord/ notes, install records, kits)
# are never inside a run folder, and the command refuses anything that is not a folder under private/.
def clean_run(folder, base=None):
    """Delete every file in run folder `folder` except its *.md reports; returns (files, bytes) removed."""
    base = pathlib.Path(base or ROOT / 'private').resolve()
    run = pathlib.Path(folder).resolve()
    if run == base or base not in run.parents or not run.is_dir():
        die(f'clean-run: {folder} is not a run folder under {base}')
    if any(part in ('coord', 'kits', 'deploys', 'platform', 'helper-receipts', 'identity') for part in run.relative_to(base).parts):
        die(f'clean-run: {folder} holds private/ state, not a run')
    files = size = 0
    for path in sorted(run.rglob('*'), reverse=True):   # children before their folders
        if path.is_symlink() or path.is_file():
            if path.suffix == '.md' and not path.is_symlink():
                continue
            size += 0 if path.is_symlink() else path.stat().st_size
            path.unlink()
            files += 1
        elif path.is_dir() and not any(path.iterdir()):
            path.rmdir()
    return files, size


def prune(kits, backups=3, logs=20, unnamed_kexts=False, dry_run=False):
    """Delete ESP kexts that neither the baseline, the installed config nor KITS
    use, disabled kexts inside kept fallbacks, fallback slots past FALLBACK_SLOTS,
    all but the newest config backups, and old OpenCore logs. The ESP is
    snapshotted locally first (save_esp).

    UNNAMED_KEXTS: the kexts kept are instead the ones a config.plist left on the ESP
    names (enabled or not): EFI/OC/config.plist, the config backups kept, config.plist.replaced-1..4,
    and every EFI/OC-fallback-N/config.plist; KITS still adds theirs, and kept fallbacks are
    not pruned internally. DRY_RUN lists what would be deleted and changes nothing."""
    if not dry_run and not read_lease():
        die('take the lease before pruning')
    keep = set()
    for kit in ([] if unnamed_kexts else [BASELINE]) + [pathlib.Path(k) for k in kits]:
        _, _, config = load_kit(kit)
        keep |= {e['BundlePath'] for e in config['Kernel']['Add'] if e.get('Enabled')}
    record = DEPLOYS / f'{stamp()}-prune'
    with mounted('ro' if dry_run else 'rw'):
        oc = MOUNT + '/EFI/OC'
        installed = ssh(f'cat {oc}/config.plist')
        keep |= config_bundles(installed, enabled_only=not unnamed_kexts)
        efi_names = ssh(f'ls {MOUNT}/EFI').decode().split()
        extra_slots = sorted(
            n for n in efi_names
            if n.startswith(FALLBACK_PREFIX) and n[len(FALLBACK_PREFIX):].isdigit()
            and int(n[len(FALLBACK_PREFIX):]) > FALLBACK_SLOTS
        )
        # A fallback's config.plist copied back into EFI/OC must find its kexts there.
        fallbacks = read_fallbacks()
        slot_prunes = []
        for n, meta in sorted(fallbacks.items()):
            if unnamed_kexts:
                keep |= {k['bundle'].split('/')[0] for k in meta.get('kexts', []) if k.get('present')}
                continue
            slot_cfg = ssh(f'cat {slot_dir(n)}/config.plist 2>/dev/null || true')
            enabled = config_bundles(slot_cfg, enabled_only=True) if slot_cfg else {
                k['bundle'].split('/')[0] for k in meta.get('kexts', []) if k.get('enabled')
            }
            keep |= enabled
            fb_kexts = ssh(f'ls {slot_dir(n)}/Kexts 2>/dev/null || true').decode().split()
            fb_old = [k for k in fb_kexts if k.endswith('.kext') and k not in enabled]
            if fb_old:
                slot_prunes.append((n, meta, enabled, fb_old))
        if unnamed_kexts:
            for slot in (n for n in efi_names if n.startswith(FALLBACK_PREFIX) and n not in extra_slots):
                found = ssh(f'ls {MOUNT}/EFI/{shlex.quote(slot)}').decode().split()
                if 'config.plist' in found:
                    keep |= config_bundles(ssh(f'cat {MOUNT}/EFI/{shlex.quote(slot)}/config.plist'), enabled_only=False)
        if not dry_run:
            record.mkdir(parents=True)
            archive = save_esp(record, ssh(f'cd {MOUNT} && tar -cf - EFI $(ls opencore-*.txt 2>/dev/null)'))
        configs = ssh(f'cd {oc} && ls -t config.plist.* 2>/dev/null || true').decode().split()
        # The picker's restore keeps its own last four (config.plist.replaced-1..4) for undo.
        for name in (c for c in configs if c.startswith(REPLACED)):
            keep |= config_bundles(ssh(f'cat {oc}/{name}'), enabled_only=not unnamed_kexts)
        configs = [c for c in configs if not c.startswith(REPLACED)]
        old_configs = configs[backups:]
        if unnamed_kexts:
            for name in configs[:backups]:
                keep |= config_bundles(ssh(f'cat {oc}/{name}'), enabled_only=False)
        kexts = ssh(f'ls {oc}/Kexts').decode().split()
        old_kexts = [k for k in kexts if k.endswith('.kext') and k not in keep]
        oc_logs = sorted(ssh(f'cd {MOUNT} && ls opencore-*.txt 2>/dev/null || true').decode().split())
        old_logs = oc_logs[:-logs] if len(oc_logs) > logs else []
        for name in old_kexts + old_configs + old_logs + extra_slots + [k for _, _, _, fb_old in slot_prunes for k in fb_old]:
            if '/' in name or name.startswith('.'):
                die(f'refusing to delete {name}')
        targets = ([f'{oc}/Kexts/{k}' for k in old_kexts]
                   + [f'{oc}/{c}' for c in old_configs]
                   + [f'{MOUNT}/{l}' for l in old_logs]
                   + [f'{MOUNT}/EFI/{s}' for s in extra_slots]
                   + [f'{slot_dir(n)}/Kexts/{k}' for n, _, _, fb_old in slot_prunes for k in fb_old])
        if targets and not dry_run:
            ssh('rm -rf ' + ' '.join(shlex.quote(t) for t in targets) + ' && sync')
        if slot_prunes and not dry_run:
            for n, meta, enabled, _ in slot_prunes:
                directory = slot_dir(n)
                sums = slot_hashes(directory)
                text = sums_text(sums)
                updated = dict(meta)
                updated['tree_sha256'] = sha256(text.encode())
                updated['size'] = slot_size(directory)
                updated['kexts'] = [
                    dict(k, present=False, uuid=None) if k.get('bundle', '').split('/')[0] not in enabled else k
                    for k in meta.get('kexts', [])
                ]
                put_files(directory, {FALLBACK_SUMS: text.encode(),
                                      FALLBACK_META: (json.dumps(updated, indent=1) + '\n').encode()}, mkdir=False)
                if slot_hashes(directory) != sums:
                    die(f'fallback {n} did not verify after pruning')
    verb = 'would delete' if dry_run else 'deleted'
    slot_summary = '; '.join(f'fallback {n}: {", ".join(fb_old)}' for n, _, _, fb_old in slot_prunes)
    log = [f'kept kexts: {", ".join(sorted(k for k in kexts if k in keep))}',
           f'{verb} kexts: {", ".join(old_kexts) or "none"}',
           f'kept config backups: {", ".join(configs[:backups]) or "none"}',
           f'{verb} config backups: {", ".join(old_configs) or "none"}',
           f'{verb} OpenCore logs: {len(old_logs)}',
           f'{verb} fallbacks: {", ".join(extra_slots) or "none"}',
           f'{verb} fallback kexts: {slot_summary or "none"}']
    if dry_run:
        print('\n'.join(['dry run: nothing changed'] + log))
        return
    log.append(f'archive: {archive.relative_to(ROOT)}')
    (record / 'prune.log').write_text('\n'.join(log) + '\n')
    print('\n'.join(log))


SEED_DIRS = [f'{FALLBACK_PREFIX}{n}' for n in range(FALLBACK_SLOTS, 0, -1)] + ['OC', RESCUE]  # BigSurf (the role) last
BCFG_DUMP = 'bcfg-dump.txt'   # written by entries.nsh on the ESP itself
SEED_RECORD = 'seed.json'   # EFI/BigSurf/seed.json, written after every directory verified


def seed_target(guid):
    """The helper's inspect line for GUID, refused unless it is the device facts' internal_disk.esp, not the
    booted ESP, named BSESP, without EFI/Microsoft, and either empty or an internal ESP of ours (a rerun).
    Returns the fields."""
    if not GUID_RE.fullmatch(guid or ''):
        die('esp seed needs --esp with the partition GUID of the new ESP (diskutil info DISKnSm: Disk / Partition UUID)')
    want = recorded_esp('internal', required=True)
    if guid.upper() != want:
        die(f'esp seed writes only internal_disk.esp {want}, not {guid}')
    r = ssh_run(f'sudo -n {HELPER} inspect --guid {shlex.quote(guid)}')
    if r.returncode:
        die('the helper refused the partition: ' + r.stderr.decode(errors='replace').strip())
    fields = dict(kv.split('=', 1) for kv in r.stdout.decode().split() if '=' in kv)
    part, name, booted = fields.get('part'), fields.get('name', '').replace('_', ' '), fields.get('booted')
    holds = set(filter(None, fields.get('holds', '').split(',')))
    role = fields.get('role', 'none')
    if fields.get('source') != 'boot-path':
        die('boot-path is absent: install a kit (the tools set ExposeSensitiveData bit 0) and restart first, so the '
            'tools know which ESP booted once a second one exists')
    if part == booted:
        die(f'{part} is the ESP OpenCore booted from; seed initialises a second, empty ESP')
    if name != SEED_NAME:
        die(f'{part} has the GPT name {name!r}, not {SEED_NAME}')
    if 'ms' in holds:
        die(f'{part} holds EFI/Microsoft; seed never writes the Windows ESP')
    if role not in ('none', 'internal') or (role == 'none' and holds & {'oc', 'bs'}):
        die(f'{part} is not empty (holds {", ".join(sorted(holds))}, role {role}); seed initialises an empty ESP '
            'or reruns on the internal ESP it made')
    fields['holds_set'] = holds
    return fields


def seed_expected(archive_bytes, remote):
    """{dir: {relative path: bytes}} that seed writes, from the booted ESP's archive (tar of EFI/<SEED_DIRS>):
    every file hash-checked against REMOTE (the ESP's own shasum of each directory), without macOS junk, EFI/OC's
    dated config backups and the role files; then each config.plist with the internal picker entries (slots get
    SHA256SUMS and fallback.json to match) and the role files internal."""
    files = {d: {} for d in SEED_DIRS}
    with tarfile.open(fileobj=io.BytesIO(archive_bytes)) as archive:
        for m in archive.getmembers():
            parts = pathlib.PurePosixPath(m.name).parts
            if m.name.startswith('/') or '..' in parts:
                die(f'unsafe path in ESP archive: {m.name}')
            if not m.isfile() or len(parts) < 2 or parts[0] not in files:
                continue
            rel = '/'.join(parts[1:])
            data = archive.extractfile(m).read()
            if macos_junk(rel) or (parts[0] == RESCUE and rel == BCFG_DUMP):
                continue
            want = remote.get(parts[0], {}).get(rel)
            if want != sha256(data):
                die(f'EFI/{parts[0]}/{rel}: the copy read over ssh does not match the ESP\'s sha256 ({want}); nothing written')
            files[parts[0]][rel] = data
    for d in SEED_DIRS:
        listed = {n for n in remote.get(d, {}) if not macos_junk(n) and not (d == RESCUE and n == BCFG_DUMP)}
        if listed != set(files[d]):
            die(f'EFI/{d}: the archive and the ESP\'s listing differ ({sorted(listed ^ set(files[d]))[:3]}); nothing written')
        if not files[d]:
            die(f'EFI/{d} is missing or empty on the booted ESP; seed copies EFI/OC, {FALLBACK_SLOTS} fallbacks and EFI/{RESCUE}')
    oc = files['OC']
    for n in [n for n in oc if n.startswith('config.plist.before-')]:
        del oc[n]
    oc['config.plist'] = with_picker_entries(oc['config.plist'], 'internal')
    for n in range(1, FALLBACK_SLOTS + 1):
        slot = files[f'{FALLBACK_PREFIX}{n}']
        new = with_picker_entries(slot['config.plist'], 'internal')
        if new != slot['config.plist']:
            sums = [line.split(None, 1) for line in slot[FALLBACK_SUMS].decode().splitlines()]
            text = ''.join(f'{sha256(new) if name == "config.plist" else h}  {name}\n' for h, name in sums)
            meta = json.loads(slot[FALLBACK_META])
            meta.update(config_sha256=sha256(new), tree_sha256=sha256(text.encode()), picker_entries='internal')
            slot.update({'config.plist': new, FALLBACK_SUMS: text.encode(),
                         FALLBACK_META: (json.dumps(meta, indent=1) + '\n').encode()})
    rescue = files[RESCUE]
    for n in [n for n in rescue if n == ROLE_FILE or n.startswith(ROLE_FILE + '-') or n == SEED_RECORD]:
        del rescue[n]
    rescue.update(role_files('internal'))
    rescue['entries.nsh'] = ENTRIES_NSH   # with the internal-only BigSurf OpenCore entry
    return files


def tree_of(hashes):
    return sha256(''.join(f'{h}  {n}\n' for n, h in sorted(hashes.items())).encode())


def seed_tree_sha(files):
    return {d: tree_of({n: sha256(data) for n, data in fs.items()}) for d, fs in files.items()}


def seed_present(directory):
    return {n: h for n, h in remote_hashes(directory).items() if not macos_junk(n) and n not in (SEED_RECORD, BCFG_DUMP)}


def check_seed_mount(guid):
    """The mounted ESP is GUID and holds no EFI/Microsoft (the helper checked before mounting; this is the read
    of what actually got mounted)."""
    got = ssh(f'/usr/sbin/diskutil info -plist {MOUNT} | /usr/bin/plutil -extract DiskUUID raw -o - -').decode().strip()
    if got.upper() != guid.upper():
        die(f'{MOUNT} is partition {got}, not {guid}; nothing written')
    if ssh(f'test -e {MOUNT}/EFI/Microsoft && echo ms || true').strip():
        die(f'{MOUNT} holds EFI/Microsoft; seed never writes the Windows ESP')


def esp_seed(guid, dry_run=False, holder=None, identity_change=False, while_armed=False):
    """#660 M6: give the target ESP (internal_disk.esp, GPT name BSESP) the booted ESP's OpenCore: EFI/OC, the
    four fallbacks EFI/OC-fallback-1..4 and EFI/BigSurf (no EFI/BOOT), every file verified by hash on both sides,
    each config.plist with the picker entries for role internal and ExposeSensitiveData bit 0, ocvalidate'd, and
    EFI/BigSurf/role internal. Each directory is built under EFI/<dir>.seed-new, verified, then renamed into
    place; EFI/BigSurf/seed.json is written last. A rerun writes nothing when the ESP still holds what seed.json
    names; an internal ESP that changed since (install --esp int) is refused. Returns the summary lines."""
    fields = seed_target(guid)
    part = fields['part']
    if not dry_run:
        require_lease(holder)
    with mounted('ro'):
        role, _ = esp_role('external')
        names = set(ssh(f'ls {MOUNT}/EFI').decode().split())
        missing = [d for d in SEED_DIRS if d not in names]
        if missing:
            die(f'the booted ESP lacks EFI/{", EFI/".join(missing)}; seed copies EFI/OC, {FALLBACK_SLOTS} fallbacks '
                f'and EFI/{RESCUE} (surface.py fallbacks setup / rotate first)')
        remote = {d: remote_hashes(f'{MOUNT}/EFI/{d}') for d in SEED_DIRS}
        archive = ssh(f'cd {MOUNT}/EFI && tar -cf - {" ".join(SEED_DIRS)}')
    files = seed_expected(archive, remote)
    for d in ['OC'] + [f'{FALLBACK_PREFIX}{n}' for n in range(1, FALLBACK_SLOTS + 1)]:
        ocvalidate(files[d]['config.plist'])
        if sha256(files[d].get('OpenCore.efi', b'')) in OPENCORE_FIXES:
            die(f'EFI/{d}/OpenCore.efi is a stock build with a fixed counterpart (#676); run surface.py fallbacks '
                'fix-opencore (or install a kit with the fixed build) first; nothing written')
    trees = seed_tree_sha(files)
    size = sum(len(b) for fs in files.values() for b in fs.values())
    with mounted('ro', guid):
        check_seed_mount(guid)
        present = {d: seed_present(f'{MOUNT}/EFI/{d}') for d in SEED_DIRS}
        record = ssh(f'cat {MOUNT}/EFI/{RESCUE}/{SEED_RECORD} 2>/dev/null || true').strip()
        target_config = ssh(f'cat {MOUNT}/EFI/OC/config.plist 2>/dev/null || true')
        free = int(ssh(f"df -k {MOUNT} | awk 'NR == 2 {{print $4}}'").strip() or 0) * 1024
    want = {d: {n: sha256(b) for n, b in fs.items()} for d, fs in files.items()}
    todo = [d for d in SEED_DIRS if present[d] != want[d]]
    if record:
        old = json.loads(record).get('trees', {})
        drifted = [d for d in SEED_DIRS if old.get(d) and present[d] and tree_of(present[d]) != old[d]]
        if drifted:
            die(f'{part} changed since it was seeded (EFI/{", EFI/".join(drifted)}); it is the internal ESP now: '
                'use surface.py install --esp int, not seed')
    try:
        target = plistlib.loads(target_config) if target_config.strip() else None
    except Exception:
        target = None   # not a config of ours: nothing to compare (the drift check above covers a seeded ESP)
    seeded = plistlib.loads(files['OC']['config.plist'])
    switch = identity_guard(target, seeded, identity_change, part) if target is not None else None
    hibernation_gate(seeded, while_armed, switch)
    lines = [f'{part} ({SEED_NAME}, {guid}): from the booted ESP (role {role}), {size >> 20} MiB in '
             f'{sum(len(fs) for fs in files.values())} files',
             'to write: ' + (', '.join(f'EFI/{d}' for d in todo) or 'nothing (already seeded, every file verified)')]
    if dry_run or not todo:
        print('\n'.join(lines + (['dry run: nothing was written'] if dry_run and todo else [])))
        return lines
    need = sum(len(b) for d in todo for b in files[d].values()) + (8 << 20)
    if free < need:
        die(f'{part} has {free >> 20} MiB free, the copy needs {need >> 20} MiB; nothing written')
    with mounted('rw', guid):
        check_seed_mount(guid)
        efi = f'{MOUNT}/EFI'
        for d in todo:
            new = f'{efi}/{d}.seed-new'
            ssh(f'rm -rf {shlex.quote(new)} && mkdir -p {efi}')
            put_files(new, files[d])
            if seed_present(new) != want[d]:
                die(f'EFI/{d}.seed-new did not verify after copying; EFI/{d} is unchanged')
            ssh(f'cd {efi} && rm -rf {d}.seed-old && {{ [ ! -e {d} ] || mv {d} {d}.seed-old; }} && mv {d}.seed-new {d} '
                f'&& rm -rf {d}.seed-old && sync')
            if seed_present(f'{efi}/{d}') != want[d]:
                die(f'EFI/{d} did not verify after the rename')
        record = {'seeded': stamp(), 'guid': guid, 'source_role': role, 'trees': trees}
        put_files(f'{efi}/{RESCUE}', {SEED_RECORD: (json.dumps(record, indent=1) + '\n').encode()}, mkdir=False)
        if json.loads(ssh(f'cat {efi}/{RESCUE}/{SEED_RECORD}'))['trees'] != trees:
            die(f'EFI/{RESCUE}/{SEED_RECORD} did not verify')
    lines.append(f'seeded {part}: ' + ', '.join(f'EFI/{d}' for d in todo) + f'; role internal; EFI/{RESCUE}/{SEED_RECORD}')
    print('\n'.join(lines))
    return lines


def install_helper():
    a = access()
    script = (ROOT / 'tools/surface-esp-helper.sh').read_bytes()
    rule = f"{a['user']} ALL=(root) NOPASSWD: {HELPER}\n"
    staging = ssh('mktemp -d /tmp/bigsurf-helper.XXXXXX').decode().strip()
    ssh(f'cat > {staging}/helper', data=script)
    ssh(f'cat > {staging}/sudoers', data=rule.encode())
    steps = ' && '.join([
        f'/usr/sbin/visudo -cf {staging}/sudoers',
        'mkdir -p /usr/local/libexec',
        f'install -o root -g wheel -m 755 {staging}/helper {HELPER}',
        f'install -o root -g wheel -m 440 {staging}/sudoers /etc/sudoers.d/bigsurf',
        '/usr/sbin/visudo -c',
    ])
    ssh(f"sudo -S -p '' sh -c {shlex.quote(steps)}; rm -rf {staging}", data=(a['sudo_password'] + '\n').encode())
    print(helper('device').decode().strip(), 'is the ESP; helper and sudoers rule installed')


# The OpenCore picker saves the default in Boot0080. Using bless can replace
# it with a macOS device path that OpenCore cannot match (docs/agent-guides/surface.md).
# For a full path, compare the hardware nodes before the first media node with
# the booted OpenCore.efi path. If boot-path is hidden (ExposeSensitiveData
# bit 0 clear), require the external disk's PCI path fragment instead.
# RequestBootVarRouting is on, so OpenRuntime routes this read to OpenCore's own default,
# 4D1FDA02-...:OCBt0080, which OcSetDefaultBootEntry writes (DefaultEntryChoice.c). With it
# stale, OpenCore takes the next valid OCBtOrder option, Boot0000 (Windows).
# The picker fix: highlight the running macOS and press Enter while holding Ctrl or =/+ (Configuration.tex,
# AllowSetDefault note 2: =/+ for firmware that drops modifiers); plain Enter saves nothing.
# A short-form Boot0080 (tools/surface-bootdefault.py: the path starts at the HD node) has no
# hardware nodes; OpenCore finds the partition by GPT GUID and number wherever the disk sits
# (BootEntryManagement.c "short-form (prefix)", ExpandDevicePath.c BmExpandPartitionDevicePath).
# It passes when that partition is the APFS physical store of the running macOS and its file path
# is that volume group's Preboot boot.efi (diskutil info -plist /).
BOOT0080_FIX = ('owner fix: at the OpenCore picker highlight the running macOS (its volume name), '
                'hold Ctrl (or =/+) and press Enter; '
                'its OpenCore log then reads "DEF:1" and "Setting default - Success"')
BOOT0080_VAR = '8BE4DF61-93CA-11D2-AA0D-00E098032B8C:Boot0080'
BOOT_PATH_VAR = '4D1FDA02-38C7-4A6A-9CC6-4BCCA8B30102:boot-path'
BOOT0080_PATTERN = 'Pci(0xD,0x0)'
# A default on the internal NVMe can be valid even when OpenCore booted externally.
# boot_check also verifies the running macOS partition and boot.efi path in that case (#659).
INTERNAL_NVME = 'PciRoot(0x0)/Pci(0x1C,0x0)/Pci(0x0,0x0)/NVMe('


def nvram_bytes(text):
    """The value of one `nvram NAME` line ('NAME<TAB>value', bytes other than printable ASCII
    as %xx) as bytes."""
    value = text.rstrip('\n').split('\t', 1)[1]
    out, i = bytearray(), 0
    while i < len(value):
        if value[i] == '%' and re.fullmatch(r'[0-9a-fA-F]{2}', value[i + 1:i + 3]):
            out.append(int(value[i + 1:i + 3], 16))
            i += 3
        else:
            out += value[i].encode('latin-1')
            i += 1
    return bytes(out)


def hardware_nodes(blob):
    """The nodes of an EFI_LOAD_OPTION's device path before its first media node, as text in
    the form of EDK2's device path to text."""
    attributes, length = struct.unpack_from('<IH', blob, 0)
    i = 6
    while blob[i:i + 2] != b'\0\0':
        i += 2
    description = blob[6:i].decode('utf-16le')
    i += 2
    end, nodes = i + length, []
    while i + 4 <= end:
        kind, sub, size = struct.unpack_from('<BBH', blob, i)
        body = blob[i + 4:i + size]
        if kind in (4, 0x7f) or size < 4:
            break
        if (kind, sub) == (2, 1) and struct.unpack_from('<I', body)[0] in (0x0a0341d0, 0x0a0841d0):
            hid, uid = struct.unpack_from('<II', body)
            nodes.append(('PciRoot' if hid == 0x0a0341d0 else 'PcieRoot') + f'(0x{uid:X})')
        elif (kind, sub) == (1, 1):
            nodes.append(f'Pci(0x{body[1]:X},0x{body[0]:X})')
        elif (kind, sub) == (3, 5):
            nodes.append(f'USB(0x{body[0]:X},0x{body[1]:X})')
        elif (kind, sub) == (3, 0x12):
            nodes.append('Sata(0x{:X},0x{:X},0x{:X})'.format(*struct.unpack_from('<HHH', body)))
        elif (kind, sub) == (3, 0x17) or (kind, sub, size) == (3, 0x16, 16):
            # 0x17 is the UEFI NVM Express Namespace node (NSID, IEEE EUI-64; length 16). 0x16 is the
            # spec's SAS Extended node (length 32), but Apple's NVMe driver and the macOS installer
            # write the NVMe Namespace layout with subtype 0x16 (#661); OpenCore corrects the subtype
            # before it locates a boot option ("NVMe subtype correction", Configuration.tex; ScanPolicy
            # OC_SCAN_ALLOW_DEVICE_SASEX "SAS and Mac NVMe"), so both name the same namespace.
            namespace = struct.unpack_from('<I', body)[0]
            nodes.append(f'NVMe(0x{namespace:X},' + '-'.join(f'{b:02X}' for b in reversed(body[4:12])) + ')')
        else:
            nodes.append(f'Path({kind},{sub},{body.hex().upper()})')
        i += size
    return description, nodes


def short_form_target(blob):
    """(partition number, partition GUID, file path) when the load option's device path starts
    at a GPT HD node, else None."""
    return hd_target(blob, first=True)


def hd_target(blob, first=False):
    """(partition number, partition GUID, file path) of the load option's GPT HD node and the media
    nodes after it; with FIRST only when the device path starts at it. None without one."""
    _, length = struct.unpack_from('<IH', blob, 0)
    i = 6
    while blob[i:i + 2] != b'\0\0':
        i += 2
    i += 2
    end = i + length
    while True:
        kind, sub, size = struct.unpack_from('<BBH', blob, i)
        if (kind, sub) == (4, 1):
            break
        if first or size < 4 or (kind, sub) == (0x7f, 0xff) or i + size + 4 > end:
            return None
        i += size
    if size != 42 or blob[i + 40:i + 42] != b'\2\2':
        raise ValueError('HD node is not a GPT partition')
    number = struct.unpack_from('<I', blob, i + 4)[0]
    guid = str(uuid.UUID(bytes_le=blob[i + 24:i + 40])).upper()
    i, path = i + size, ''
    while i + 4 <= end:
        kind, sub, size = struct.unpack_from('<BBH', blob, i)
        if size < 4 or (kind, sub) == (0x7f, 0xff):
            break
        if kind != 4:
            raise ValueError('a non-media node follows the HD node')
        if sub == 4:
            path += blob[i + 4:i + size].decode('utf-16le').rstrip('\0')
        i += size
    return number, guid, path


def boot_check(boot0080_line, boot_path_line, pattern=BOOT0080_PATTERN, macos_store=None):
    """(ok, message) for the `nvram` lines of Boot0080 and boot-path (None when absent).
    MACOS_STORE is (partition number, partition GUID, APFS volume group UUID) of the running
    macOS's physical store, needed for a short-form Boot0080."""
    if not boot0080_line:
        return False, 'Boot0080 is missing'
    try:
        blob = nvram_bytes(boot0080_line)
        description, nodes = hardware_nodes(blob)
        short = short_form_target(blob)
        target = hd_target(blob)
    except (IndexError, struct.error, UnicodeDecodeError, ValueError) as error:
        return False, f'Boot0080 is not a load option ({error})'
    if short:
        number, guid, path = short
        default = f'{description} HD({number},GPT,{guid})/{path}'
        if not macos_store:
            return False, f'Boot0080 ({default}) is short-form and the running macOS store is unknown'
        store_number, store_guid, group = macos_store
        expected = f'\\{group.upper()}\\System\\Library\\CoreServices\\boot.efi'
        if (number, guid) != (store_number, store_guid.upper()):
            return False, (f'Boot0080 ({default}) is not the running macOS partition '
                           f'HD({store_number},GPT,{store_guid.upper()}); {BOOT0080_FIX}')
        if path.upper() != expected.upper():
            return False, f'Boot0080 ({default}) does not load {expected}; {BOOT0080_FIX}'
        return True, f'Boot0080 {default} is short-form on the running macOS partition'
    default = f'{description} {"/".join(nodes)}'
    if boot_path_line:
        path = boot_path_line.rstrip('\n').split('\t', 1)[-1].replace('%00', '')
        if '/HD(' not in path:
            return False, f'boot-path names no partition: {path}'
        booted = path.split('/HD(', 1)[0]
        if '/'.join(nodes).upper() == booted.upper():
            return True, f'Boot0080 {default} is on the booted disk {booted}'
        if '/'.join(nodes).upper().startswith(INTERNAL_NVME.upper()) and macos_store and target:
            number, guid, file = target
            store_number, store_guid, group = macos_store
            expected = f'\\{group.upper()}\\System\\Library\\CoreServices\\boot.efi'
            if (number, guid) == (store_number, store_guid.upper()) and file.upper() == expected.upper():
                return True, (f'Boot0080 {default} HD({number},GPT,{guid}) is the running macOS on the internal '
                              f'disk (OpenCore booted from {booted})')
        return False, f'Boot0080 ({default}) is not on the disk OpenCore booted from ({booted}); {BOOT0080_FIX}'
    if pattern not in '/'.join(nodes):
        return False, f'Boot0080 ({default}) does not name {pattern}; {BOOT0080_FIX}'
    return True, f'Boot0080 {default} names {pattern} (boot-path absent)'


def read_boot_lines():
    lines = {}
    for name in (BOOT0080_VAR, BOOT_PATH_VAR):
        result = ssh_run(f'nvram {name}')
        lines[name] = result.stdout.decode(errors='replace') if result.returncode == 0 else None
    return lines


def macos_store():
    """(partition number, partition GUID, APFS volume group UUID) of `/`'s physical store, or None."""
    try:
        root = plistlib.loads(ssh_run('diskutil info -plist /', timeout=60).stdout)
        store = root['APFSPhysicalStores'][0]['APFSPhysicalStore']
        part = plistlib.loads(ssh_run(f'diskutil info -plist {shlex.quote(store)}', timeout=60).stdout)
        number = int(re.fullmatch(r'disk\d+s(\d+)', store).group(1))
        return number, part['DiskUUID'], root['APFSVolumeGroupID']
    except (plistlib.InvalidFileException, KeyError, IndexError, AttributeError, TypeError, ValueError,
            subprocess.TimeoutExpired):
        return None


def read_boot_check():
    lines = read_boot_lines()
    store = None
    if lines[BOOT0080_VAR]:
        try:
            blob = nvram_bytes(lines[BOOT0080_VAR])
            if short_form_target(blob) or '/'.join(hardware_nodes(blob)[1]).upper().startswith(INTERNAL_NVME.upper()):
                store = macos_store()
        except (IndexError, struct.error, UnicodeDecodeError, ValueError):
            pass
    return boot_check(lines[BOOT0080_VAR], lines[BOOT_PATH_VAR], macos_store=store)


# One reading of the Surface's uptime and console session, as the run scripts' locked() did:
# the console owner (root or loginwindow: nobody logged in yet) and whether the root IORegistry
# entry carries CGSSessionScreenIsLocked.
CONSOLE_READING = ('date +%s; sysctl -n kern.boottime; stat -f %Su /dev/console; '
                   'ioreg -n Root -d1 | grep -c CGSSessionScreenIsLocked')


def console_reading(*, mach=False):
    """(uptime seconds or None, 'locked' | 'unlocked' | 'unknown')."""
    command = CONSOLE_READING
    if mach:
        command = command.replace('date +%s', "/usr/bin/perl -MTime::HiRes -e "
                                  "'print int(Time::HiRes::clock_gettime(Time::HiRes::CLOCK_UPTIME_RAW())), qq(\\n)'",
                                  1)
    try:
        result = ssh_run(command, timeout=30)
    except subprocess.TimeoutExpired:
        return None, 'unknown'
    lines = result.stdout.decode(errors='replace').split('\n')
    boot = re.search(r'sec = (\d+)', lines[1]) if len(lines) > 1 else None
    if len(lines) < 4 or not lines[0].strip().isdigit() or not boot:
        return None, 'unknown'
    up = int(lines[0]) if mach else int(lines[0]) - int(boot.group(1))
    user, count = lines[2].strip(), lines[3].strip()
    if not user or user in ('root', 'loginwindow') or not count.isdigit():
        return up, 'unknown'
    return up, 'locked' if int(count) > 0 else 'unlocked'


IDLE_PACKAGE_READING = ('/usr/sbin/sysctl -n kern.bootsessionuuid kern.bigsurf_power.status && '
                        '/usr/bin/pmset -g batt && /usr/sbin/ioreg -n Root -l -d1 -w0')
BALANCED_IDLE_SECONDS = 120


def balanced_idle_reading(out, endpoint):
    started = time.monotonic()
    result = ssh_run(IDLE_PACKAGE_READING, timeout=30)
    ended = time.monotonic()
    (out / (endpoint + '.txt')).write_bytes(result.stdout)
    (out / (endpoint + '.stderr')).write_bytes(result.stderr)
    if result.returncode:
        raise ValueError(f'{endpoint}: telemetry command exited {result.returncode}')
    boot, status, raw = result.stdout.decode(errors='replace').split('\n', 2)
    uuid.UUID(boot)
    policy = dict(re.findall(r'(\w+)=(\S+)', status))
    if not raw.startswith("Now drawing from 'AC Power'\n"):
        raise ValueError(f'{endpoint}: AC power is required')
    required = {'state': 'dynamic', 'mode': 'balanced', 'requested': 'balanced', 'boost': '1',
                'capped': '0', 'statics': '0'}
    if any(policy.get(key) != value for key, value in required.items()):
        raise ValueError(f'{endpoint}: dynamic uncapped balanced mode with frame boost is required')
    rows = re.findall(r'"BigSurfPowerPackage"\s*=\s*"([^"]+)"', raw)
    if len(rows) != 1:
        raise ValueError(f'{endpoint}: expected one BigSurfPowerPackage property; check -bsp-telemetry')
    package = dict(re.findall(r'(\w+)=(\S+)', rows[0]))
    unit, energy = int(package['rapl_unit_raw'], 16), int(package['energy_raw'])
    if (package['valid'] != '1' or package['power_valid'] != '1' or not 0 <= energy < 1 << 32):
        raise ValueError(f'{endpoint}: invalid package temperature or RAPL energy')
    requested_epp = {cpu: (int(value.split('/')[0], 16) >> 24) & 0xff
                     for cpu, value in policy.items() if re.fullmatch(r'cpu\d+', cpu)}
    # The read is bracketed by the host's monotonic clock even when the Surface clock steps.
    return {'boot_uuid': boot, 'monotonic_s': (started + ended) / 2, 'ssh_span_s': ended - started,
            'energy_raw': energy, 'rapl_unit_raw': unit, 'celsius': int(package['celsius']),
            'prochot': int(package['prochot']), 'marks': int(policy['marks']),
            'open': int(policy['open']), 'trips': int(policy['trips']), 'requested_epp': requested_epp}


def balanced_idle(holder, out):
    """Read one power window in the current boot; caller establishes the quiet scene."""
    require_lease(holder)
    out = pathlib.Path(out)
    out.mkdir(parents=True)
    report = {'requested_seconds': BALANCED_IDLE_SECONDS}
    try:
        deadline = time.monotonic() + BALANCED_IDLE_SECONDS
        start = report['start'] = balanced_idle_reading(out, 'start')
        time.sleep(max(0, deadline - time.monotonic()))
        require_lease(holder)
        end = report['end'] = balanced_idle_reading(out, 'end')
        if start['boot_uuid'] != end['boot_uuid'] or start['rapl_unit_raw'] != end['rapl_unit_raw']:
            raise ValueError('boot UUID or RAPL unit changed')
        seconds = end['monotonic_s'] - start['monotonic_s']
        ticks = (end['energy_raw'] - start['energy_raw']) & 0xffffffff
        if not ticks:
            raise ValueError('RAPL energy did not advance')
        joules = ticks / (1 << ((start['rapl_unit_raw'] >> 8) & 0x1f))
        watts = joules / seconds
        thermal_trip = bool(start['prochot'] or end['prochot'] or start['trips'] != end['trips'] or
                            max(start['celsius'], end['celsius']) >= 85)
        idle_epp = all(len(r['requested_epp']) == 8 and set(r['requested_epp'].values()) == {128}
                       for r in (start, end))
        verdict = 'pass' if watts <= 7.9 and end['celsius'] <= 49 and not thermal_trip else 'fail'
        report.update(seconds=seconds, joules=joules, average_watts=watts, end_celsius=end['celsius'],
                      idle_epp=idle_epp, thermal_trip=thermal_trip,
                      boost_marks=end['marks'] - start['marks'], verdict=verdict)
    except (KeyError, ValueError, subprocess.TimeoutExpired) as error:
        report.update(verdict='unavailable', error=str(error))
    formatted = json.dumps(report, indent=2)
    (out / 'report.json').write_text(formatted + '\n')
    print(formatted)
    return 0 if report['verdict'] == 'pass' else 1


def windowserver_pid():
    out = ssh_run('pgrep -x WindowServer', timeout=30).stdout.decode(errors='replace').split()
    return int(out[0]) if out and out[0].isdigit() else None


DIAG_DIRS = '/Library/Logs/DiagnosticReports /Library/Logs/DiagnosticReports/Retired'


def diag_reports():
    return set(ssh_run(f'ls {DIAG_DIRS} 2>/dev/null', timeout=60).stdout.decode(errors='replace').split())


def run_quit_user_apps(keep, out):
    """#118 empty-desktop scene: surface-gui.py quit-user-apps (each keep as --keep); its JSON reply goes to
    OUT/quit-user-apps.json and its Scene line to OUT/quit-user-apps.txt. Returns its exit code."""
    command = [sys.executable, '-I', str(ROOT / 'tools' / 'surface-gui.py'), 'quit-user-apps']
    for k in keep:
        command += ['--keep', k]
    r = subprocess.run(command, capture_output=True, timeout=900)
    (out / 'quit-user-apps.json').write_bytes(r.stdout)
    (out / 'quit-user-apps.txt').write_bytes(r.stderr)
    return r.returncode


def run_workload(command, out, up_start):
    env = {**os.environ, 'MEASURED_OUT': str(out), 'MEASURED_UP_START': str(up_start)}
    with (out / 'workload.log').open('wb') as log:
        return subprocess.run(command, shell=True, env=env, stdout=log, stderr=subprocess.STDOUT).returncode


MEASURED_RC = {'ok': 0, 'setup-failed': 1, 'boot-args-mismatch': 1, 'boot0080-wrong': 1, 'no-lease': 1,
               'workload-failed': 2, 'ssh-timeout': 3, 'console-timeout': 3, 'locked-at-login': 4,
               'locked-after-unlock': 5, 'apps-not-quit': 6}

# #705 boot-through-login stall evidence. XNU 25G241 reads `trace=<events>` and `trace_typefilter=<desc>` as
# tunables and starts kdebug at boot with KDOPT_ATBOOT, no wrap, keeping the earliest events
# (refs/xnu/bsd/kern/kdebug_common.c: kdebug_startup; bsd/kern/kdebug.c: kdbg_bootstrap). `ktrace dump -E` after
# login reads that session, so the boot and login are in the file without a second boot.
# S0x0140 MACH runnable/sched, C0x07 DBG_TRACE thread names, S0x0523 IOHID, S0x0522 keyboard,
# S0x0501 IOWorkLoop, S0x0502 IOInterruptEventSource (DBG_IOKIT = 5, bsd/sys/kdebug.h).
# #705 R20: two windows. Every MACH_* scheduler code lives in one subclass, DBG_MACH_SCHED 0x40
# (refs/xnu/bsd/sys/kdebug.h:164; sched_prim.c's MACHDBG_CODE(DBG_MACH_SCHED, code)), so the typefilter cannot keep
# MACH_BLOCK and MACH_WAIT while dropping MACH_THREAD_SELECT or MACH_IDLE: the scheduler set is all-or-nothing.
# Window 1 therefore arms at boot with the coarse witnesses only — process lifecycle and thread names, which locate
# the stall — and is sized generously because those classes are low-rate; R20's first boot reports its real event
# count, and until then the cap is unmeasured. Window 2 arms at login with the scheduler class for a bounded
# interval: at the 126470 events/s measured from R19's trace, 60 s is 7.6M events (~486 MB).
STALL_TRACE_FILTER = 'C0x07,S0x0501,S0x0502,S0x0402'   # window 1: thread names, IOWorkLoop/interrupt, BSD proc
STALL_TRACE_EVENTS = 4000000                                          # window 1: generous; 240 s at the measured coarse rate
STALL_FIRST_LAUNCH_FILTER = 'C0x07,S0x0402,S0x0140'
STALL_FIRST_LAUNCH_EVENTS = 16000000
STALL_FIRST_LAUNCH_END = 240
OWNER_LAUNCH_WINDOW = 900            # #705: seconds after login the owner has to open the three apps
STALL_WINDOW2_FILTER = 'S0x0140'                                     # window 2: the scheduler class only
STALL_WINDOW2_EVENTS_PER_S = 126470                                   # measured, R19 boot trace (492646 events / 3.896 s)
STALL_WINDOW2_SECONDS = 60
STALL_WINDOW2_EVENTS = STALL_WINDOW2_EVENTS_PER_S * STALL_WINDOW2_SECONDS
STALL_TRACE_MIN, STALL_TRACE_MAX = 50000, 20000000
_STALL_TOKEN = re.compile(r'^(?:C0x[0-9a-fA-F]{2}|S0x[0-9a-fA-F]{4})$')


def stall_boot_args(boot_args, events=STALL_TRACE_EVENTS, filter_desc=STALL_TRACE_FILTER):
    """The measured boot's boot-args plus the at-boot kdebug trace -> (value, error). Refuses to write over a
    trace token the caller already set, an event count outside the supported range, or a filter entry that is not
    C0xHH (class) or S0xHHHH (subclass), so a bad run is rejected before the Surface is touched."""
    if not isinstance(events, int) or isinstance(events, bool) or not (STALL_TRACE_MIN <= events <= STALL_TRACE_MAX):
        return boot_args, f'trace events must be {STALL_TRACE_MIN}..{STALL_TRACE_MAX}'
    tokens = boot_args.split()
    for token in tokens:
        if token.startswith(('trace=', 'trace_typefilter=')):
            return boot_args, f'boot-args already set {token.split("=", 1)[0]}=; remove it for --stall-boot'
    bad = [e for e in filter_desc.split(',') if not _STALL_TOKEN.match(e)]
    if bad:
        return boot_args, 'filter entries must be C0xHH or S0xHHHH: ' + ', '.join(bad)
    return ' '.join(tokens + [f'trace={events}', f'trace_typefilter={filter_desc}']), None


STALL_REMOTE = '/Users/Shared/bigsurf-stall-boot'
# A ktrace raw file's first word (the R17 trace.ktrace starts 00 03 aa 55).
KTRACE_MAGIC = b'\x00\x03\xaa\x55'


def stall_collect_script(filter_desc, timeout=60, remote=STALL_REMOTE):
    """Dump the existing boot trace, then reset and free its buffer."""
    return stall_collect_body(timeout, remote) + 'exit $rc\n'


def stall_collect_body(timeout, remote):
    return ('set -u\n'
            f'D={shlex.quote(remote)}\n'
            'rm -rf "$D"; mkdir -p "$D"\n'
            'rc=0\n'
            # -E consumes the boot's existing trace_typefilter configuration; -f is illegal in this mode.
            f'ktrace dump -E -T {int(timeout)} "$D/early.ktrace" || rc=$?\n'
            'ls -l "$D/early.ktrace" > "$D/early.ktrace.ls" 2>&1 || true\n'
            'ktrace reset || true\n'
            'ktrace info > "$D/ktrace-info.txt" 2>&1 || echo "ktrace info failed" > "$D/ktrace-info.txt"\n'
            # reset keeps the buffer allocated. Read back the removal status and the resulting state.
            'ktrace remove\n'
            'printf "remove_rc=%s\\n" "$?" > "$D/ktrace-remove.txt"\n'
            'ktrace info > "$D/ktrace-info-after-remove.txt" 2>&1 || echo "ktrace info failed" > "$D/ktrace-info-after-remove.txt"\n')


def first_launch_collect_script(timeout, remote, boot_uuid):
    guard = ('boot=$(/usr/sbin/sysctl -n kern.bootsessionuuid) || exit 4\n'
             f'[ "$boot" = {shlex.quote(boot_uuid)} ] || exit 4\n')
    endpoints = (
        'printf "%s\\n" "$boot" > "$D/launch-capture-boot.txt"\n'
        '/usr/sbin/sysctl -b debug.bigsurfxe_display_flips > "$D/launch-flips.bin" '
        '2> "$D/launch-flips.stderr" || rm -f "$D/launch-flips.bin"\n'
        '/usr/sbin/sysctl -b debug.bigsurfxe_display_flip_heads > "$D/launch-flip-heads.bin" '
        '2> "$D/launch-flip-heads.stderr" || rm -f "$D/launch-flip-heads.bin"\n'
        '/usr/bin/log show --last boot --style compact --info --debug '
        '--predicate \'eventMessage CONTAINS "BigSurfPipe"\' > "$D/launch-pipe.log" '
        '2> "$D/launch-pipe.stderr"\n'
        'printf "log_rc=%s\\n" "$?" > "$D/launch-pipe.status"\n'
        '/usr/sbin/sysctl -n kern.bootsessionuuid >> "$D/launch-capture-boot.txt"\n'
    )
    return guard + stall_collect_body(timeout, remote) + endpoints + 'exit $rc\n'


def stall_window2_script(remote=STALL_REMOTE, window=STALL_WINDOW2_SECONDS):
    """The root script that arms window 2 (the scheduler class) once window 1 has been read back.

    It refuses (rc 3 and refused.txt, before any ktrace command) when window 1 produced no early.ktrace: the boot
    session is the only record of the stall, and arming over a failed window 1 would spend the run's scheduler
    window on nothing. The commands are this macOS's ktrace — `init -n` sizes the in-memory buffer in events,
    `setopt -f` sets the shared typefilter, `enable`/`disable` bracket the window, and `dump -E` writes the
    existing session to a raw file. (`start`, `stop` and `init -B` were removed with the older CLI: ktrace on
    Darwin 27 answers "unknown command `start`" and "init: illegal option -- B".)"""
    events = int(STALL_WINDOW2_EVENTS)
    return ('set -u\n'
            f'D={shlex.quote(remote)}\n'
            'if [ ! -s "$D/early.ktrace" ]; then\n'
            '  echo "window 1 wrote no $D/early.ktrace; window 2 not armed" > "$D/refused.txt"\n'
            '  exit 3\n'
            'fi\n'
            'ktrace reset || true\n'
            f'ktrace init -n {events}\n'
            f'ktrace setopt -f {STALL_WINDOW2_FILTER}\n'
            'ktrace enable\n'
            f'sleep {int(window) + 2}\n'
            'ktrace disable || true\n'
            'ktrace dump -E "$D/window2.ktrace" || true\n'
            'ls -l "$D/window2.ktrace" > "$D/window2.ktrace.ls" 2>&1 || true\n'
            'ktrace reset || true\n'
            'ktrace info > "$D/window2-info.txt" 2>&1 || echo "ktrace info failed" > "$D/window2-info.txt"\n'
            'ktrace remove\n'
            'printf "remove_rc=%s\\n" "$?" > "$D/window2-remove.txt"\n'
            'ktrace info > "$D/window2-info-after-remove.txt" 2>&1 || echo "ktrace info failed" > "$D/window2-info-after-remove.txt"\n')


TDR_SPOOL_DIR = '/Library/Logs/BigSurf/xe-tdr'
# #730: one read-only pass. Nothing here starts, waits for or provokes a timeout: it answers whether the next
# timeout of a real client can be captured and read, and what the last one left. The capture sysctl exists only
# while BigSurfXe is loaded (debug.bigsurfxe_tdr_capture: the text once complete, "" otherwise); the spool is
# bigsurf-heartbeat's directory; the breadcrumb count is how many processes have named their buffer to BigSurfXe.
TDR_READINESS_SCRIPT = (
    'printf "capture=%s\\n" "$(sysctl -n debug.bigsurfxe_tdr_capture 2>/dev/null | head -c 4000 | '
    'tr "\\n" " ")" \n'
    'printf "first=%s\\n" "$(sysctl -n debug.bigsurfxe_first_tdr 2>/dev/null)"\n'
    f'printf "spool=%s\\n" "$(ls -1 {TDR_SPOOL_DIR} 2>/dev/null | wc -l | tr -d " ")"\n'
    f'printf "newest=%s\\n" "$(ls -1t {TDR_SPOOL_DIR} 2>/dev/null | head -1)"\n'
    'printf "crumbs=%s\\n" "$(grep -ac "job-timeout breadcrumb" /tmp/nvmtl.log 2>/dev/null || echo 0)"\n')


def tdr_readiness():
    """#730's passive readiness: what a job-timeout capture can read now, without provoking a timeout.

    The capture needs BigSurfXe loaded (its debug sysctl), the spool directory for the file the capture becomes, and
    an owner that named its breadcrumb (the plugin's registration line in nvmtl.log). A non-empty capture means a
    timeout is held in the kernel and not yet spooled. Returns the readings and a verdict with its reason."""
    text = ssh(TDR_READINESS_SCRIPT, check=False).decode(errors='replace')
    got = {}
    for line in text.splitlines():
        if '=' in line:
            key, _, value = line.partition('=')
            got[key.strip()] = value.strip()
    capture = got.get('capture')
    pending = bool(capture) if capture is not None else False
    crumbs = int(got.get('crumbs') or 0) if (got.get('crumbs') or '').isdigit() else 0
    report = {'bigsurfxe': capture is not None, 'pending': pending, 'first_tdr': got.get('first'),
              'spool_files': int(got['spool']) if (got.get('spool') or '').isdigit() else None,
              'newest': got.get('newest') or None, 'breadcrumb_registrations': crumbs}
    if capture is None:
        report['verdict'], report['why'] = 'not-ready', 'BigSurfXe is not loaded (no debug.bigsurfxe_tdr_capture)'
    elif pending:
        report['verdict'], report['why'] = 'capture-waiting', \
            'a complete capture is held in the kernel; bigsurf-heartbeat spools it on its next round'
    elif not crumbs:
        report['verdict'], report['why'] = 'no-owner', \
            'no process has named a breadcrumb to BigSurfXe; a capture would print owner-crumb none'
    else:
        report['verdict'], report['why'] = 'ready', 'the next client timeout is captured with its owner'
    return report


def ktrace_file_ok(path):
    """A non-empty ktrace raw file: at least one header word plus a sample, and the 0x55AA0300 magic."""
    path = pathlib.Path(path)
    try:
        with path.open('rb') as f:
            return path.stat().st_size > 64 and f.read(4) == KTRACE_MAGIC
    except OSError:
        return False


STALL_TEARDOWN_RE = re.compile(r'(disabled|not trac|no trac|tracing (is )?off|not enabled)', re.I)


def fetch_stall_remote(early):
    """Copy STALL_REMOTE and the stall recorder's /var/log directory into EARLY; returns the copied file names."""
    files = []
    tar = ssh(f'tar czf - -C {shlex.quote(os.path.dirname(STALL_REMOTE))} '
              f'{shlex.quote(os.path.basename(STALL_REMOTE))}', check=False, timeout=600)
    if tar:
        with tarfile.open(fileobj=io.BytesIO(tar), mode='r:gz') as archive:
            for member in archive.getmembers():
                parts = pathlib.PurePosixPath(member.name).parts[1:]
                if not parts or member.name.startswith('/') or '..' in parts:
                    continue
                member.name = '/'.join(parts)
                archive.extract(member, early)
        files = sorted(p.name for p in early.iterdir() if p.is_file())
    stall = ssh('tar czf - -C /var/log bigsurf-stall', check=False, timeout=300)
    if stall:
        (early / 'bigsurf-stall.tgz').write_bytes(stall)
        files.append('bigsurf-stall.tgz')
    else:
        (early / 'bigsurf-stall.missing').write_bytes(b'no /var/log/bigsurf-stall on the Surface\n')
    (early / 'system.txt').write_bytes(ssh('sysctl kern.boottime; nvram boot-args; uptime', check=False))
    return files


def _stall_reading(early, prefix):
    """One window's teardown receipt, from the files its script wrote.

    `info` is the state before the removal (tracing off is what teardown_ok has always meant); `remove_rc` is
    `ktrace remove`'s own exit status, and `buffer_freed` needs both it and the state after the removal, because
    the pre-removal info cannot show that the buffer was freed (ktrace(1): reset keeps it, remove frees it)."""
    def text(name):
        path = early / name
        return path.read_text(errors='replace').strip() if path.exists() else ''
    info, after, remove = text(f'{prefix}-info.txt'), text(f'{prefix}-info-after-remove.txt'), text(f'{prefix}-remove.txt')
    rc = None
    for line in remove.splitlines():
        if line.startswith('remove_rc='):
            try: rc = int(line.split('=', 1)[1])
            except ValueError: rc = None
    return {'teardown_ok': bool(STALL_TEARDOWN_RE.search(info)), 'tracing_off': bool(STALL_TEARDOWN_RE.search(info)),
            'info': info[:300], 'remove_rc': rc,
            'buffer_freed': rc == 0 and bool(STALL_TEARDOWN_RE.search(after)),
            'files': {'info': f'{prefix}-info.txt', 'remove': f'{prefix}-remove.txt',
                      'after_remove': f'{prefix}-info-after-remove.txt'}}


def stall_collect(out, filter_desc, timeout=60, window2='after-window1', window2_seconds=STALL_WINDOW2_SECONDS,
                  launch_boot=None):
    """Collect the early trace and the stall recorder output into OUT/early. The root pass writes the raw trace and
    its readbacks to STALL_REMOTE; the whole directory and /var/log/bigsurf-stall are then copied back.

    WINDOW2: 'after-window1' (default) arms the scheduler class as soon as window 1 is read; 'deferred' returns
    with window 1 only, so the operator can run `surface.py stall-window2` later (a scene check that window 2 does
    not fit before); 'off' never arms it. Returns the checks per window that actually ran: the trace's magic/size
    and whether `ktrace info` after the reset shows tracing off. The top-level trace_ok/teardown_ok/info keys stay
    window 1's, so a summary written before window 2 existed reads the same."""
    if window2 not in ('after-window1', 'deferred', 'off'):
        raise SystemExit(f'--stall-window2 must be after-window1, deferred or off, not {window2!r}')
    early = pathlib.Path(out) / 'early'
    early.mkdir(parents=True, exist_ok=True)
    script = (first_launch_collect_script(timeout, STALL_REMOTE, launch_boot) if launch_boot else
              stall_collect_script(filter_desc, timeout, STALL_REMOTE))
    run = root_sh(script.encode(), timeout=timeout + 180,
                 capture=True)
    (early / 'collect.log').write_bytes(run.stdout + run.stderr)
    window2_run = None
    if window2 == 'after-window1':
        # #705 window 2: once window 1's boot session is dumped and ended, the scheduler class is armed for a bounded
        # interval and read into window2.ktrace. It refuses before touching ktrace when window 1 wrote no trace.
        window2_run = root_sh(stall_window2_script(STALL_REMOTE, window2_seconds).encode(),
                              timeout=window2_seconds + 180, capture=True)
        (early / 'window2.log').write_bytes(window2_run.stdout + window2_run.stderr)
    files = fetch_stall_remote(early)
    windows = {'window1': {'dump_rc': run.returncode, 'trace_ok': ktrace_file_ok(early / 'early.ktrace'),
                           'trace_bytes': (early / 'early.ktrace').stat().st_size
                           if (early / 'early.ktrace').exists() else 0,
                           **_stall_reading(early, 'ktrace')}}
    if window2_run is not None:
        windows['window2'] = {'rc': window2_run.returncode, 'trace_ok': ktrace_file_ok(early / 'window2.ktrace'),
                              'trace_bytes': (early / 'window2.ktrace').stat().st_size
                              if (early / 'window2.ktrace').exists() else 0,
                              **_stall_reading(early, 'window2')}
    report = {'files': files, 'trace_ok': windows['window1']['trace_ok'],
              'trace_bytes': windows['window1']['trace_bytes'], 'teardown_ok': windows['window1']['teardown_ok'],
              'info': windows['window1']['info'], 'collect_rc': run.returncode, 'window2_mode': window2,
              'windows': windows}
    if window2_run is not None:
        report.update({'window2_rc': window2_run.returncode, 'window2_ok': windows['window2']['trace_ok'],
                       'window2_teardown_ok': windows['window2']['teardown_ok']})
    return report


def stall_window2_fetch(out, seconds=STALL_WINDOW2_SECONDS):
    """Arm and read window 2 alone, against the STALL_REMOTE directory window 1 left, then fetch it into OUT/early.

    For measured-boot --stall-window2 deferred: the boot's collection is already done and the operator runs this
    after whatever did not fit before it. The script refuses (rc 3, refused.txt) when that directory holds no
    early.ktrace, so this reports `refused` rather than arming over nothing."""
    early = pathlib.Path(out) / 'early'
    early.mkdir(parents=True, exist_ok=True)
    run = root_sh(stall_window2_script(STALL_REMOTE, seconds).encode(), timeout=seconds + 180, capture=True)
    (early / 'window2.log').write_bytes(run.stdout + run.stderr)
    files = fetch_stall_remote(early)
    reading = _stall_reading(early, 'window2')
    return {'files': files, 'window2_rc': run.returncode, 'window2_ok': ktrace_file_ok(early / 'window2.ktrace'),
            **reading, 'refused': (early / 'refused.txt').exists()}


def await_launch_window2(writer, out, launch_window, seconds, holder, poll=1.0):
    """#705: the owner opens the apps whenever they get to it. Once window 1 is collected, wait for the launch
    writer's first-owner-launch marker (or its exit, or the end of its window) and arm window 2 for SECONDS over the
    launches in progress. Returns the stall_window2_fetch result, or None when no launch was seen while the writer ran."""
    marker = pathlib.Path(out) / 'first-owner-launch.json'
    give_up = time.monotonic() + launch_window + 60
    while writer.poll() is None and not marker.exists() and time.monotonic() < give_up:
        time.sleep(poll)
    if writer.poll() is not None or not marker.exists():
        return None
    require_lease(holder)
    print(f'MEASURED first owner launch seen; arming trace window 2 for {seconds} s', flush=True)
    return stall_window2_fetch(out, seconds)


def _workload_run_words(words):
    """The words after workload-run.py in the shell command WORDS, up to its first redirection or operator; None
    when the command does not call it."""
    for i, word in enumerate(words):
        if os.path.basename(word) == 'workload-run.py':
            break
    else:
        return None
    argv = []
    for word in words[i + 1:]:
        if re.match(r'\d*[<>]', word) or word in ('|', '||', '&&', '&', ';'):
            break
        argv.append(word)
    return argv


def workload_run_argv(command):
    """The tools/workload-run.py arguments of the --workload-cmd COMMAND: its own, or those of the one call in a
    script it names (`sh private/.../run-workload.sh`, as the runs write it). None when it makes no such call, or
    more than one."""
    try:
        words = shlex.split(command)
    except ValueError:
        return None
    direct = _workload_run_words(words)
    if direct is not None:
        return direct
    calls = []
    for word in words:
        script = pathlib.Path(word)
        try:
            if not script.is_file() or script.stat().st_size > 1 << 20:
                continue
            text = script.read_text(errors='replace')
        except OSError:
            continue
        for line in text.replace('\\\n', ' ').splitlines():
            if 'workload-run.py' not in line:
                continue
            try:
                found = _workload_run_words(shlex.split(line, comments=True))
            except ValueError:
                return None
            if found is not None:
                calls.append(found)
    return calls[0] if len(calls) == 1 else None


def workload_preflight(command, boot_args, at_uptime, quit_apps=None):
    """Before measured-boot reboots: the reasons the --workload-cmd COMMAND cannot give a result in a boot with
    BOOT_ARGS and the gate AT_UPTIME ([] when none is known). The rules are tools/workload-run.py's own
    (preflight); a command that does not call it is not judged."""
    argv = workload_run_argv(command)
    if argv is None:
        return []
    spec = importlib.util.spec_from_file_location('workload_run', ROOT / 'tools/workload-run.py')
    tool = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tool)
    # A word the shell would expand ("$run") has no value here; workload-run does not judge it.
    argv = [tool.UNEXPANDED if '$' in word or '`' in word else word for word in argv]
    return tool.preflight(argv, boot_args, at_uptime, quit_apps)


def measured_boot(boot_args, tag, out, workload=None, at_uptime=180, hold=0, lock_retries=1,
                  wait_timeout=900, console_timeout=600, quit_apps=None, stall=None, stall_at=None,
                  stall_window2='after-window1', stall_window2_seconds=STALL_WINDOW2_SECONDS,
                  first_launch_holder=None, observe_owner_launches=False, launch_window=None,
                  launch_trace_seconds=STALL_WINDOW2_SECONDS, attended_picker=False):
    """One measured boot: exact boot-args, Boot0080 check, reboot through request_reboot and
    wait (the reboot log gets ssh_ready), the console session, then the workload and the hold.

    A session locked at its first reading is the auto-login lock: reboot again, at most
    lock_retries times. A session seen unlocked first and locked later is a result
    (locked-after-unlock) and is not rebooted. The workload starts at uptime
    max(at_uptime, first unlocked reading + 30). With quit_apps (a keep list, possibly empty) the
    surface-gui quit-user-apps step runs there first and a non-zero exit is the result apps-not-quit
    (no workload); the workload then starts at the uptime read after it. The hold runs from the WindowServer pid read
    at the console reading to uptime console + hold, and compares that pid and the
    DiagnosticReports (WindowServer or .panic) listed before the reboot with those after it.
    Arguments that cannot give a result are refused before the boot-args write and the reboot (setup-failed, rc 2,
    no boot in the summary): a stall collection at or after the workload gate, and what workload_preflight finds
    for a workload that calls tools/workload-run.py (a gate past the boot's present-trace window, boot-args
    without the tokens it requires, --quit-user-apps ahead of --park-textedit).
    attended_picker: the owner chooses macOS at the OpenCore picker, so a Boot0080 that names the old path is logged
    and does not stop the run; every other guard (lease, boot-args readback, boot UUID) is unchanged.
    launch_window (with observe_owner_launches): seconds the launch writer observes from login; once the first owner
    launch is seen after the boot trace was collected, a second trace window (launch_trace_seconds) is armed.
    Returns the summary written to OUT/summary.json; prints `MEASURED TAG rc= result= up_start=`."""
    out = pathlib.Path(out)
    out.mkdir(parents=True, exist_ok=True)
    summary = {'tag': tag, 'boot_args': boot_args, 'at_uptime': at_uptime, 'hold_seconds': hold,
               'workload_cmd': workload, 'boots': [], 'up_start': None}

    def finish(result, note='', rc=None):
        summary.update(result=result, rc=MEASURED_RC[result] if rc is None else rc, note=note)
        (out / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
        print(f"MEASURED {tag} rc={summary['rc']} result={result} up_start={summary['up_start']}", flush=True)
        return summary

    refused = []
    if workload and stall is not None and stall_at and at_uptime <= stall_at:
        refused.append('--stall-collect-at must run before --at-uptime')
    if workload:
        refused += workload_preflight(workload, boot_args, at_uptime, quit_apps)
    if refused:
        return finish('setup-failed', 'refused before any reboot: ' + '; '.join(refused), rc=2)
    if not read_lease():
        return finish('no-lease', 'take the lease before a measured boot')
    read_console = (lambda: console_reading(mach=True)) if first_launch_holder else console_reading
    if first_launch_holder:
        require_lease(first_launch_holder)
    print(write_boot_args(boot_args, run=True, check=False).decode(errors='replace').strip())
    got = ssh_run('nvram boot-args').stdout.decode(errors='replace').rstrip('\n').split('\t', 1)
    got = got[1] if len(got) == 2 else ''
    summary['boot_args_read'] = got
    if got != boot_args:
        return finish('boot-args-mismatch', f'nvram boot-args reads {got!r}')

    for attempt in range(lock_retries + 1):
        boot = {'attempt': attempt}
        summary['boots'].append(boot)
        ok, message = read_boot_check()
        if attended_picker:
            message = f'not enforced (--attended-picker: the owner chooses macOS at the picker); read: {message}'
            print(f'ATTENDED PICKER: Boot0080 check skipped, choose macOS at the OpenCore picker after the reboot; {message}',
                  flush=True)
            ok = True
        boot['boot0080'] = message
        if not ok:
            return finish('boot0080-wrong', message)
        if hold:
            boot['diag_before'] = sorted(diag_reports())
        request_reboot()
        try:
            wait(wait_timeout)
        except SystemExit as error:
            return finish('ssh-timeout', str(error))
        probe = boot_probe()
        boot['boot_uuid'] = probe[0] if probe else None
        deadline = time.monotonic() + console_timeout
        while True:
            up, state = read_console()
            if state != 'unknown' or (first_launch_holder and up is not None and up >= stall_at):
                break
            if time.monotonic() >= deadline:
                return finish('console-timeout', f'no console session within {console_timeout} s')
            time.sleep(10)
        boot.update(console_first=state, console_up=up)
        if state == 'unlocked' or first_launch_holder:
            break
        if attempt == lock_retries:
            return finish('locked-at-login', f'locked at the first console reading on {attempt + 1} boots')
        print(f'boot {attempt}: locked at the first console reading (up {up}); rebooting', flush=True)

    if state == 'unlocked' and cookie_lock_pending():
        boot['cookie_lock'] = True
        return finish('locked-at-login', 'locked: cookie lock pending (autoLoginUserScreenLocked is set)')

    console_up = up
    ws_first = windowserver_pid() if hold else None
    awake = display_awake_start() if (workload or hold) else None
    if awake is not None:
        atexit.register(display_awake_stop, awake)
    result, note = 'ok', ''
    writer = None
    if first_launch_holder and boot['boot_uuid'] and state == 'unlocked':
        writer_args = [sys.executable, '-I', str(ROOT / 'tools/surface-launch-writer.py'),
                       '--boot-uuid', boot['boot_uuid'], '--lease-holder', first_launch_holder,
                       '--out', str(out),
                       '--observe-owner-launches' if observe_owner_launches else '--require-cold']
        if observe_owner_launches and launch_window:
            writer_args += ['--launch-window', str(launch_window)]
        with (out / 'launch-writer.log').open('x') as log:
            writer = subprocess.Popen(writer_args, stdout=log, stderr=subprocess.STDOUT)
    if stall is not None and stall_at:
        collect_deadline = time.monotonic() + stall_at + 30 if first_launch_holder else None
        while True:
            up, state = read_console()
            if state == 'locked' and not first_launch_holder:
                boot['locked_at_up'] = up
                result, note = 'locked-after-unlock', f'unlocked at up {console_up}, locked at up {up}'
                break
            if up is not None and up >= stall_at:
                break
            if collect_deadline is not None and time.monotonic() >= collect_deadline:
                result, note = 'setup-failed', 'no boot-uptime readout before the first-launch collection deadline'
                break
            time.sleep(max(1, min(10, stall_at - up)) if up is not None else 10)
        if result == 'ok':
            # #705: the boot trace is read and ended here, before any workload ktrace starts. The workload runs only
            # when the readback shows tracing off; a lost dump with tracing off still lets it run (nothing overlaps).
            collect_options = {}
            if first_launch_holder:
                require_lease(first_launch_holder)
                if not boot['boot_uuid']:
                    return finish('setup-failed', 'missing new boot UUID')
                collect_options['launch_boot'] = boot['boot_uuid']
            collected = stall_collect(out, stall[0], stall[1], stall_window2, stall_window2_seconds, **collect_options)
            summary['stall_boot'] = dict(collected, filter=stall[0], at_uptime=up)
            print(f"MEASURED STALL up={up} rc={collected['collect_rc']} trace_ok={collected['trace_ok']} "
                  f"bytes={collected['trace_bytes']} teardown_ok={collected['teardown_ok']}", flush=True)
            if not collected['teardown_ok']:
                result, note = 'setup-failed', 'stall-boot: ktrace info after the reset does not show tracing off; ' \
                                               'workload not started'
    window2 = None
    if first_launch_holder:
        if writer and launch_window and result == 'ok':
            window2 = await_launch_window2(writer, out, launch_window, launch_trace_seconds, first_launch_holder)
            summary['launch_window2'] = window2
        if writer:
            try:
                rc = writer.wait(timeout=(launch_window or 0) + 130)
            except subprocess.TimeoutExpired:
                writer.kill()
                writer.wait()
                rc = 124
            summary['launch_writer_rc'] = rc
        else:
            summary['launch_writer_rc'] = None
        if result == 'ok' and (summary['launch_writer_rc'] != 0 or not collected['trace_ok']
                               or not collected['windows']['window1']['buffer_freed']):
            result, note = 'setup-failed', 'first-launch sequence, trace dump or trace buffer receipt incomplete'
        if result == 'ok' and window2 and not window2.get('window2_ok'):
            result, note = 'setup-failed', 'launch window 2 trace was armed and not read back'
    if workload:
        start = max(at_uptime, console_up + 30)
        summary['up_planned'] = start
        while True:
            up, state = console_reading()
            if state == 'locked':
                boot['locked_at_up'] = up
                result, note = 'locked-after-unlock', f'unlocked at up {console_up}, locked at up {up}'
                break
            if up is not None and up >= start:
                break
            time.sleep(max(1, min(10, start - up)) if up is not None else 10)
        if result == 'ok' and quit_apps is not None:
            summary['up_quit'] = up
            qrc = run_quit_user_apps(quit_apps, out)
            summary['quit_user_apps_rc'] = qrc
            if qrc:
                result, note = 'apps-not-quit', f'quit-user-apps exited {qrc} (see quit-user-apps.json); workload not started'
            else:
                up, state = console_reading()
                if state == 'locked':
                    result, note = 'locked-after-unlock', f'unlocked at up {console_up}, locked at up {up} after quit-user-apps'
        if result == 'ok':
            summary['up_start'] = up
            rc = run_workload(workload, out, up)
            summary['workload_rc'] = rc
            summary['up_end'], summary['console_after'] = console_reading()
            if rc:
                result, note = 'workload-failed', f'workload exited {rc}'
    if hold:
        end = console_up + hold
        while True:
            up, _ = console_reading()
            if up is not None and up >= end:
                break
            time.sleep(max(1, min(30, end - up)) if up is not None else 10)
        ws_last = windowserver_pid()
        new = sorted(diag_reports() - set(boot['diag_before']))
        summary['hold'] = {'ws_first': ws_first, 'ws_last': ws_last, 'up_end': up,
                           'new_reports': [n for n in new if re.search(r'windowserver|\.panic$', n, re.I)]}
    if stall is not None and not stall_at:
        # #705: without --stall-collect-at the collection runs after the workload/hold; no reboot and no boot-arg
        # write here either.
        summary['stall_boot'] = {'filter': stall[0], **stall_collect(out, stall[0], stall[1], stall_window2,
                                                                    stall_window2_seconds)}
    display_awake_stop(awake)
    return finish(result, note)


AWAKE_CAP_S = 4 * 3600   # backstop only: caffeinate exits by itself if the host side never releases it


COOKIE_LOCK_READ = '/usr/bin/defaults read /Library/Preferences/com.apple.loginwindow autoLoginUserScreenLocked'


def cookie_lock_pending():
    """#949: True while loginwindow holds the autoLoginUserScreenLocked cookie (set by an idle screen-saver lock or
    a sleep). The session then reads unlocked at first, and loginwindow locks it about 98 s after boot
    (kLWLockFromCookieFile). Read only; the setting is never written here."""
    result = ssh_run(COOKIE_LOCK_READ, timeout=30)
    return result.returncode == 0 and result.stdout.decode(errors='replace').strip() in ('1', 'true')


def display_awake_start(cap=AWAKE_CAP_S):
    """Hold PreventUserIdleDisplaySleep on the Surface (`caffeinate -d`). A run that drives the session over ssh
    makes no HID input, so after the owner's idle time macOS starts the screen saver and, with the password
    required immediately, locks the session (and sets autoLoginUserScreenLocked for the next boot). loginwindow
    does not start the saver while this assertion is held. Returns the remote pid, or None when it did not start.
    The owner's screen saver and Lock Screen settings are not touched."""
    r = ssh_run(f'nohup /usr/bin/caffeinate -d -t {int(cap)} >/dev/null 2>&1 </dev/null & echo $!', timeout=60)
    pid = r.stdout.decode(errors='replace').strip()
    if r.returncode or not pid.isdigit():
        print(f'display awake: caffeinate did not start (rc {r.returncode})', flush=True)
        return None
    return int(pid)


def display_awake_stop(pid):
    """Release the assertion started by display_awake_start: kill that pid only while it is still caffeinate."""
    if pid is None:
        return
    ssh_run(f'[ "$(ps -p {int(pid)} -o comm=)" = /usr/bin/caffeinate ] && kill {int(pid)}; true', timeout=60)


def root_sh(script, timeout=None, capture=False):
    """Run the sh script bytes SCRIPT on the Surface as root. The password goes on ssh's stdin
    ahead of the script and reaches sudo -S through a pipe, never an argument."""
    data = (access()['sudo_password'] + '\n').encode() + script
    remote = ('IFS= read -r P; S=$(mktemp /tmp/rsXXXX); cat > "$S"; '
              'printf "%s\\n" "$P" | sudo -S -p "" sh "$S"; rc=$?; rm -f "$S"; exit $rc')
    return transport().run(remote, data, timeout, capture=capture)


AUDIO_COMMAND = pathlib.Path(__file__).with_name('surface-audio-command.py')
AUDIO_KEYS = 'BigSurfAudio(Tone|Ceiling)'


def audio_command(key, value):
    """One command to the BigSurfAudio kext as root (tools/surface-audio-command.py KEY VALUE over stdin), sent once,
    then the kext's BigSurfAudioTone and BigSurfAudioCeiling report keys as ioreg prints them. Returns the helper's
    rc."""
    script = (f"/usr/bin/python3 -I - {shlex.quote(key)} {shlex.quote(str(value))} <<'BIGSURF_AUDIO_COMMAND'\n".encode()
              + AUDIO_COMMAND.read_bytes() + b"\nBIGSURF_AUDIO_COMMAND\nrc=$?\n")
    script += audio_keys_script() + b"exit $rc\n"
    return root_sh(script, timeout=120).returncode


def audio_keys_script():
    return (f"/usr/sbin/ioreg -r -c BigSurfAudioDriver -l -w0 | /usr/bin/grep -E '\"{AUDIO_KEYS}\" = ' "
            "|| echo 'audio: no BigSurfAudioTone or BigSurfAudioCeiling key'\n").encode()


AUDIO_MAX_UNITS = 4         # Level::kMaxRaise: 3 dB a request
AUDIO_MAX_LEVEL = 80        # Level::kZeroDb: unity in the SOF path


def audio_ceiling(action, owner_present=False, units=AUDIO_MAX_UNITS, level=0, from_level=None, target=None):
    """#983 Audio A7a: show, raise or lower the kext's output ceiling. The rules are the kext's; this refuses only
    what it would refuse anyway, and a raise without the owner at the Surface. A raise is one request of at most
    3 dB: the next step is the owner's next command."""
    if target is not None or from_level is not None:
        if action != 'raise' or target is None or from_level is None:
            print('audio-ceiling: --from-level and --target must be used together with raise.', file=sys.stderr)
            return 2
    if action == 'show':
        return root_sh(audio_keys_script(), timeout=60).returncode
    if action == 'lower':
        if not 0 <= level <= AUDIO_MAX_LEVEL:
            print(f'audio-ceiling: refused: a level is 0..{AUDIO_MAX_LEVEL}. Nothing was sent.', file=sys.stderr)
            return 2
        return audio_command('BigSurfAudioCeilingLower', level)
    if not owner_present:
        print('audio-ceiling: refused: the ceiling rises only with the owner at the Surface and listening; pass '
              '--owner-present. Nothing was sent.', file=sys.stderr)
        return 2
    if target is not None:
        if not 0 <= from_level < target <= AUDIO_MAX_LEVEL or target - from_level > AUDIO_MAX_UNITS:
            print(f'audio-ceiling: refused: target must be 1–4 levels above the read level and at most {AUDIO_MAX_LEVEL}.',
                  file=sys.stderr)
            return 2
        return audio_command('BigSurfAudioCeilingRaiseTo', (from_level << 8) | target)
    if not 1 <= units <= AUDIO_MAX_UNITS:
        print(f'audio-ceiling: refused: --units is 1..{AUDIO_MAX_UNITS} (0.75 dB each, 3 dB at most a command). '
              'Nothing was sent.', file=sys.stderr)
        return 2
    return audio_command('BigSurfAudioCeilingRaise', units)


def audio_fault(action, owner_present):
    if action != 'clear':
        print('audio-fault: the one action is clear. Nothing was sent.', file=sys.stderr)
        return 2
    if not owner_present:
        print('audio-fault: refused: the fault latch is cleared only with the owner at the Surface, after the fault '
              'was read; pass --owner-present. Nothing was sent.', file=sys.stderr)
        return 2
    return audio_command('BigSurfAudioFaultClear', 'true')


def audio_tone(owner_present):
    if not owner_present:
        print('audio-tone: refused: the tone plays only with the owner at the Surface; say "tone now", then pass '
              '--owner-present. Nothing was sent.', file=sys.stderr)
        return 2
    return audio_command('BigSurfAudioTone', 'true')


AUDIO_PS0_KEYS = 'BigSurfAudio(PS0|Ceiling)'


def audio_ps0_verdict(text):
    """(passed, line) from the BigSurfAudioPS0 key as ioreg printed it in TEXT. PASS needs every reading: the result
    and the phase ok, PDE23 at PS0 during the phase and at PS3 after it, both FU21 mutes 1 after PS3 and no fault
    latched. A key that is missing counts as a reading that does not hold. A register that read back another value
    than was written is printed and decides nothing: Linux writes these registers and reads none of them back."""
    line = next((l for l in text.splitlines() if '"BigSurfAudioPS0" = ' in l), None)
    if line is None:
        return False, 'audio-ps0: NOT RUN: the kext published no BigSurfAudioPS0 key; nothing was powered.'

    def key(name, number=False, where=line):
        m = re.search(r'"%s"="?([^",}]*)' % name, where)
        if not m or not number:
            return m.group(1) if m else None
        try:
            return int(m.group(1), 0)   # ioreg prints numbers in decimal, or in hexadecimal with 0x
        except ValueError:
            return None

    result, phase, latched = key('Result'), key('PS0Phase'), key('FaultLatched', True)
    during, after = key('PS0PhasePDE23During', True), key('PDE23AfterPS3', True)
    mutes = (key('MuteAfterPS3L', True), key('MuteAfterPS3R', True))
    differ = key('PS0PhaseReadbackMismatches', True)
    readings = (f'PS0 phase {phase}, PDE23 {during} during and {after} after, FU21 mutes {mutes[0]}/{mutes[1]}, '
                f'{differ} readback differences, fault latched {latched}')
    if differ:
        # The block's list: one {"Index"=..,"Address"=..,"Written"=..,"Read"=..} for each address.
        listed = re.search(r'"PS0BlockMismatchList"=\(([^)]*)\)', line)
        entries = [tuple(key(k, True, e) for k in ('Address', 'Written', 'Read'))
                   for e in re.findall(r'\{[^}]*\}', listed.group(1) if listed else '')]
        shown = [f'{a:#x} wrote {w:#04x} read {r:#04x}' for a, w, r in entries if None not in (a, w, r)]
        if not shown:   # the list is not in the key: the phase's own first difference
            a, r = key('PS0PhaseFailedAddress', True), key('PS0PhaseMismatchValue', True)
            shown = [f'{a:#x} read {r:#04x}'] if None not in (a, r) else ['not listed']
        readings += f'; read back another value (a reading, as Linux reads none back): {", ".join(shown)}'
    if result and result.startswith('refused'):
        return False, f'audio-ps0: REFUSED: {result}; nothing was powered (fault latched {latched}).'
    off = after == 3 and mutes == (1, 1) and latched == 0
    if result == 'ok' and phase == 'ok' and during == 0 and off:
        return True, f'audio-ps0: PASS: the amplifier powered up muted and is back in PS3 ({readings}).'
    return False, f'audio-ps0: FAIL: {result} ({readings}). Do not run audio-tone.'


def audio_ps0(owner_present):
    """#859 Audio A6: the kext's muted PS0 phase alone (BigSurfAudioPS0 = true), sent once; then the kext's
    BigSurfAudioPS0 and BigSurfAudioCeiling keys as ioreg prints them and one verdict line. rc 0 only on PASS."""
    if not owner_present:
        print('audio-ps0: refused: the amplifier powers up only with the owner at the Surface; pass --owner-present. '
              'Nothing was sent.', file=sys.stderr)
        return 2
    script = ("/usr/bin/python3 -I - BigSurfAudioPS0 true <<'BIGSURF_AUDIO_COMMAND'\n".encode()
              + AUDIO_COMMAND.read_bytes() + b"\nBIGSURF_AUDIO_COMMAND\nrc=$?\n")
    script += (f"/usr/sbin/ioreg -r -c BigSurfAudioDriver -l -w0 | /usr/bin/grep -E '\"{AUDIO_PS0_KEYS}\" = ' "
               "|| echo 'audio: no BigSurfAudioPS0 or BigSurfAudioCeiling key'\nexit $rc\n").encode()
    result = root_sh(script, timeout=120, capture=True)
    text = (result.stdout + (result.stderr or b'')).decode(errors='replace')
    sys.stdout.write(text)
    passed, line = audio_ps0_verdict(text)
    print(line)
    return result.returncode or (0 if passed else 1)


def receipt_path(digest):
    return RECEIPTS / f'{digest}.json'


def surface_doubles():
    spec = importlib.util.spec_from_file_location('surface_doubles', pathlib.Path(__file__).with_name('surface_doubles.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def helper_receipt(path, host_run_log, no_device_commands=False):
    """Record that the script PATH, at its exact sha256, ran on the host against recorded Surface output; the log
    of that run is kept in the receipt. R18 and R19 lost cases to helpers never run anywhere, and later runs to
    helpers that passed against doubles written from memory (a `pmset -g sched` check that missed macOS 26's quoted
    owner, an ioreg read that kept one line of a multi-line value). So the log must show that a double of
    tools/surface_doubles.py served a fixture of tools/tests/fixtures/surface/ as it is in the tree; the receipt
    names those fixtures and the command lines no fixture answered. NO_DEVICE_COMMANDS is the receipt of a helper
    that calls no device command; the receipt records it and root-script warns. Returns 0, or 2 with nothing
    written."""
    path, host_run_log = pathlib.Path(path), pathlib.Path(host_run_log)

    def refuse(why):
        print(f'helper-receipt: refused: {why}', file=sys.stderr)
        return 2

    if host_run_log.is_dir():
        return refuse(f'{host_run_log} is a directory; pass the log file, not its directory')
    try:
        log = host_run_log.read_text(errors='replace')
        digest = sha256(path.read_bytes())
    except OSError as error:
        return refuse(str(error))
    if not log.strip():
        return refuse(f'{host_run_log} is empty; a receipt needs the log of a host run of {path}')
    seen, problems = surface_doubles().evidence(log, digest)
    if problems:
        return refuse('; '.join(problems))
    run = f'python3 -I tools/surface_doubles.py run --log LOG {path}'
    if no_device_commands:
        if seen['fixtures'] or seen['unserved']:
            return refuse(f'--no-device-commands, and the log shows device commands ('
                          + ', '.join([f['name'] for f in seen['fixtures']] + seen['unserved']) + ')')
    elif not seen['fixtures']:
        return refuse(f'{host_run_log} shows no `surface-double: served fixtures/surface/...` line: the helper did '
                      f'not run against recorded Surface output. Run it with the doubles ({run}) and pass that log; '
                      'a helper that calls no device command takes --no-device-commands'
                      + (f". No fixture answered: {'; '.join(seen['unserved'])}" if seen['unserved'] else ''))
    receipt = {'sha256': digest, 'script': str(path.resolve()), 'recorded': stamp(),
               'host_run_log': str(host_run_log.resolve()), 'host_run_log_sha256': sha256(log.encode()),
               'fixtures': seen['fixtures'], 'unserved': seen['unserved'],
               'no_device_commands': bool(no_device_commands), 'log': log}
    RECEIPTS.mkdir(parents=True, exist_ok=True)
    receipt_path(digest).write_text(json.dumps(receipt, indent=1) + '\n')
    print(f'receipt: {receipt_path(digest)}')
    print('fixtures: ' + (', '.join(f['name'] for f in seen['fixtures']) or 'none (--no-device-commands)'))
    if seen['unserved']:
        print('no fixture answered: ' + '; '.join(seen['unserved']))
    return 0


def root_script(path, timeout=None, no_receipt=False):
    """Run the local sh script PATH on the Surface as root, when a helper receipt holds its exact
    hash (rc 2 otherwise), or with NO_RECEIPT, which the run's stdout records."""
    data = pathlib.Path(path).read_bytes()
    digest = sha256(data)
    try:
        receipt = json.loads(receipt_path(digest).read_text())
        held = receipt.get('sha256') == digest
    except (OSError, ValueError):
        receipt, held = {}, False
    if held and receipt.get('no_device_commands'):
        print(f'warning: {path}: its receipt was recorded with --no-device-commands; no recorded Surface output '
              'stands behind its host run', file=sys.stderr)
    elif held and not receipt.get('fixtures'):
        print(f'warning: {path}: its receipt predates the fixture requirement; its host run met no recorded '
              'Surface output', file=sys.stderr)
    if not held:
        if not no_receipt:
            print(f'root-script: refused: {path} (sha256 {digest}) has no helper receipt; run it on the host '
                  f'against the recorded Surface output (python3 -I tools/surface_doubles.py run --log LOG {path}), '
                  f'then: surface.py helper-receipt {path} --host-run-log LOG (or pass --no-receipt)',
                  file=sys.stderr)
            return 2
        print(f'warning: running {path} without a helper receipt (--no-receipt)', file=sys.stderr)
        print(f'root-script: --no-receipt: {path} sha256 {digest} ran without a helper receipt', flush=True)
    return root_sh(data, timeout).returncode


HANDOFF_CASE_KEYS = ('cases', 'results')
HANDOFF_ID_KEYS = ('id', 'case', 'issue', 'name', 'key')
HANDOFF_STATUS_KEYS = ('status', 'result', 'outcome', 'verdict', 'state')
HANDOFF_EVIDENCE_KEYS = ('evidence', 'evidence_path', 'evidence_dir', 'artifacts', 'path')
HANDOFF_START_KEYS = ('start_utc', 'hardware_start_utc', 'hardware_start_utc_conservative',
                      'first_action_utc', 'first_action_utc_conservative', 'start')
HANDOFF_END_KEYS = ('end_utc', 'hardware_completed_utc', 'completed_utc', 'end')


def handoff_file(run):
    """The handoff JSON of the run directory RUN: FINAL-handoff.json first, then the newest other
    *handoff*.json, in RUN or RUN/operator. RUN may name the file itself."""
    run = pathlib.Path(run)
    if run.is_file():
        return run
    for d in (run, run / 'operator'):
        if (d / 'FINAL-handoff.json').is_file():
            return d / 'FINAL-handoff.json'
    found = sorted((f for d in (run, run / 'operator') if d.is_dir() for f in d.glob('*handoff*.json')),
                   key=lambda f: f.stat().st_mtime)
    if not found:
        die(f'{run} holds no FINAL-handoff.json or *handoff*.json (nor its operator/ directory)')
    return found[-1]


def _first(d, keys):
    if isinstance(d, dict):
        for k in keys:
            if d.get(k) not in (None, ''):
                return d[k]
    return None


def _text(value):
    if isinstance(value, list):
        return ', '.join(_text(v) for v in value) or '-'
    if isinstance(value, dict):
        return _text(_first(value, ('path', 'archive', 'file', 'dir')) or json.dumps(value, sort_keys=True))
    return ' '.join(str(value).split())


def handoff_header(h, name):
    boots = _first(h, ('boots', 'boots_used', 'boot_count'))
    if boots is None and isinstance(h.get('boots'), list):
        boots = len(h['boots'])
    budget = _first(h.get('timing'), ('max_boots',))
    if budget is None and isinstance(h.get('remaining_boots'), int) and isinstance(boots, int):
        budget = boots + h['remaining_boots']
    lease = h.get('lease')
    if isinstance(lease, dict):
        state = _first(lease, ('state', 'status'))
        if state is None and 'release_success' in lease:
            state = 'released' if lease['release_success'] else 'release failed'
        lease = ' '.join(str(x) for x in (_first(lease, ('holder',)), state) if x is not None) or '-'
    start = _first(h, HANDOFF_START_KEYS) or _first(h.get('timing'), HANDOFF_START_KEYS)
    end = _first(h, HANDOFF_END_KEYS) or _first(h.get('timing'), HANDOFF_END_KEYS)
    boots = '-' if boots is None else f'{boots}' + (f'/{budget}' if budget is not None else '')
    return (f'run {name}: boots {boots}  lease {_text(lease) if lease is not None else "-"}  '
            f'start {start or "-"}  end {end or "-"}')


def handoff_cases(h):
    """(id, status, evidence) per case, from a dict of id -> value or a list of case objects."""
    cases = _first(h, HANDOFF_CASE_KEYS) or []
    items = cases.items() if isinstance(cases, dict) else ((None, c) for c in cases)
    rows = []
    for key, value in items:
        if isinstance(value, dict):
            ident = key if key is not None else _first(value, HANDOFF_ID_KEYS)
            status = _first(value, HANDOFF_STATUS_KEYS)
            evidence = _first(value, HANDOFF_EVIDENCE_KEYS)
        else:
            ident, status, evidence = key, value, None
        rows.append((_text(ident if ident is not None else '?'), _text(status) if status is not None else '-',
                     _text(evidence) if evidence is not None else '-'))
    return rows


def run_status(run):
    """Print RUN's handoff header and one line per case. Reads local files only."""
    path = handoff_file(run)
    try:
        h = json.loads(path.read_text())
    except ValueError as error:
        die(f'{path} is not JSON: {error}')
    name = h.get('run') if isinstance(h.get('run'), str) and '/' not in h['run'] else pathlib.Path(run).name
    lines = [handoff_header(h, name), f'handoff: {path}']
    rows = handoff_cases(h)
    width = min(max((len(r[0]) for r in rows), default=0), 12)
    lines += [f'{i:<{width}}  {st}  evidence: {ev}' for i, st, ev in rows] or ['no cases in the handoff']
    print('\n'.join(lines))
    return lines


# Save the current pmset block on the Surface before arming hibernation.
# Disarm keeps that copy until it verifies the restored settings (#609, #681).
HIBERNATE_STATE = '/Users/Shared/bigsurf-hibernate-pmset.json'
HIBERNATE_MODE = '25'  # On | DiscardCleanInactive | DiscardCleanActive: write the image, then halt
# On the internal NVMe, /var/vm lives on Data, separate from the VM mount at
# /System/Volumes/VM (#651). Arming requires a storage poller for the image
# and a boot volume on the same disk so boot.efi can restore it.
HIBERNATE_IMAGE = '/var/vm/sleepimage'
HIBERNATE_COMPRESSION = 0x80  # HIB_COMPR_RATIO_INTEL, refs/xnu iokit/Kernel/IOHibernateIO.cpp:211
HIBERNATE_DISK_FREE = 1 << 30  # kIOHibernateDiskFreeSpace, IOHibernateIO.cpp:215
# The per-source pmset keys arm sets; the zeros keep any timer from starting a hibernation, so
# only an explicit trigger (pmset sleepnow, the native power key, the lid) does. standby is on (#941):
# with hibernatemode 25 the kernel then asks the sleep policy for a forced standby
# (kIOPMSleepFactorStandbyForced, refs/xnu iokit/Kernel/IOPMrootDomain.cpp:5537-5548), which the Mac
# policy tables answer with sleep type Standby: hibernation setup, the image, ACPI S4. With standby off
# the factor is HibernateForced, the MacBookPro16,2 table has no entry for it and answers DeepIdle or
# Normal, and the kernel skips the hibernation setup for those (:5796-5803, :5896).
HIBERNATE_SET = {'sleep': '0', 'standby': '1', 'autopoweroff': '0', 'powernap': '0'}
HIBERNATE_SOURCE_KEYS = ('hibernatemode', 'hibernatefile') + tuple(HIBERNATE_SET)
PMSET_SOURCES = {'AC Power': '-c', 'Battery Power': '-b', 'UPS Power': '-u'}
PMSET_GLOBAL = 'System-wide power settings'
POLLER_KEY = 'IOPolledInterface'  # kIOPolledInterfaceSupportKey
HBFX_BUNDLE = 'as.lvs1974.HibernationFixup'
S4_ARG = 'bigsurf-s4=1'  # H1.2: the framebuffers drop kIOPMPreventSystemSleep
# H2a (#940). Before a system sleep the root domain calls the platform expert's IOPMSetSleepSupported
# (refs/xnu iokit/Kernel/IOPMrootDomain.cpp:7883-7903). AppleACPIPlatformExpert answers "not permitted",
# and the sleep ends in dark wake with kPMPCIUnsupported, unless ACPI offers S3 (\_S3) or S0 idle
# (\_SB.LPS0 returning 1, or bit 24 of boot-arg acpi, which keeps S0 without that object). It logs the
# states it found once per boot. A firmware with S0, S4 and S5 only gets there with the boot-arg.
ACPI_S0_ARG = 'acpi=0x1000000'
ACPI_KEEP_S0 = 1 << 24
# #965. A restore is a wake whose type the platform may not name. The root domain then goes to full wake only
# when the booter cleared kIOHibernateOptionDarkWake (bit 3 of IOHibernateOptions); otherwise it stays in dark
# wake, display off, unless boot-arg darkwake has a promotion bit (0x1 early, 0x2 late; macOS on Intel
# defaults to 0; refs/xnu iokit/Kernel/IOPMrootDomain.cpp:3318-3390, 6976-6981).
DARKWAKE_ARG = 'darkwake=2'
DARKWAKE_PROMOTION = 0x3
RESUME_TRACE_VAR = 'bigsurf-resume-trace'  # kexts/BigSurfPower/ResumeTrace.cpp
SLEEP_STATES_LINE = re.compile(r'ACPI: sleep states((?: S\d)*)[ \t]*$', re.M)
SLEEP_STATES_READ = ('b=$(sysctl -n kern.boottime | sed "s/.* sec = \\([0-9]*\\).*/\\1/"); '
                     '/usr/bin/log show --style compact --start "$(date -r $((b - 60)) "+%Y-%m-%d %H:%M:%S")" '
                     '--end "$(date -r $((b + 300)) "+%Y-%m-%d %H:%M:%S")" '
                     '--predicate \'process == "kernel" AND eventMessage BEGINSWITH "ACPI: sleep states"\'')
PMSET_LINE = re.compile(r'^\s+(\S.*?)\s+(\S+)(?:\s+\(.*\))?\s*$')


class HibernateRefusal(Exception):
    pass


def parse_pmset(text):
    """`pmset -g custom` or `pmset -g` output as {section: {key: value}}."""
    sections, current = {}, None
    for line in text.splitlines():
        if line.strip() and not line[0].isspace() and line.rstrip().endswith(':'):
            current = sections.setdefault(line.strip()[:-1], {})
        elif current is not None and (match := PMSET_LINE.match(line)):
            current[match.group(1)] = match.group(2)
    return sections


def media_paths(root, bsd_name):
    """Every service-plane path (root first) to the IOMedia whose BSD Name is BSD_NAME, in an
    `ioreg -a -l -p IOService` dump. ioreg lists an entry under its first parent first."""
    found, stack = [], [(root, (root,))]
    while stack:
        node, path = stack.pop()
        if node.get('IOObjectClass') == 'IOMedia' and node.get('BSD Name') == bsd_name:
            found.append(list(path))
        stack.extend((c, path + (c,)) for c in reversed(node.get('IORegistryEntryChildren') or []))
    return found


def node_label(node):
    return f"{node.get('IORegistryEntryName', '?')}<{node.get('IOObjectClass', '?')}>"


def media_pollers(root, bsd_name):
    """(pollers, path text) as IOPolledFilePollers::copyPollers collects them for the image's
    IOMedia (refs/xnu iokit/Kernel/IOPolledInterface.cpp:124-150): walking up from the media,
    IOPolledInterface false clears the list and stops, a poller object (ioreg prints it as
    'X is not serializable') joins it, and a service with device memory (ioreg: IODeviceMemory)
    ends the walk while the list is still empty. An empty list is kIOReturnUnsupported: no
    image can be written to that disk. The platform expert's pollers (SMC, ACPI events) sit
    above every disk and write nothing, so only the pollers below it are returned: the storage
    pollers, of which the image disk needs one."""
    paths = media_paths(root, bsd_name)
    if not paths:
        return [], f'no IOMedia {bsd_name} in the registry'
    pollers, walked, platform = [], [], False
    for node in reversed(paths[0]):
        walked.append(node_label(node))
        platform = platform or 'PlatformExpert' in str(node.get('IOObjectClass'))
        value = node.get(POLLER_KEY)
        if value is False:
            pollers = []
            break
        if isinstance(value, str):
            pollers.append((value.split(' ', 1)[0], platform))
        if 'IODeviceMemory' in node and not pollers:
            break
    return [name for name, above in pollers if not above], ' > '.join(walked)


def image_store(info):
    """The BSD name of the one device an image file's extents sit on, from `diskutil info
    -plist` of the volume holding it: the APFS physical store, or the partition itself."""
    stores = [s.get('APFSPhysicalStore') for s in info.get('APFSPhysicalStores') or []]
    if len(stores) > 1:
        raise HibernateRefusal(f'the image volume spans {len(stores)} physical stores; the kernel '
                               'needs every extent on one device (refs/xnu bsd/kern/kern_symfile.c:484-492)')
    store = stores[0] if stores else info.get('DeviceIdentifier')
    if not store:
        raise HibernateRefusal('diskutil names no device for the image volume')
    return store


def pmset_block(custom, system):
    """The settings arm replaces: per source the keys of HIBERNATE_SOURCE_KEYS that pmset lists,
    and the global SleepDisabled (pmset -g; absent means 0)."""
    sources = {s: {k: v[k] for k in HIBERNATE_SOURCE_KEYS if k in v}
               for s, v in custom.items() if s in PMSET_SOURCES}
    if not sources:
        raise HibernateRefusal('pmset -g custom lists no power source')
    return {'disablesleep': system.get(PMSET_GLOBAL, {}).get('SleepDisabled', '0'), 'sources': sources}


def check_image_file(path):
    if not path.startswith('/') or re.search(r'\s', path) or path.endswith('/'):
        raise HibernateRefusal(f'the image file must be an absolute path without spaces: {path!r}')
    return path


def arm_script(block, image_file):
    """pmset commands for the PLAN section 1 block. Sleep is enabled last, so a failure part
    way leaves it disabled."""
    lines = ['set -e']
    for source, values in sorted(block['sources'].items()):
        args = ['hibernatemode', HIBERNATE_MODE, 'hibernatefile', image_file]
        args += [x for k, v in HIBERNATE_SET.items() if k in values for x in (k, v)]
        lines.append(' '.join(['pmset', PMSET_SOURCES[source]] + [shlex.quote(a) for a in args]))
    lines.append('pmset -a disablesleep 0')
    return '\n'.join(lines + ['']).encode()


def disarm_script(block):
    """pmset commands that put BLOCK back. Sleep is disabled again first."""
    lines = ['set -e', f"pmset -a disablesleep {shlex.quote(block['disablesleep'])}"]
    for source, values in sorted(block['sources'].items()):
        if values:
            args = [x for k in HIBERNATE_SOURCE_KEYS if k in values for x in (k, values[k])]
            lines.append(' '.join(['pmset', PMSET_SOURCES[source]] + [shlex.quote(a) for a in args]))
    return '\n'.join(lines + ['']).encode()


def block_differences(want, custom, system):
    """Where the pmset readings differ from the block WANT (empty when they match)."""
    have = pmset_block(custom, system)
    out = [] if have['disablesleep'] == want['disablesleep'] else [
        f"SleepDisabled {have['disablesleep']} (want {want['disablesleep']})"]
    for source, values in sorted(want['sources'].items()):
        for key, value in values.items():
            got = have['sources'].get(source, {}).get(key)
            if got != value:
                out.append(f'{source} {key} {got} (want {value})')
    return out


def armed_block(block, image_file):
    """The block arm sets, for the readback."""
    sources = {}
    for source, values in block['sources'].items():
        sources[source] = {'hibernatemode': HIBERNATE_MODE, 'hibernatefile': image_file}
        sources[source].update({k: v for k, v in HIBERNATE_SET.items() if k in values})
    return {'disablesleep': '0', 'sources': sources}


class SurfaceHibernate:
    """The Surface side of `hibernate`: readings over ssh, pmset as root, the saved block."""

    def text(self, command):
        result = ssh_run(command, timeout=120)
        return result.stdout.decode(errors='replace') if result.returncode == 0 else None

    def registry(self):
        return plistlib.loads(ssh('ioreg -a -l -p IOService -w0', timeout=120))

    def volume_device(self, directory):
        """The BSD name of the volume holding `directory` (its st_dev). diskutil only takes a
        device or a mount point, and /var/vm is a plain directory on the Data volume."""
        device = (self.text('stat -f %Sd ' + shlex.quote(directory)) or '').strip()
        if not re.fullmatch(r'disk\d+(s\d+)*', device):
            raise HibernateRefusal(f'no directory {directory} on a disk volume (stat -f %Sd: {device!r})')
        return device

    def disk_info(self, device):
        result = ssh_run('diskutil info -plist ' + shlex.quote(device), timeout=60)
        if result.returncode:
            raise HibernateRefusal(f'diskutil has no volume {device}')
        return plistlib.loads(result.stdout)

    def root(self, script):
        result = root_sh(script, timeout=120, capture=True)
        return result.returncode, (result.stdout + result.stderr).decode(errors='replace')

    def read_state(self):
        raw = ssh(f'cat {HIBERNATE_STATE} 2>/dev/null || true').strip()
        return json.loads(raw) if raw else None

    def write_state(self, state):
        ssh(f'cat > {HIBERNATE_STATE}.new && mv {HIBERNATE_STATE}.new {HIBERNATE_STATE}',
            data=json.dumps(state, indent=2).encode())

    def drop_state(self):
        ssh(f'mv {HIBERNATE_STATE} {HIBERNATE_STATE}.disarmed-{stamp()}')


def acpi_flags(bootargs):
    """Boot-arg acpi as AppleACPIPlatformExpert::probe reads it: a 32-bit number, 0 when absent."""
    for token in bootargs.split():
        if token.startswith('acpi='):
            try:
                return int(token[5:], 0) & 0xffffffff
            except ValueError:
                return 0
    return 0


def darkwake_flags(bootargs):
    """Boot-arg darkwake as the root domain parses it: a number, 0 when absent."""
    for token in bootargs.split():
        if token.startswith('darkwake='):
            try:
                return int(token[9:], 0) & 0xffffffff
            except ValueError:
                return 0
    return 0


def platform_sleep(remote):
    """(states, refusal): the ACPI sleep states this boot's kernel logged (None when the line is not in
    the log) and, when the platform expert will refuse system sleep, why. Without the line, bit 24 of
    boot-arg acpi decides: it keeps S0 whatever the tables say."""
    found = SLEEP_STATES_LINE.findall(remote.text(SLEEP_STATES_READ) or '')
    states = found[-1].split() if found else None
    if states is not None and ('S0' in states or 'S3' in states):
        return states, None
    if states is None and acpi_flags(remote.text('sysctl -n kern.bootargs') or '') & ACPI_KEEP_S0:
        return states, None
    seen = f"ACPI: sleep states {' '.join(states)}" if states is not None else 'no ACPI: sleep states line in the boot log'
    return states, (f'{seen}: without S0 or S3 the kernel refuses every system sleep (kPMPCIUnsupported, #940); '
                    f'add {ACPI_S0_ARG} with surface.py boot-args and reboot')


def pmset_readings(remote):
    custom, system = remote.text('pmset -g custom'), remote.text('pmset -g')
    if custom is None or system is None:
        raise HibernateRefusal('pmset -g did not answer')
    return parse_pmset(custom), parse_pmset(system)


def volume_info(remote, directory):
    return remote.disk_info(remote.volume_device(directory))


def whole_disk(bsd_name):
    return re.match(r'disk\d+', bsd_name).group(0)


def image_pollers(remote, image_file, registry=None):
    store = image_store(volume_info(remote, os.path.dirname(image_file) or '/'))
    pollers, walked = media_pollers(registry if registry is not None else remote.registry(), store)
    return store, pollers, walked


def image_space(remote, image_file, info=None):
    """(bytes the image may need, bytes it can have). The kernel sizes and grows the file itself
    (kern_open_file_for_direct_io, refs/xnu bsd/kern/kern_symfile.c:344-388): on Intel at least
    ~53 % of the pages it saves (IOHibernateIO.cpp:622-628, HIB_COMPR_RATIO_INTEL 50 % plus 6 %),
    keeping kIOHibernateDiskFreeSpace (1 GiB, :215) free when it can. The worst case saves all RAM.
    The space it can have is the free space plus what the existing file already holds (:359)."""
    info = info if info is not None else volume_info(remote, os.path.dirname(image_file) or '/')
    memsize = int((remote.text('sysctl -n hw.memsize') or '0').strip() or 0)
    if not memsize:
        raise HibernateRefusal('sysctl hw.memsize did not answer')
    need = (memsize * 106 // 100) * HIBERNATE_COMPRESSION // 256 + HIBERNATE_DISK_FREE
    free = int(info.get('APFSContainerFree') or info.get('FreeSpace') or 0)
    existing = (remote.text('stat -f %z ' + shlex.quote(image_file) + ' 2>/dev/null') or '').strip()
    return need, free + (int(existing) if existing.isdigit() else 0)


def hibernate_arm(remote, image_file, say=print):
    """Save the current pmset block on the Surface, then set PLAN section 1's block. Refuses an
    image disk without a storage poller (PLAN risk 1: the kernel would go on into an ACPI sleep
    entry the firmware does not have), a Surface already armed (its saved block would be
    replaced by the armed one, and disarm could no longer put sleep back to disabled) and a boot
    whose platform expert refuses system sleep (#940: the sleep would end in dark wake)."""
    check_image_file(image_file)
    if remote.read_state() is not None:
        raise HibernateRefusal(f'already armed: {HIBERNATE_STATE} holds the block to put back; run disarm first')
    refusal = platform_sleep(remote)[1]
    if refusal:
        raise HibernateRefusal(refusal)
    info = volume_info(remote, os.path.dirname(image_file) or '/')
    store = image_store(info)
    pollers, walked = media_pollers(remote.registry(), store)
    if not pollers:
        raise HibernateRefusal(f'{image_file} is on {store}, which has no storage poller on its registry '
                               f'path ({walked}); the kernel cannot write an image there')
    boot = image_store(volume_info(remote, '/'))
    if whole_disk(store) != whole_disk(boot):
        raise HibernateRefusal(f'{image_file} is on {store}, not on the boot volume\'s disk {whole_disk(boot)} '
                               f'(boot.efi restores the image from the disk it boots)')
    need, have = image_space(remote, image_file, info)
    if have < need:
        raise HibernateRefusal(f'{image_file} may need {need >> 20} MiB (RAM image plus 1 GiB free) and its '
                               f'volume has {have >> 20} MiB')
    custom, system = pmset_readings(remote)
    block = pmset_block(custom, system)
    remote.write_state({'saved': block, 'image_file': image_file, 'store': store, 'pollers': pollers,
                        'armed_at': stamp()})
    say(f'saved the pmset block in {HIBERNATE_STATE}; {store} pollers: {", ".join(pollers)}')
    rc, out = remote.root(arm_script(block, image_file))
    if rc:
        raise HibernateRefusal(f'pmset failed ({rc}): {out.strip()}; the saved block stays, run disarm')
    left = block_differences(armed_block(block, image_file), *pmset_readings(remote))
    if left:
        raise HibernateRefusal('pmset did not take: ' + '; '.join(left) + '; run disarm')
    say(f"armed: hibernatemode {HIBERNATE_MODE}, hibernatefile {image_file}, standby {HIBERNATE_SET['standby']}, "
        'SleepDisabled 0')


def hibernate_disarm(remote, say=print):
    """Put back the pmset block arm saved, check it, then retire the saved file."""
    state = remote.read_state()
    if state is None:
        raise HibernateRefusal(f'not armed: no {HIBERNATE_STATE}')
    block = state['saved']
    rc, out = remote.root(disarm_script(block))
    if rc:
        raise HibernateRefusal(f'pmset failed ({rc}): {out.strip()}; {HIBERNATE_STATE} is kept')
    left = block_differences(block, *pmset_readings(remote))
    if left:
        raise HibernateRefusal('the restored block differs: ' + '; '.join(left) + f'; {HIBERNATE_STATE} is kept')
    remote.drop_state()
    say(f"disarmed: SleepDisabled {block['disablesleep']}, " + '; '.join(
        f"{s} hibernatemode {v.get('hibernatemode')}" for s, v in sorted(block['sources'].items())))


def hibernate_status(remote, say=print):
    """Read-only: pmset, the kernel's hibernate state, the poller of the image disk, the
    hibernation NVRAM variables, Boot0080, HibernationFixup, bigsurf-s4, the ACPI sleep states and
    the power key."""
    custom, system = pmset_readings(remote)
    state = remote.read_state()
    say('armed:', f"yes since {state.get('armed_at')} ({HIBERNATE_STATE})" if state else 'no')
    say('SleepDisabled', system.get(PMSET_GLOBAL, {}).get('SleepDisabled', '0'))
    for source, values in sorted(custom.items()):
        say(f'{source}:', ' '.join(f'{k} {values[k]}' for k in HIBERNATE_SOURCE_KEYS + ('Sleep On Power Button',)
                                   if k in values))
    kernel = (remote.text('sysctl -n kern.hibernatefile kern.hibernatemode kern.hibernatecount '
                          'kern.bootargs') or '').splitlines()
    say('kern.hibernatefile/mode/count:', ' '.join(kernel[:3]))
    bootargs = kernel[3] if len(kernel) > 3 else ''
    say(S4_ARG, 'set' if S4_ARG in bootargs.split() else 'NOT set (the framebuffers refuse system sleep)')
    states, refusal = platform_sleep(remote)
    say('ACPI sleep states:', ' '.join(states) if states is not None else 'not in the boot log',
        f'(boot-arg acpi {acpi_flags(bootargs):#x})', 'system sleep allowed' if not refusal else 'REFUSED: ' + refusal)
    darkwake = darkwake_flags(bootargs)
    say(f'darkwake {darkwake:#x}:', 'a restore is promoted to full wake' if darkwake & DARKWAKE_PROMOTION else
        f'no promotion; a restore the booter marks dark stays dark, display off ({DARKWAKE_ARG} promotes it)')
    image = (state or {}).get('image_file') or (kernel[0] if kernel else '')
    registry = remote.registry()
    # Where the last sleep or restore of the boot before this one stopped (#965): the NVRAM record is kept
    # until the next will-sleep, the CMOS stage is the byte as this boot found it.
    trace = (remote.text(f'nvram {RESUME_TRACE_VAR} 2>/dev/null') or '').strip()
    say('resume trace, NVRAM:', trace.split('\t', 1)[-1] if trace else 'none')
    for node in class_nodes(registry, 'BigSurfResumeTrace'):
        found = node.get('BigSurfResumeTrace') or {}
        say('resume trace, CMOS at start:', found.get('cmos-at-start-stage', 'not read'),
            f"(byte {found.get('cmos-at-start', 0):#04x}, index {found.get('cmos-index', 0):#04x});",
            'this boot:', found.get('this-boot', 'no sleep yet'), f"[{node.get('BigSurfResumeTraceState')}]")
    if image.startswith('/'):
        try:
            store, pollers, walked = image_pollers(remote, image, registry)
            say(f'image {image} on {store}: pollers', ', '.join(pollers) if pollers else f'NONE ({walked})')
            need, have = image_space(remote, image)
            say(f'image space: needs up to {need >> 20} MiB, has {have >> 20} MiB')
        except HibernateRefusal as error:
            say(f'image {image}:', error)
    for name in HIBERNATE_VARS:
        say(f'{APPLE_BOOT_GUID}:{name}', 'present' if remote.text(f'nvram {APPLE_BOOT_GUID}:{name}') else 'absent')
    loaded = remote.text(f'kmutil showloaded --list-only --bundle-identifier {HBFX_BUNDLE} 2>/dev/null') or ''
    say('HibernationFixup', 'loaded' if HBFX_BUNDLE in loaded else 'not loaded')
    buttons = class_nodes(registry, "PlatformButtons")
    say('PlatformButtons PowerKeyAction', ', '.join(str(n.get('PowerKeyAction')) for n in buttons) or 'no instance')


def hibernate_command(action, image_file):
    remote = SurfaceHibernate()
    try:
        if action == 'status':
            hibernate_status(remote)
            ok, message = read_boot_check()
            print(('' if ok else 'STOP: ') + message)
            with mounted('ro'):
                boot = plistlib.loads(ssh(f'cat {MOUNT}/EFI/OC/config.plist')).get('Misc', {}).get('Boot', {})
            print('ESP config HibernateMode', boot.get('HibernateMode'), 'HibernateSkipsPicker',
                  boot.get('HibernateSkipsPicker'))
            return
        if not read_lease():
            die(f'take the lease before hibernate {action}')
        if action == 'arm':
            hibernate_arm(remote, image_file)
        else:
            hibernate_disarm(remote)
    except HibernateRefusal as error:
        die(f'hibernate {action}: {error}')


TUNNEL_READINGS = r"""
/usr/sbin/sysctl -n debug.bigsurftb >/dev/null 2>&1
echo '== kext'; ioreg -rc BigSurfThunderbolt -l -w0 | grep -E '^ *"[a-z][a-z0-9-]*" = '
echo '== ports'; for p in TRP0 TRP1 TRP2 TRP3; do ioreg -rn $p -l -w0 -d1 | grep -E '"IOPCIExpressLinkStatus" = ' | sed "s/^.*= /$p /"; done
echo '== usb'; ioreg -p IOUSB -w0 | grep -i -E 'display' | sed -E 's/^[ |+o-]*//; s/@.*$//'
"""


def tunnel_readings(text):
    """Parse TUNNEL_READINGS: the BigSurfThunderbolt readout (#966; empty without the kext), the Thunderbolt
    root ports' Link Status and the USB devices of an attached display. The read of debug.bigsurftb before it has
    the driver read its root ports' Link Status again ('links'); 'enumerated' is IOPCIFamily's, which follows a
    hot plug: a tunnel the firmware built for a cable plugged in after the driver's operation shows there too."""
    sections, name = {}, None
    for line in text.splitlines():
        if line.startswith('== '):
            name = line[3:].strip()
            sections[name] = []
        elif name and line.strip():
            sections[name].append(line.strip())
    kext = {}
    for line in sections.get('kext', []):
        key, _, value = line.partition(' = ')
        kext[key.strip('"')] = value.strip('"')
    links = {}
    for line in sections.get('ports', []):
        port, _, value = line.partition(' ')
        links[port] = int(value)
    live = re.findall(r'\d+', kext.get('root-port-link-status', ''))
    return {'kext': kext, 'links': [int(v) for v in live] if live else sorted(links.values()),
            'enumerated': sorted(links.values()), 'displays': sections.get('usb', [])}


IOM_ACTIVITY = {3: 'USB', 4: 'safe mode', 5: 'DisplayPort', 6: 'DisplayPort and USB', 7: 'Thunderbolt',
                0xc: 'USB alternate mode', 0xd: 'Thunderbolt and USB'}
IOM_THUNDERBOLT = (7, 0xd)
TUNNEL_HEX_KEYS = ('vs-cap-', 'iom-port-status', 'acpi-u4', 'acpi-cmsk', 'acpi-os', 'acpi-scme', 'acpi-it',
                   'pci-command', 'pmcsr', 'cmos-f', 'root-port-link-status')
TUNNEL_REPLUG = "replug the display's cable: the firmware builds the tunnel of a cable plugged in while it runs; " \
                'if it is still absent after that, surface.py tunnel --connect'



def iom_ports(value):
    """BigSurfThunderbolt's iom-port-status (the IOM's Type-C port status words, as Linux's intel_pmc_mux.c reads
    them: bit 31 connected, bits 9:6 the activity): [(port, activity)] of the connected ports, None when unread."""
    if not value or 'unread' in value:
        return None
    words = [int(v) for v in re.findall(r'\d+', value)]
    return [(i, word >> 6 & 0xf) for i, word in enumerate(words) if word & 1 << 31]


def tunnel_port_mode(kext):
    """One clause on what the firmware's own state says about a missing tunnel, '' without the readout."""
    said = []
    mode = kext.get('acpi-u4cm', '')
    if mode.isdigit():
        said.append('the firmware booted the host router in '
                    + ('software' if int(mode) & 7 == 1 else 'firmware') + ' connection manager mode')
    ports = iom_ports(kext.get('iom-port-status-after')) or iom_ports(kext.get('iom-port-status'))
    if ports is None:
        said.append(f'the Type-C ports\' mode was not read; {TUNNEL_REPLUG}')
    else:
        names = ', '.join(f'port {i} {IOM_ACTIVITY.get(a, f"activity {a}")}' for i, a in ports) or 'no port connected'
        if any(a in IOM_THUNDERBOLT for _, a in ports):
            said.append(f'a Type-C port is in Thunderbolt mode ({names}) and the firmware built no tunnel: '
                        'surface.py tunnel --connect')
        else:
            said.append(f'no Type-C port is in Thunderbolt mode ({names}); {TUNNEL_REPLUG}')
    if kext.get('cmos-extended-used') == '0':
        said.append('cmos-f3 and cmos-f4 are no readings (the extended CMOS bank reads 0xff throughout)')
    return '; '.join(said)


def tunnel_verdict(readings):
    """(rc, line). A root port Link Status with the data link layer active (bit 13; 0x3041 with the firmware's
    tunnel for the XDR, 0x1001 without) is a tunnel. rc 1: a display's USB side is attached and no tunnel exists,
    so the display hardware has no sink in this boot and a dark display is not the display driver's failure. The
    line then says, from BigSurfThunderbolt's readout, whether the display's Type-C port is in Thunderbolt mode:
    when it is not, no command to the controller can build a tunnel and the cable has to be replugged (the port
    renegotiates and the firmware connection manager, which the driver's operation left running, builds the
    tunnel; run 1121l's dark XDR came up that way with no second request). The driver's state is its last
    operation's, so a tunnel built after it reads present here beside "tunnel absent" there."""
    def active(values):
        return [v for v in values if v != 0xffff and v & 0x2000]
    seen = readings['links'] if active(readings['links']) or not active(readings.get('enumerated', [])) \
        else readings['enumerated']
    up = active(seen)
    state = readings['kext'].get('state')
    kext = f'BigSurfThunderbolt: {state}' if state else 'BigSurfThunderbolt: not loaded'
    if up and state and state not in ('tunnel present', 'connected'):
        kext = f'BigSurfThunderbolt\'s last operation: {state}'
    links = 'root port link status ' + (' '.join(f'0x{v:04x}' for v in seen) or 'not read')
    if up:
        return 0, f'tunnel present ({links}; {kext})'
    if readings['displays']:
        mode = tunnel_port_mode(readings['kext'])
        return 1, (f'tunnel absent with a display attached ({", ".join(readings["displays"])} on USB; {links}; {kext}): '
                   'no Thunderbolt tunnel exists in this boot, the display hardware has no sink'
                   + (f'; {mode}' if mode else ''))
    return 0, f'tunnel absent, no display attached ({links}; {kext})'


def tunnel_cmos_write(flag, key, sysctl_value):
    """One requested write of a firmware CMOS byte through BigSurfThunderbolt (the driver writes neither byte by
    itself). Needs the lease. Prints the byte before and after and, for 0xF4, the command that writes the previous
    value back."""
    if not read_lease():
        die(f'take the lease before tunnel {flag}')
    if root_sh(f'/usr/sbin/sysctl debug.bigsurftb={sysctl_value}\n'.encode(), timeout=60).returncode:
        die(f'tunnel {flag}: debug.bigsurftb is not there (BigSurfThunderbolt not loaded), refused the write, '
            'or the byte did not read back as written')
    kext = tunnel_readings(ssh(TUNNEL_READINGS).decode(errors='replace'))['kext']
    before, after = kext.get(f'{key}-previous'), kext.get(key)
    if before is None or after is None:
        die(f'tunnel {flag}: the kext did not report {key}-previous')
    line = f'{key} {before} -> {after}, read by the firmware at the next boot'
    if key == 'cmos-f4':
        line += f'; to write the previous value back: surface.py tunnel --restore-cmos-f4 {before}'
    print(line)


def tunnel_command(connect, clear_cmos_f3=False, set_cmos_f4=False, restore_cmos_f4=None):
    """#966: say whether the Thunderbolt tunnel of an attached display exists. --connect (needs the lease) has
    BigSurfThunderbolt send the firmware's connect topology command first (debug.bigsurftb=1; it sends nothing
    while a tunnel exists; up to 14 s when the firmware answers nothing). It is the step after a display was
    plugged in, or its cable replugged, with macOS running.

    The firmware's two CMOS bytes of this path are written only by these requests (lease; a reboot follows, the
    firmware reads them at boot), in this order for a boot that stays without a tunnel:
    --clear-cmos-f3: extended CMOS 0xF3 = 0, when the readout has cmos-f3 1 (the DSDT's _PTS writes it to 1 and
    nothing writes it back).
    --set-cmos-f4: 0xF4 = 1, the value the platform _OSC handler records for an OS without native USB4, only
    after --clear-cmos-f3 changed nothing. Its output names the previous value; --restore-cmos-f4 VALUE writes
    that back when the boot after it is no different."""
    if clear_cmos_f3:
        tunnel_cmos_write('--clear-cmos-f3', 'cmos-f3', 2)
    if set_cmos_f4:
        tunnel_cmos_write('--set-cmos-f4', 'cmos-f4', 0xf400 | 1)
    if restore_cmos_f4 is not None:
        if not 0 <= restore_cmos_f4 <= 0xff:
            die('tunnel --restore-cmos-f4: a byte, 0 to 255')
        tunnel_cmos_write('--restore-cmos-f4', 'cmos-f4', 0xf400 | restore_cmos_f4)
    if connect:
        if not read_lease():
            die('take the lease before tunnel --connect')
        result = root_sh(b'/usr/sbin/sysctl debug.bigsurftb=1\n', timeout=60)
        if result.returncode:
            die('tunnel --connect: debug.bigsurftb is not there (BigSurfThunderbolt not loaded) or refused the write')
    readings = tunnel_readings(ssh(TUNNEL_READINGS).decode(errors='replace'))
    for key in sorted(readings['kext']):
        value = readings['kext'][key]
        if key.startswith(TUNNEL_HEX_KEYS):
            value = re.sub(r'\d+', lambda m: hex(int(m.group())), value)
        print(f'{key} {value}')
    rc, line = tunnel_verdict(readings)
    print(line)
    return rc


def class_nodes(root, io_class):
    """Every registry node of IOObjectClass IO_CLASS."""
    out, stack = [], [root]
    while stack:
        node = stack.pop()
        if node.get('IOObjectClass') == io_class:
            out.append(node)
        stack.extend(node.get('IORegistryEntryChildren') or [])
    return out


def status():
    print(ssh('sw_vers -buildVersion; uptime; nvram boot-args; '
              'kmutil showloaded --list-only 2>/dev/null | grep -v com.apple | awk \'{print $6, $7}\'').decode())
    print('ESP:', helper('resolve', check=False).decode().strip() or 'not resolved (see helper error)')
    ok, message = read_boot_check()
    print(('' if ok else 'STOP: ') + message)
    with mounted('ro'):
        config = ssh(f'cat {MOUNT}/EFI/OC/config.plist')
    c = plistlib.loads(config)
    print('ESP config.plist', sha256(config)[:16], [e['BundlePath'] for e in c['Kernel']['Add'] if e.get('Enabled')])
    if BASELINE.exists():
        same = sha256((BASELINE / 'config.plist').read_bytes()) == sha256(config)
        print('baseline:', json.loads((BASELINE / 'kit.json').read_text())['name'], '(installed)' if same else '(NOT installed)')
    print('lease:', read_lease())


PENDING_LINE = 'Active GUI session already exists for user, pending request'


def session_commands(uid):
    return SESSION_READINGS.replace('{uid}', str(int(uid)))


SESSION_READINGS = f'''
echo '== gui{{uid}}'; launchctl print gui/{{uid}} 2>&1 | head -20
echo '== procs'; ps -axo pid,user,lstart,command | grep -E '/MacOS/loginwindow( |$)|/Resources/WindowServer( |$)' | grep -v grep
echo '== console'; stat -f%Su /dev/console
ioreg -a -d1 -n Root | grep -A1 -E 'kCGSSessionOnConsoleKey|kCGSSessionUserNameKey|kCGSessionLoginDoneKey|kSCSecuritySessionID'
echo '== launchd'; log show --last 15m --style compact --predicate 'process == "launchd" AND eventMessage CONTAINS "{PENDING_LINE}"' 2>/dev/null | grep -F '{PENDING_LINE}' | tail -5
'''


def session_readings(text, uid):
    """Parse the sectioned capture SESSION_READINGS prints (the same sections as the #115 evidence)."""
    sections, name = {}, None
    for line in text.splitlines():
        if line.startswith('== '):
            name = line[3:].strip()
            sections[name] = []
        elif name:
            sections[name].append(line)
    domain_text = '\n'.join(sections.get(f'gui{uid}', []))
    domain = None
    if f'gui/{uid} = {{' in domain_text:
        creator = re.search(r'creator = loginwindow\[(\d+)\]', domain_text)
        handle = re.search(r'^\s*handle = (\d+)', domain_text, re.M)
        domain = {'creator': int(creator.group(1)) if creator else None,
                  'handle': int(handle.group(1)) if handle else None}
    loginwindow, windowserver = [], []
    for line in sections.get('procs', []):
        fields = line.split()
        if fields and fields[0].isdigit():
            if re.search(r'/MacOS/loginwindow( |$)', line):
                loginwindow.append(int(fields[0]))
            elif '/Resources/WindowServer' in line:
                windowserver.append(int(fields[0]))
    console = sections.get('console', [])
    console_text = '\n'.join(console)
    return {
        'uid': uid,
        'domain': domain,
        'loginwindow': loginwindow,
        'windowserver': windowserver,
        'console_user': console[0].strip() if console else None,
        'console_sessions': [int(v) for v in re.findall(
            r'<key>kSCSecuritySessionID</key>\s*<integer>(\d+)</integer>', console_text)],
        'pending': [int(v) for v in re.findall(
            r'\[loginwindow/(\d+):\] ' + re.escape(PENDING_LINE), '\n'.join(sections.get('launchd', [])))],
    }


def session_state(r):
    """'hung', 'healthy' or 'unclear', with the reason. Only 'hung' allows a bootout.

    Hung (#115): the gui/<uid> domain was created by a loginwindow that is no longer running,
    a new loginwindow runs, and either launchd logged that loginwindow's pending request
    ("Active GUI session already exists for user, pending request") or the console session
    belongs to a different security session than the domain."""
    domain = r['domain']
    if domain is None:
        return 'unclear', f"no gui/{r['uid']} domain: nothing to boot out"
    if not r['loginwindow']:
        return 'unclear', 'no loginwindow running'
    if domain['creator'] in r['loginwindow']:
        return 'healthy', f"gui/{r['uid']} was created by the running loginwindow[{domain['creator']}]"
    if domain['creator'] is None:
        return 'unclear', f"gui/{r['uid']} names no loginwindow creator"
    stale = f"gui/{r['uid']} (handle {domain['handle']}) was created by loginwindow[{domain['creator']}], " \
            f"which is gone; loginwindow{r['loginwindow']} runs"
    pending = [p for p in r['pending'] if p in r['loginwindow']]
    if pending:
        return 'hung', f'{stale}; launchd: loginwindow/{pending[-1]} {PENDING_LINE}'
    if r['console_sessions'] and domain['handle'] not in r['console_sessions']:
        return 'hung', f"{stale}; console session {r['console_sessions']} is not the domain's"
    return 'unclear', f'{stale}, but neither the launchd pending line nor a console session mismatch confirms it'


def session_recover(timeout=60):
    password = (access()['sudo_password'] + '\n').encode()
    # The login user's uid, asked of the Surface as the access-file user: /dev/console may belong to root while a login hangs.
    answer = ssh_run('id -u', timeout=30).stdout.decode(errors='replace').strip()
    if not answer.isdigit() or int(answer) == 0:
        die(f'`id -u` over ssh answered {answer!r}, not a login user uid')
    uid = int(answer)

    def read():
        result = ssh_run(f"sudo -S -p '' sh -c {shlex.quote(session_commands(uid))}", data=password, timeout=120)
        return session_readings(result.stdout.decode(errors='replace'), uid)

    def show(r):
        state, reason = session_state(r)
        print(f"{state}: {reason}\n  console user {r['console_user']}, sessions {r['console_sessions']}, "
              f"WindowServer {r['windowserver']}, loginwindow {r['loginwindow']}")
        return state

    before = read()
    if show(before) != 'hung':
        print('no bootout')
        return
    result = ssh_run(f"sudo -S -p '' launchctl bootout gui/{uid}", data=password, timeout=60)
    print(f'launchctl bootout gui/{uid}: rc={result.returncode}',
          result.stderr.decode(errors='replace').strip())
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        time.sleep(3)
        after = read()
        if after['domain'] and after['domain']['handle'] != before['domain']['handle'] \
                and session_state(after)[0] == 'healthy':
            show(after)
            print(f'new session for {uid} came up')
            return
    show(read())
    die(f'no new gui/{uid} session within {timeout} s')


def _add_access_commands(sub):
    sub.add_parser('install-helper')
    sub.add_parser('status')
    sub.add_parser('boot-check')
    lease = sub.add_parser('lease')
    lease.add_argument('action', choices=('show', 'take', 'release'))
    lease.add_argument('holder', nargs='?')
    lease.add_argument('--note', default='')


def _add_kit_commands(sub):
    sub.add_parser('pull').add_argument('dest')
    inst = sub.add_parser('install')
    inst.add_argument('kit')
    inst.add_argument('--reboot', action='store_true')
    inst.add_argument('--esp', choices=tuple(ROLES), help='the ESP to write, by role (default: the booted one)')
    inst.add_argument('--identity-change', action='store_true',
                      help='allow a config whose PlatformInfo identity differs from the ESP\'s (tools/identity.py kit)')
    inst.add_argument('--while-armed', action='store_true',
                      help='allow a hibernation-run kit (HibernateMode NVRAM, HibernationFixup) while hibernation is armed (#681)')
    esp_cmd = sub.add_parser('esp')
    esp_cmd.add_argument('action', choices=('seed',))
    esp_cmd.add_argument('--esp', dest='guid', required=True, help='partition GUID of the empty ESP')
    esp_cmd.add_argument('--dry-run', action='store_true', help='print what would be written; write nothing')
    esp_cmd.add_argument('--lease-holder', help='the lane holding the lease (needed to write)')
    esp_cmd.add_argument('--identity-change', action='store_true',
                         help='allow seeding over an ESP whose config carries another PlatformInfo identity')
    esp_cmd.add_argument('--while-armed', action='store_true',
                         help='allow a hibernation-run kit (HibernateMode NVRAM, HibernationFixup) while hibernation is armed (#681)')
    restore = sub.add_parser('restore')
    restore.add_argument('--reboot', action='store_true')
    restore.add_argument('--identity-change', action='store_true',
                         help='allow a baseline whose PlatformInfo identity differs from the ESP\'s')
    restore.add_argument('--while-armed', action='store_true',
                         help='allow a hibernation-run kit (HibernateMode NVRAM, HibernationFixup) while hibernation is armed (#681)')
    sub.add_parser('promote').add_argument('kit')


def _add_cleanup_commands(sub):
    pr = sub.add_parser('prune')
    pr.add_argument('--kit', action='append', default=[], help='also keep the kexts this kit enables')
    pr.add_argument('--backups', type=int, default=3)
    pr.add_argument('--unnamed-kexts', action='store_true',
                    help='keep only the kexts a config.plist on the ESP names (EFI/OC, backups kept, replaced-N, fallbacks)')
    pr.add_argument('--dry-run', action='store_true', help='list what would be deleted; change nothing')
    cr = sub.add_parser('clean-run')
    cr.add_argument('folder', help='the run folder under private/')


def _add_boot_commands(sub):
    fb = sub.add_parser('fallbacks')
    fb.add_argument('action', nargs='?', choices=('list', 'setup', 'rotate', 'fix-opencore'), default='list')
    fb.add_argument('--dry-run', action='store_true')
    fb.add_argument('--lease-holder')
    ba = sub.add_parser('boot-args')
    ba.add_argument('value')
    ba.add_argument('--exact', action='store_true',
                    help='set VALUE as given, without the everyday tokens')
    ba.add_argument('--run', action='store_true',
                    help='VALUE is for a run, not the new everyday value: the live config keeps the everyday value, '
                         'which the next fallback applies; a later boot-args without --run sets the everyday value')
    ba.add_argument('--inert-ok', action='store_true',
                    help='allow a VALUE whose boot leaves xe stage 1 unstarted (bigsurfxe=1 without '
                         'bigsurf-accel-boot=1 and bigsurf-display=2)')
    sub.add_parser('session-recover')
    sub.add_parser('reboot').add_argument('--timeout', type=int, default=900,
                                          help='seconds to wait for the new boot to answer')
    sub.add_parser('wait').add_argument('--timeout', type=int, default=900)


def _add_diagnostic_commands(sub):
    sub.add_parser('collect').add_argument('dest')
    sub.add_parser('tdr-readiness')
    w2 = sub.add_parser('stall-window2')
    w2.add_argument('--seconds', type=int, default=STALL_WINDOW2_SECONDS)
    w2.add_argument('--output', required=True)


def _add_measured_boot_command(sub):
    mb = sub.add_parser('measured-boot')
    mb.add_argument('--boot-args-file', required=True)
    mb.add_argument('--tag', required=True)
    mb.add_argument('--out', required=True)
    mb.add_argument('--workload-cmd')
    mb.add_argument('--at-uptime', type=int, default=180)
    mb.add_argument('--hold-seconds', type=int, default=0)
    mb.add_argument('--lock-retries', type=int, default=1)
    mb.add_argument('--wait-timeout', type=int, default=900)
    mb.add_argument('--console-timeout', type=int, default=600)
    mb.add_argument('--quit-user-apps', action='store_true')
    mb.add_argument('--keep', action='append', default=[])
    mb.add_argument('--stall-first-launches', metavar='LEASE_HOLDER',
                    help='#705: one boot, first launches and same-window frame and recorder evidence')
    mb.add_argument('--observe-owner-launches', action='store_true',
                    help='with --stall-first-launches, observe the owner launching apps using physical input')
    mb.add_argument('--launch-window', type=int, metavar='SECONDS',
                    help='with --observe-owner-launches: observe the owner launches for this many seconds from login '
                         f'(default {OWNER_LAUNCH_WINDOW}); the first launch seen arms a second trace window '
                         '(--launch-trace-seconds) after the boot trace')
    mb.add_argument('--launch-trace-seconds', type=int, default=STALL_WINDOW2_SECONDS,
                    help='with --observe-owner-launches: seconds of the second (scheduler) trace window')
    mb.add_argument('--attended-picker', action='store_true',
                    help='the owner chooses macOS at the OpenCore picker: log a stale Boot0080 instead of refusing; '
                         'every other guard stays')
    mb.add_argument('--stall-boot', action='store_true',
                   help='#705: add the at-boot kdebug trace (trace=/trace_typefilter=) to the boot-args and, after '
                        'the workload/hold, collect it as EARLY/early.ktrace with the stall recorder\'s files; one '
                        'reboot, no extra boot')
    mb.add_argument('--stall-trace-events', type=int, default=500000,
                   help=f'--stall-boot: kdebug events kept from boot (default 500000, {STALL_TRACE_MIN}..{STALL_TRACE_MAX})')
    mb.add_argument('--stall-trace-filter', default=STALL_TRACE_FILTER,
                   help='--stall-boot: kdebug class/subclass filter (default %(default)s)')
    mb.add_argument('--stall-collect-timeout', type=int, default=60,
                   help='--stall-boot: ktrace dump -T seconds (default 60)')
    mb.add_argument('--stall-window2', choices=('after-window1', 'deferred', 'off'), default='after-window1',
                   help='--stall-boot: arm the scheduler window after window 1 (default), leave it to the '
                        'stall-window2 subcommand, or never')
    mb.add_argument('--stall-window2-seconds', type=int, default=STALL_WINDOW2_SECONDS,
                   help='--stall-boot: seconds window 2 is armed (default %(default)s)')
    mb.add_argument('--stall-collect-at', type=int,
                   help='--stall-boot: collect and end the boot trace at this uptime, before the workload gate '
                        '(e.g. 300 with --at-uptime 378); without it the collection runs after the workload/hold')


def _add_power_commands(sub):
    idle = sub.add_parser('balanced-idle')
    idle.add_argument('--lease-holder', required=True)
    idle.add_argument('--out', required=True)
    hb = sub.add_parser('hibernate')
    hb.add_argument('action', choices=('status', 'arm', 'disarm'))
    hb.add_argument('--image-file', default=HIBERNATE_IMAGE,
                    help=f'arm: the sleepimage path (default {HIBERNATE_IMAGE}, the internal SURFACE container)')


def _add_tunnel_and_script_commands(sub):
    tn = sub.add_parser('tunnel')
    tn.add_argument('--connect', action='store_true')
    tn.add_argument('--clear-cmos-f3', action='store_true')
    tn.add_argument('--set-cmos-f4', action='store_true')
    tn.add_argument('--restore-cmos-f4', type=lambda v: int(v, 0), metavar='VALUE')
    rs = sub.add_parser('root-script')
    rs.add_argument('file')
    rs.add_argument('--timeout', type=int)
    rs.add_argument('--no-receipt', action='store_true')


def _add_audio_commands(sub):
    sub.add_parser('audio-tone').add_argument('--owner-present', action='store_true')
    sub.add_parser('audio-ps0').add_argument('--owner-present', action='store_true')
    p = sub.add_parser('audio-fault')
    p.add_argument('action', choices=['clear'])
    p.add_argument('--owner-present', action='store_true')
    p = sub.add_parser('audio-ceiling')
    p.add_argument('action', choices=['show', 'raise', 'lower'])
    p.add_argument('--owner-present', action='store_true')
    mode = p.add_mutually_exclusive_group()
    mode.add_argument('--units', type=int, default=AUDIO_MAX_UNITS)
    mode.add_argument('--target', type=int)
    p.add_argument('--from-level', type=int)
    p.add_argument('--level', type=int, default=0)


def _add_run_record_commands(sub):
    sub.add_parser('run-status').add_argument('run')
    hr = sub.add_parser('helper-receipt')
    hr.add_argument('file')
    hr.add_argument('--host-run-log', required=True)
    hr.add_argument('--no-device-commands', action='store_true')


def main():
    # Registration order sets the command list in usage and error messages.
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    _add_access_commands(sub)
    _add_kit_commands(sub)
    _add_cleanup_commands(sub)
    _add_boot_commands(sub)
    _add_diagnostic_commands(sub)
    _add_measured_boot_command(sub)
    _add_power_commands(sub)
    _add_tunnel_and_script_commands(sub)
    _add_audio_commands(sub)
    _add_run_record_commands(sub)
    args = parser.parse_args()

    if args.command == 'stall-window2':
        receipt = stall_window2_fetch(args.output, args.seconds)
        print(json.dumps(receipt, indent=2, sort_keys=True))
        # The receipt is the record either way; the exit status is the verdict. A refused window (no window 1),
        # a window that armed but left no trace, and a failed `ktrace remove` (the buffer not freed) are failures.
        if receipt.get('refused') or not receipt.get('window2_ok') or receipt.get('remove_rc') != 0:
            sys.exit(1)
    elif args.command == 'tdr-readiness':
        print(json.dumps(tdr_readiness(), indent=2, sort_keys=True))
    elif args.command == 'install-helper':
        install_helper()
    elif args.command == 'status':
        status()
    elif args.command == 'boot-check':
        ok, message = read_boot_check()
        print(message)
        sys.exit(0 if ok else 1)
    elif args.command == 'lease':
        current = read_lease()
        if args.action == 'show':
            print(current)
        elif args.action == 'take':
            if not args.holder:
                die('lease take needs a holder (lane or agent name)')
            if current and current['holder'] != args.holder:
                die(f"held by {current['holder']} since {current['since']}")
            data = json.dumps({'holder': args.holder, 'since': datetime.datetime.now().isoformat(timespec='seconds'),
                               'note': args.note})
            ssh(f'cat > {LEASE}', data=data.encode())
            print('lease taken by', args.holder)
        else:
            if current and args.holder != current['holder']:
                die(f"held by {current['holder']}; only the holder releases it")
            ssh(f'rm -f {LEASE}')
            print('lease released')
    elif args.command == 'pull':
        print(pull_esp(args.dest))
    elif args.command == 'install':
        install(args.kit, args.reboot, esp_role_wanted=args.esp, identity_change=args.identity_change,
                while_armed=args.while_armed)
    elif args.command == 'esp':
        esp_seed(args.guid, args.dry_run, args.lease_holder, args.identity_change, args.while_armed)
    elif args.command == 'restore':
        current = read_lease()
        if not current:
            die('take the lease before restoring the baseline')
        install(BASELINE, args.reboot, current['holder'], identity_change=args.identity_change,
                while_armed=args.while_armed)
    elif args.command == 'promote':
        kit = pathlib.Path(args.kit)
        load_kit(kit)
        if BASELINE.exists():
            shutil.move(str(BASELINE), str(BASELINE.parent / f'baseline-retired-{stamp()}'))
        shutil.copytree(kit, BASELINE)
        print(f'{kit} is now the baseline')
    elif args.command == 'prune':
        prune(args.kit, args.backups, unnamed_kexts=args.unnamed_kexts, dry_run=args.dry_run)
    elif args.command == 'clean-run':
        files, size = clean_run(args.folder)
        print(f'clean-run: removed {files} files, {size / 1e6:.1f} MB')
    elif args.command == 'fallbacks':
        if args.action == 'rotate':
            rotate_only()
        elif args.action == 'fix-opencore':
            print('\n'.join(fix_fallback_opencore(args.dry_run, args.lease_holder)))
        else:
            fallbacks(args.action == 'setup', args.dry_run)
    elif args.command == 'boot-args':
        if not read_lease():
            die('take the lease before changing boot-args')
        set_boot_args(args.value, args.exact, args.run, args.inert_ok)
    elif args.command == 'session-recover':
        session_recover()
    elif args.command == 'reboot':
        print(f'reboot requested (session {request_reboot()}); waiting for a new boot')
        wait(args.timeout)
    elif args.command == 'wait':
        wait(args.timeout)
    elif args.command == 'collect':
        collect(args.dest)
    elif args.command == 'measured-boot':
        if on_device():
            die('measured-boot reboots the Surface and reads the new boot from outside; run it from the '
                'development Mac (docs/on-device.md)')
        value = pathlib.Path(args.boot_args_file).read_text().strip()
        stall = None
        if args.launch_window and not args.observe_owner_launches:
            die('--launch-window requires --observe-owner-launches')
        if args.observe_owner_launches and not args.stall_first_launches:
            die('--observe-owner-launches requires --stall-first-launches')
        if args.stall_first_launches:
            if args.workload_cmd or args.hold_seconds or args.quit_user_apps or args.stall_boot:
                die('--stall-first-launches owns the boot trace and launch sequence; run it on its own')
            out = pathlib.Path(args.out)
            if out.exists() and (not out.is_dir() or any(out.iterdir())):
                die('--stall-first-launches requires a fresh output directory')
            owned = {'bigsurf-stall-observe-boot': 1, 'bigsurf-present-trace': 1,
                     'bigsurf-present-trace-after': 0, 'bigsurf-present-trace-for': STALL_FIRST_LAUNCH_END - 3}
            value = ' '.join([arg for arg in value.split() if arg.split('=', 1)[0] not in owned]
                             + [f'{key}={val}' for key, val in owned.items()])
            value, error = stall_boot_args(value, STALL_FIRST_LAUNCH_EVENTS, STALL_FIRST_LAUNCH_FILTER)
            if error:
                die(f'--stall-first-launches: {error}')
            summary = measured_boot(value, args.tag, args.out, lock_retries=0,
                                    wait_timeout=args.wait_timeout, console_timeout=args.console_timeout,
                                    stall=(STALL_FIRST_LAUNCH_FILTER, args.stall_collect_timeout),
                                    stall_at=STALL_FIRST_LAUNCH_END + 1, stall_window2='off',
                                    first_launch_holder=args.stall_first_launches,
                                    observe_owner_launches=args.observe_owner_launches,
                                    launch_window=((args.launch_window or OWNER_LAUNCH_WINDOW)
                                                   if args.observe_owner_launches else None),
                                    launch_trace_seconds=args.launch_trace_seconds,
                                    attended_picker=args.attended_picker)
            sys.exit(summary['rc'])
        if args.stall_boot:
            value, error = stall_boot_args(value, args.stall_trace_events, args.stall_trace_filter)
            if error:
                die(f'--stall-boot: {error}')
            stall = (args.stall_trace_filter, args.stall_collect_timeout)
        summary = measured_boot(value, args.tag, args.out, args.workload_cmd, args.at_uptime,
                                args.hold_seconds, args.lock_retries, args.wait_timeout, args.console_timeout,
                                args.keep if args.quit_user_apps else None, stall, args.stall_collect_at,
                                args.stall_window2, args.stall_window2_seconds,
                                attended_picker=args.attended_picker)
        sys.exit(summary['rc'])
    elif args.command == 'balanced-idle':
        sys.exit(balanced_idle(args.lease_holder, args.out))
    elif args.command == 'hibernate':
        hibernate_command(args.action, args.image_file)
    elif args.command == 'tunnel':
        if args.set_cmos_f4 and args.restore_cmos_f4 is not None:
            die('tunnel: --set-cmos-f4 or --restore-cmos-f4, not both')
        sys.exit(tunnel_command(args.connect, args.clear_cmos_f3, args.set_cmos_f4, args.restore_cmos_f4))
    elif args.command == 'root-script':
        sys.exit(root_script(args.file, args.timeout, args.no_receipt))
    elif args.command == 'audio-tone':
        sys.exit(audio_tone(args.owner_present))
    elif args.command == 'audio-ps0':
        sys.exit(audio_ps0(args.owner_present))
    elif args.command == 'audio-fault':
        sys.exit(audio_fault(args.action, args.owner_present))
    elif args.command == 'audio-ceiling':
        sys.exit(audio_ceiling(args.action, args.owner_present, args.units, args.level, args.from_level, args.target))
    elif args.command == 'run-status':
        run_status(args.run)
    elif args.command == 'helper-receipt':
        sys.exit(helper_receipt(args.file, args.host_run_log, args.no_device_commands))


if __name__ == '__main__':
    main()
