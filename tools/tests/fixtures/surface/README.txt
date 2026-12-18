Surface command output for host runs of helpers (tools/surface_doubles.py replays it)

NAME.txt is what the command in NAME.cmd printed on the Surface (macOS build 25G241); NAME.cmd holds the exact
remote command and a "# ..." note. For a piped command the double stands for the part before the pipe and prints
the piped result. Captured 2026-11-21 over ssh with passive non-root reads, each command run once.

  pmset-g-sched           0 bytes, exit 0: no scheduled power events
  pmset-g-sched-wake      the same command with one wake scheduled (root-script output of the hibernation run R4,
                          2026-11-21): macOS 26 prints the owner quoted, by 'bigsurf-h'
  pmset-g, pmset-g-custom
  ioreg-xe-display        ioreg -a -r -c BigSurfXe: the display keys (edid-slot1, drrs-*) sit on class BigSurfXe;
                          this boot has no class BigSurfXeDisplay
  ioreg-framebuffer       class BigSurfIntelFramebuffer
  ioreg-head-framebuffer  class BigSurfHeadFramebuffer
  ioreg-root-locked       ioreg -n Root -d1 -a: holds IOConsoleUsers
  setmode-displays        two displays, builtin 1440x960 and external 2560x1440
  sysctl-bigsurfxe, nvram-boot-args
  launchctl-print-gui     first 60 lines
  log-loginwindow-lock    last 40 lines of 30 minutes. Over ssh the remote shell is zsh and `log` is a zsh builtin
                          there ("zsh:log:1: too many arguments"), so the command is /usr/bin/log

  tb-sysctl-bigsurftb, tb-ioreg-thunderbolt, tb-ioreg-usb, tb-log-ph01
                          captured 2026-11-29 for #1057 with an iPad on the USB-C port and BigSurfThunderbolt
                          as of 0584588f: the driver's last result, its registry keys, the IOUSB plane, and the
                          kernel's PH01 and BigSurfThunderbolt lines of 20 minutes without one (the header alone).
                          Nothing in them needed scrubbing.

  1073-*                  captured 2026-12-10 for #1073/#1074/#58 (the run 1073 helpers) in the boot before
                          BigSurfAMFI, the 4f2d9034 Wi-Fi and the #1074 audio kext loaded: the BigSurf
                          dictionaries on the registry root (no BigSurfAMFI yet), the accelerator's
                          IOUserClientCreator lines, the Wi-Fi Stage/Firmware*/DmaRx*/RecoveryState lines (Wi-Fi
                          down), the audio driver subtree (fault latched), kern.boottime, the kernel's
                          "restricted entitlements" lines since boot (the header alone), tccd's "prompt policy is
                          Deny" lines since boot, and launchctl procinfo of bigsurf-switch2 (root; it refuses
                          otherwise). Piped ones hold the piped result.

Scrubbed, with placeholders of the same shape:
  ioreg-root-locked       IOConsoleUsers CGSSessionUniqueSessionUUID -> 00000000-0000-0000-0000-000000000000,
                          kCGSSessionUserNameKey -> "user", kCGSessionLongUserNameKey -> "User"
  ioreg-xe-display        edid-slot1 (external monitor): serial bytes 12-15 set to 0 and the block-0 checksum
                          recomputed, so the EDID still validates
  setmode-displays        both "serial 0x..." values -> zeros of the same width
  launchctl-print-gui     com.apple.neagent.<UUID> -> zeros
  log-loginwindow-lock    the account name in /Users/<name> and "user = <name>" -> user
  1073-launchctl-procinfo-switch2  the process's unique identifier uuid -> zeros
No capture holds IOPlatformSerialNumber, IOPlatformUUID, a MAC address or a password. The
ACCF0000-0000-0000-0000-000a2789904e keys are Apple's IOAccelerator2D plug-in type UUID.

To add one: capture the command once on the Surface (a passive read, in a run that happens anyway), scrub
identifiers the same way, and commit NAME.txt with NAME.cmd. Never write a fixture's text by hand.
