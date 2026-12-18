#!/usr/bin/env bash
# Read-only radio evidence capture. No scans, resets, rfkill changes or firmware writes.
set -eu
umask 077
if [[ $# != 1 || $(uname -s) != Linux || $EUID != 0 ]]; then
    echo "Usage on Linux: sudo $0 NEW_OUTPUT_DIRECTORY" >&2
    exit 2
fi
out=$1
if [[ -e $out || -L $out ]]; then echo 'Output already exists' >&2; exit 2; fi
mkdir -m 700 -- "$out"
capture() {
    local name=$1
    shift
    if ! command -v "$1" >/dev/null; then
        printf 'MISSING %s\n' "$1" >> "$out/manifest.txt"
    elif "$@" > "$out/$name.txt" 2>&1; then
        printf 'OK %s\n' "$name" >> "$out/manifest.txt"
    else
        printf 'FAILED %s\n' "$name" >> "$out/manifest.txt"
    fi
}
capture uname uname -a
capture pci lspci -nnk
capture wifi-pci lspci -s 00:14.3 -vvnn
capture bluetooth-pci lspci -s 00:14.7 -vvnn
capture dmesg dmesg
capture rfkill rfkill list
capture wifi-dev iw dev
capture wifi-capabilities iw phy
capture bluetooth btmgmt info
capture usb lsusb -t
capture date date -u
for dev in 0000:00:14.3 0000:00:14.7; do
    mkdir -- "$out/$dev"
    for attr in vendor device subsystem_vendor subsystem_device revision irq resource; do
        if [[ -r /sys/bus/pci/devices/$dev/$attr ]]; then
            cat "/sys/bus/pci/devices/$dev/$attr" > "$out/$dev/$attr.txt"
        fi
    done
done
printf 'Raw logs include identifiers. Keep this directory private.\n'
