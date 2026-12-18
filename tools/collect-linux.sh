#!/usr/bin/env bash
# Read-only Linux hardware evidence collector. Run as root with one new output directory.
# Every item is attempted; missing sources are recorded, never fatal. The output gets
# manifest.txt, SHA256SUMS (every file) and summary.txt (paste back); the end of the run
# lists REQUIRED items that are missing and what to do before leaving Linux.
# The display-specific capture is tools/collect-display-linux.py (#42).
set -u
umask 077

usage() {
  printf 'Usage: sudo %s OUTPUT_DIR\n' "${0##*/}" >&2
  printf 'OUTPUT_DIR must not already exist. Raw logs and ACPI tables may contain identifiers; keep them private.\n' >&2
}

if [[ $# -ne 1 ]]; then
  usage
  exit 2
fi
if [[ $(uname -s 2>/dev/null || :) != Linux ]]; then
  printf 'Error: this collector requires Linux. Boot a Linux live USB and run it there.\n' >&2
  exit 2
fi
if [[ ${EUID:-$(id -u)} -ne 0 ]]; then
  printf 'Error: root is required to read all hardware evidence. Re-run with sudo.\n' >&2
  exit 2
fi

OUT=$1
if [[ -e "$OUT" || -L "$OUT" ]]; then
  printf 'Error: output path already exists: %s\n' "$OUT" >&2
  exit 2
fi
if ! mkdir -m 700 -- "$OUT"; then
  printf 'Error: could not create output directory: %s\n' "$OUT" >&2
  exit 2
fi

MANIFEST=$OUT/manifest.txt
if ! : > "$MANIFEST"; then
  printf 'Error: could not initialize manifest in %s\n' "$OUT" >&2
  exit 1
fi
INCOMPLETE=0
WRITE_ERROR=0
REQUIRED_MISSING=()

# need ITEM REMEDY: record a missing REQUIRED item with the action that fixes it.
need() {
  REQUIRED_MISSING+=("$1 -> $2")
  INCOMPLETE=1
}

record() {
  if ! printf '%s\n' "$*" >> "$MANIFEST"; then
    printf 'Error: could not write manifest in %s\n' "$OUT" >&2
    WRITE_ERROR=1
  fi
}

record "Timestamp UTC: $(date -u '+%Y-%m-%dT%H:%M:%SZ' 2>/dev/null || printf unknown)"
if [[ -d /sys/firmware/efi ]]; then
  record 'UEFI: present (/sys/firmware/efi exists)'
else
  record 'UEFI: not exposed (/sys/firmware/efi absent)'
fi

capture() {
  local name=$1 file=$2 required=$3
  shift 3
  if ! command -v "$1" >/dev/null 2>&1; then
    record "MISSING: $name (command $1 not installed)"
    [[ $required == yes ]] && need "$name" "install the package that provides $1 and rerun"
    return
  fi
  if "$@" > "$OUT/$file" 2>&1; then
    record "OK: $name -> $file"
  else
    local status=$?
    record "FAILED: $name (exit $status) -> $file"
    [[ $required == yes ]] && need "$name" "command failed with exit $status; see $file"
  fi
}

# copy_file NAME SOURCE DEST REQUIRED [REMEDY]: copy one kernel-exposed file, or record it absent.
copy_file() {
  local name=$1 src=$2 dest=$3 required=$4 remedy=${5:-rerun as root}
  if [[ -r $src ]] && cat -- "$src" > "$OUT/$dest" 2>/dev/null; then
    record "OK: $name -> $dest"
  else
    record "ABSENT: $name (tried $src)"
    [[ $required == yes ]] && need "$name" "$remedy"
  fi
}

capture uname uname.txt no uname -a
capture os-release os-release.txt no cat /etc/os-release
capture lscpu lscpu.txt yes lscpu
capture proc-cpuinfo proc-cpuinfo.txt yes cat /proc/cpuinfo
capture lspci-nnk lspci-nnk.txt yes lspci -nnk
capture lspci-verbose lspci-vv.txt yes lspci -vv
capture lsusb lsusb.txt no lsusb
capture lsusb-tree lsusb-tree.txt no lsusb -t
capture lsblk lsblk.txt no lsblk -o NAME,KNAME,TYPE,SIZE,RO,RM,TRAN,FSTYPE,MOUNTPOINTS,MODEL,VENDOR
capture dmesg dmesg.txt yes dmesg
capture journal-kernel journal-kernel.txt no journalctl -k -b 0 --no-pager -o short-monotonic
capture lspci-gpu lspci-gpu.txt no lspci -vvnn -xxx -s 00:02.0
capture iomem proc-iomem.txt no cat /proc/iomem
capture framebuffer proc-fb.txt no cat /proc/fb
capture efibootmgr efibootmgr.txt no efibootmgr -v
capture cpuid cpuid.txt no cpuid -1 -r
capture mokutil mokutil.txt no mokutil --sb-state

mkdir -p -- "$OUT/kernel" "$OUT/firmware-files"
copy_file cmdline /proc/cmdline kernel/cmdline.txt yes
copy_file osrelease /proc/sys/kernel/osrelease kernel/osrelease.txt yes
copy_file lockdown /sys/kernel/security/lockdown kernel/lockdown.txt no
copy_file drm.debug /sys/module/drm/parameters/debug kernel/drm.debug.txt no
DRM_DEBUG=$(grep -o 'drm\.debug=[^ ]*' "$OUT/kernel/cmdline.txt" 2>/dev/null | head -n 1 | cut -d= -f2)
if [[ $DRM_DEBUG =~ ^(0[xX][0-9a-fA-F]+|[0-9]+)$ ]] && (( (DRM_DEBUG & 6) == 6 )); then
  record 'OK: drm.debug set on the boot command line'
else
  record 'MISSING: drm.debug=0x1e not on the boot command line'
  need 'drm.debug at boot' 'reboot Linux with drm.debug=0x1e log_buf_len=16M appended to the kernel command line (GRUB: press e), then redo every step'
fi
if grep -q '\[none\]' "$OUT/kernel/lockdown.txt" 2>/dev/null || [[ ! -e /sys/kernel/security/lockdown ]]; then
  record 'OK: kernel lockdown off'
else
  record "WARNING: kernel lockdown $(cat -- "$OUT/kernel/lockdown.txt" 2>/dev/null)"
  need 'kernel lockdown off' 'disable Secure Boot in the Surface UEFI and boot Linux again (lockdown blocks intel_reg and some debugfs files)'
fi
# Display/GPU firmware Linux could load: names, sizes and hashes only.
if command -v sha256sum >/dev/null 2>&1; then
  find -P /lib/firmware/i915 /lib/firmware/xe -maxdepth 1 -type f \( -name '*lnl*' -o -name '*xe2lpd*' \) \
    -exec sha256sum -- {} + > "$OUT/firmware-files/lib-firmware.txt" 2>/dev/null
  record 'OK: firmware file list -> firmware-files/lib-firmware.txt'
else
  record 'MISSING: sha256sum (firmware file list skipped)'
fi

# Only selected DMI fields: deliberately omit serial numbers, UUIDs, and full dmidecode.
if ! mkdir -p -- "$OUT/dmi" "$OUT/framebuffer"; then
  record 'FAILED: create DMI/framebuffer destination directories'
  INCOMPLETE=1
fi
for field in sys_vendor product_name product_version board_name board_version bios_vendor bios_version bios_date; do
  if [[ -r /sys/class/dmi/id/$field ]]; then
    if ! cat -- "/sys/class/dmi/id/$field" > "$OUT/dmi/$field.txt" 2>&1; then
      record "FAILED: DMI $field"
      INCOMPLETE=1
    fi
  else
    record "MISSING: DMI $field"
  fi
done

for node in /sys/class/graphics/fb*; do
  [[ -e $node ]] || continue
  fb=${node##*/}
  mkdir -p -- "$OUT/framebuffer/$fb"
  for field in name virtual_size bits_per_pixel stride; do
    if [[ -r $node/$field ]]; then
      cat -- "$node/$field" > "$OUT/framebuffer/$fb/$field.txt" 2>/dev/null || record "FAILED: framebuffer $fb/$field"
    fi
  done
done

# Sysfs class entries are kernel-managed symlinks; read their exposed connector properties.
if ! mkdir -p -- "$OUT/drm"; then
  record 'FAILED: create DRM destination directory'
  INCOMPLETE=1
fi
if [[ -d /sys/class/drm ]]; then
  for node in /sys/class/drm/*; do
    [[ -d $node ]] || continue
    rel=${node##*/}
    if ! mkdir -p -- "$OUT/drm/$rel"; then
      record "FAILED: create DRM destination for $rel"
      INCOMPLETE=1
      continue
    fi
    for field in status modes enabled dpms; do
      if [[ -r $node/$field && -f $node/$field ]]; then
        cat -- "$node/$field" > "$OUT/drm/$rel/$field.txt" 2>/dev/null || record "FAILED: DRM $rel/$field"
      fi
    done
    if [[ -r $node/edid && -f $node/edid ]]; then
      cat -- "$node/edid" > "$OUT/drm/$rel/edid.bin" 2>/dev/null || record "FAILED: DRM EDID $rel"
    fi
  done
  record 'OK: DRM connector properties scanned'
else
  record 'MISSING: /sys/class/drm'
fi

# Copy regular ACPI table files only; find does not follow symlinked directories.
ACPI_COUNT=0
if [[ -d /sys/firmware/acpi/tables ]]; then
  if ! mkdir -p -- "$OUT/acpi"; then
    record 'FAILED: create ACPI destination directory'
    INCOMPLETE=1
  fi
  while IFS= read -r -d '' table; do
    rel=${table#/sys/firmware/acpi/tables/}
    # MSDM contains the Windows OEM product key and is unnecessary for bring-up.
    if [[ ${table##*/} == MSDM* ]]; then
      record "SKIPPED: ACPI licensing table $rel"
      continue
    fi
    if ! mkdir -p -- "$OUT/acpi/$(dirname -- "$rel")"; then
      record "FAILED: create ACPI destination for $rel"
      INCOMPLETE=1
      continue
    fi
    if cat -- "$table" > "$OUT/acpi/$rel" 2>/dev/null; then
      ((ACPI_COUNT += 1))
    else
      record "FAILED: ACPI table $rel"
      INCOMPLETE=1
    fi
  done < <(find -P /sys/firmware/acpi/tables -type f -print0 2>/dev/null)
else
  record 'MISSING: /sys/firmware/acpi/tables'
fi
if (( ACPI_COUNT == 0 )); then
  record 'INCOMPLETE: no ACPI table files collected'
  INCOMPLETE=1
fi
for required_table in DSDT FACP APIC; do
  if [[ -s $OUT/acpi/$required_table ]]; then
    record "OK: required ACPI table $required_table collected"
  else
    record "INCOMPLETE: required ACPI table $required_table missing or empty"
    need "ACPI $required_table" 'rerun as root; /sys/firmware/acpi/tables must be readable'
  fi
done
if (( ACPI_COUNT > 0 )); then
  record "OK: collected $ACPI_COUNT ACPI table file(s), including dynamic tables when exposed"
fi
# #45: the brightness methods live in the graphics SSDT (OEM table ID IgfxSsdt).
IGFX=$(grep -l -a 'IgfxSsdt' "$OUT"/acpi/SSDT* 2>/dev/null | sed 's|.*/||' | tr '\n' ' ')
if [[ -n $IGFX ]]; then
  record "OK: graphics SSDT (IgfxSsdt): $IGFX"
else
  record 'ABSENT: no SSDT with OEM table ID IgfxSsdt'
fi

SUMMARY=$OUT/summary.txt
{
  printf 'BigSurf Linux inventory summary\n'
  sed -n '1,2p' "$MANIFEST"
  printf 'kernel=%s\n' "$(cat -- "$OUT/kernel/osrelease.txt" 2>/dev/null)"
  printf 'cmdline=%s\n' "$(cat -- "$OUT/kernel/cmdline.txt" 2>/dev/null)"
  grep -E '^(MISSING|FAILED|ABSENT|WARNING|INCOMPLETE|OK: graphics|OK: drm|OK: collected)' "$MANIFEST"
  if (( ${#REQUIRED_MISSING[@]} )); then
    printf 'REQUIRED items missing (%d):\n' "${#REQUIRED_MISSING[@]}"
    printf '  - %s\n' "${REQUIRED_MISSING[@]}"
  elif (( INCOMPLETE )); then
    printf 'Incomplete: see FAILED/INCOMPLETE lines above and manifest.txt.\n'
  else
    printf 'All required items captured.\n'
  fi
} > "$SUMMARY" 2>/dev/null || record 'FAILED: write summary.txt'

if (( INCOMPLETE )); then
  record 'RESULT: incomplete; review missing/failed essentials above'
else
  record 'RESULT: essential collection complete'
fi
# Hash every file last, so SHA256SUMS covers manifest.txt and summary.txt.
if command -v sha256sum >/dev/null 2>&1; then
  (cd -- "$OUT" && find . -type f ! -name SHA256SUMS -print0 | sort -z | xargs -0 sha256sum --) \
    > "$OUT/SHA256SUMS" 2>/dev/null || printf 'Warning: SHA256SUMS incomplete\n' >&2
else
  printf 'Warning: sha256sum not installed; SHA256SUMS not written\n' >&2
fi

if (( INCOMPLETE )); then
  (( WRITE_ERROR == 0 )) || exit 1
  printf 'Collection saved to %s, but essential evidence is incomplete. See summary.txt.\n' "$OUT" >&2
  if (( ${#REQUIRED_MISSING[@]} )); then
    printf 'REQUIRED items missing - fix before leaving Linux:\n' >&2
    printf '  - %s\n' "${REQUIRED_MISSING[@]}" >&2
  fi
  exit 1
fi
if (( WRITE_ERROR )); then
  printf 'Error: collection could not be fully recorded in manifest.txt\n' >&2
  exit 1
fi
printf 'Collection saved to %s. Raw logs and ACPI tables may contain identifiers; keep them private.\n' "$OUT"
