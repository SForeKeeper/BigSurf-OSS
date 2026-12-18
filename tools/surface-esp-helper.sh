#!/bin/sh
# Root helper installed on the Surface as /usr/local/libexec/bigsurf-esp and
# allowed through sudoers without a password (see tools/surface.py install-helper).
# It only mounts/unmounts the ESP OpenCore booted from, sets boot-args and
# reboots. File writes into the mounted ESP happen as the calling user.
#
# The ESP (#651 M1): the GPT partition named by OpenCore's boot-path variable
# (ExposeSensitiveData bit 0). Without the variable: the one EFI partition on the
# disk that holds the root volume's physical store, and no partition on another disk
# is opened; only when that disk has no EFI partition or more than one, the one EFI
# partition that holds EFI/OC/OpenCore.efi, found by read-only probe mounts (two or
# more refused). An ESP that holds EFI/Microsoft (the Windows ESP) is never mounted
# read-write unless boot-path names it and mount-rw is given --shared-esp.
# --guid GUID names another ESP of ours (#654 M1): it is opened only when it is on a
# removable disk, carries the GPT name BSESP, or is the one boot-path names, and it is
# never mounted read-write when it holds EFI/Microsoft. EFI/BigSurf/role names an
# ESP's role (external, internal).
set -eu
PATH=/usr/bin:/bin:/usr/sbin:/sbin
MOUNT=/Volumes/BIGSURF-ESP
PROBE=/Volumes/BIGSURF-ESP-PROBE
BOOT_PATH=4D1FDA02-38C7-4A6A-9CC6-4BCCA8B30102:boot-path
EFI_TYPE=C12A7328-F81F-11D2-BA4B-00A0C93EC93B
OUR_NAME=BSESP

fail() { echo "bigsurf-esp: $*" >&2; exit 1; }

# info DEVICE KEY: one key of diskutil info -plist DEVICE, empty when either is missing.
info() {
	diskutil info -plist "$1" 2>/dev/null | plutil -extract "$2" raw -o - - 2>/dev/null || true
}

is_efi() {
	case "$(info "$1" Content)" in
		EFI|"$EFI_TYPE") return 0 ;;
	esac
	return 1
}

upper() { printf '%s' "$1" | tr '[:lower:]' '[:upper:]'; }

unmount_at() {
	# Spotlight or fseventsd can hold a fresh mount for a moment.
	tries=0
	while mount | grep -q " on $1 "; do
		tries=$((tries + 1))
		if [ $tries -gt 10 ]; then fail "$1 is still busy"; fi
		diskutil unmount "$1" >/dev/null 2>&1 || sleep 1
	done
	if [ -d "$1" ]; then rmdir "$1"; fi
}

# holds PART: the words "oc" (EFI/OC/OpenCore.efi), "ms" (EFI/Microsoft), "bs"
# (EFI/BigSurf) and "role=NAME" (EFI/BigSurf/role) for what PART holds, read through its
# mount point or a read-only probe mount.
holds() {
	at=$(info "$1" MountPoint)
	probe=
	if [ -z "$at" ]; then
		unmount_at "$PROBE"
		mkdir -p "$PROBE"
		mount_msdos -o rdonly,nobrowse "/dev/$1" "$PROBE" >/dev/null 2>&1 || { rmdir "$PROBE"; fail "cannot read $1"; }
		at=$PROBE probe=1
	fi
	words=
	if [ -f "$at/EFI/OC/OpenCore.efi" ]; then words="oc"; fi
	if [ -d "$at/EFI/Microsoft" ]; then words="$words ms"; fi
	if [ -d "$at/EFI/BigSurf" ]; then words="$words bs"; fi
	if [ -f "$at/EFI/BigSurf/role" ]; then
		r=$(head -n 1 "$at/EFI/BigSurf/role" | tr -cd 'a-z-')
		words="$words role=${r:-unreadable}"
	fi
	if [ -n "$probe" ]; then unmount_at "$PROBE"; fi
	printf '%s\n' "$words"
}

# booted: the partition boot-path names, empty when the variable is absent.
booted() {
	value=$(nvram "$BOOT_PATH" 2>/dev/null) || return 0
	guid=$(printf '%s\n' "$value" | sed -n 's/.*HD([0-9]*,GPT,\([0-9A-Fa-f-]\{36\}\),.*/\1/p' | head -n 1)
	[ -n "$guid" ] || fail "boot-path names no GPT partition: $value"
	part=$(info "$guid" DeviceIdentifier)
	[ -n "$part" ] || fail "boot-path names partition $guid, which no disk has"
	[ "$(upper "$(info "$part" DiskUUID)")" = "$(upper "$guid")" ] || fail "$part is not partition $guid"
	is_efi "$part" || fail "boot-path names $part, which is not an EFI partition ($(info "$part" Content))"
	printf '%s\n' "$part"
}

# role_of WORDS: the role in the words of holds, "none" without a role file.
role_of() {
	for w in $1; do case $w in role=*) printf '%s\n' "${w#role=}"; return ;; esac; done
	echo none
}

# gpt_name PART: the GPT partition name (the IOMedia object's name), empty when unnamed.
gpt_name() {
	ioreg -c IOMedia -r -d 1 2>/dev/null | awk -v want="\"BSD Name\" = \"$1\"" '
		index($0, "+-o ") == 1 { n = substr($0, 5); sub(/  <class.*/, "", n); sub(/@[0-9]+$/, "", n) }
		index($0, want) { print n; exit }'
}

all_parts() {
	diskutil list -plist | plutil -extract AllDisks xml1 -o - - | sed -n 's|.*<string>\(disk[0-9]*s[0-9]*\)</string>.*|\1|p'
}

# root_disk: the whole disk that holds the root volume's physical store, empty when unknown.
root_disk() {
	store=$(info / APFSPhysicalStores.0.APFSPhysicalStore)
	[ -n "$store" ] || store=$(info / DeviceIdentifier)
	printf '%s\n' "$store" | sed -n 's/^\(disk[0-9]*\)s[0-9]*$/\1/p'
}

# esp: "PART SOURCE", SOURCE boot-path, root-disk or only-candidate.
esp() {
	part=$(booted)
	if [ -n "$part" ]; then printf '%s boot-path\n' "$part"; return; fi
	disk=$(root_disk)
	if [ -n "$disk" ]; then
		on=
		for p in $(all_parts); do
			case $p in "$disk"s*) if is_efi "$p"; then on="$on $p"; fi ;; esac
		done
		set -- $on
		if [ $# -eq 1 ]; then
			h=$(holds "$1")
			case " $h " in
				*" oc "*) printf '%s root-disk\n' "$1"; return ;;
			esac
			fail "$1, the one EFI partition on the root volume's disk $disk, holds no EFI/OC/OpenCore.efi"
		fi
	fi
	found=
	for p in $(all_parts); do
		if is_efi "$p"; then
			h=$(holds "$p")
			case " $h " in *" oc "*) found="$found $p" ;; esac
		fi
	done
	set -- $found
	case $# in
		1) printf '%s only-candidate\n' "$1" ;;
		0) fail "no EFI partition holds EFI/OC/OpenCore.efi" ;;
		*) fail "EFI partitions$found all hold EFI/OC/OpenCore.efi and boot-path is absent (ExposeSensitiveData bit 0); refusing to choose one" ;;
	esac
}

# by_guid GUID: "PART guid" for the ESP the caller names. Refused before any mount
# unless the partition is on a removable disk, is named BSESP, or boot-path names it.
by_guid() {
	printf '%s\n' "$1" | grep -Eq '^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$' ||
		fail "not a partition GUID: $1"
	part=$(info "$1" DeviceIdentifier)
	[ -n "$part" ] || fail "no disk has partition $1"
	[ "$(upper "$(info "$part" DiskUUID)")" = "$(upper "$1")" ] || fail "$part is not partition $1"
	is_efi "$part" || fail "$part is not an EFI partition ($(info "$part" Content))"
	if [ "$(info "$part" Internal)" != false ] && [ "$(gpt_name "$part")" != "$OUR_NAME" ] && [ "$(booted)" != "$part" ]; then
		fail "$part is on an internal disk, is not named $OUR_NAME and did not boot; not opening it"
	fi
	printf '%s guid\n' "$part"
}

# pick: "PART SOURCE" for the --guid partition, else the ESP OpenCore booted from.
pick() {
	if [ -n "$guid" ]; then by_guid "$guid"; else esp; fi
}

verb=${1:-}
[ $# -gt 0 ] && shift
guid= shared=
while [ $# -gt 0 ]; do
	case "$verb $1" in
		"mount-rw --shared-esp") shared=1; shift ;;
		"mount-ro --guid"|"mount-rw --guid"|"resolve --guid"|"inspect --guid")
			[ $# -ge 2 ] || { echo "bigsurf-esp: --guid needs a partition GUID" >&2; exit 2; }
			guid=$2; shift 2 ;;
		"boot-args "*) [ $# -eq 1 ] || { echo "usage: bigsurf-esp boot-args VALUE" >&2; exit 2; }; value=$1; shift ;;
		*) echo "usage: bigsurf-esp device | resolve [--guid G] | inspect --guid G | mount-ro [--guid G] | mount-rw [--shared-esp] [--guid G] | unmount | boot-args VALUE | reboot" >&2; exit 2 ;;
	esac
done
if [ -n "$shared" ] && [ -n "$guid" ]; then echo "bigsurf-esp: --shared-esp does not go with --guid" >&2; exit 2; fi

case "$verb" in
	device) r=$(esp); set -- $r; printf '%s\n' "$1" ;;
	resolve)
		r=$(pick); set -- $r
		h=$(holds "$1")
		printf '%s %s %s %s\n' "$1" "$(info "$1" DiskUUID)" "$2" "$(role_of "$h")" ;;
	inspect)
		[ -n "$guid" ] || { echo "usage: bigsurf-esp inspect --guid G" >&2; exit 2; }
		r=$(by_guid "$guid"); set -- $r; part=$1
		h=$(holds "$part")
		b=$(esp); set -- $b
		printf 'part=%s name=%s booted=%s source=%s role=%s holds=%s\n' "$part" "$(gpt_name "$part" | tr ' ' '_')" \
			"$1" "$2" "$(role_of "$h")" "$(printf '%s' "$h" | tr ' ' '\n' | grep -v '^role=' | grep . | paste -sd , - || true)" ;;
	mount-ro|mount-rw)
		r=$(pick)
		set -- $r
		part=$1 source=$2
		if [ "$verb" = mount-rw ] || [ "$source" = guid ]; then
			h=$(holds "$part")
			case " $h " in
				*" ms "*)
					[ "$source" != guid ] || fail "$part holds EFI/Microsoft (the Windows ESP); refusing to mount it by GUID"
					if [ "$verb" = mount-rw ]; then
						[ "$source" = boot-path ] || fail "$part holds EFI/Microsoft (the Windows ESP) and boot-path does not name it; refusing to mount it read-write"
						[ -n "$shared" ] || fail "$part holds EFI/Microsoft (the Windows ESP); refusing to mount it read-write without --shared-esp"
					fi ;;
			esac
		fi
		unmount_at "$MOUNT"
		mkdir -p "$MOUNT"
		if [ "$verb" = mount-ro ]; then
			mount_msdos -o rdonly,nobrowse -u "${SUDO_UID:-0}" -g 20 "/dev/$part" "$MOUNT"
		else
			mount_msdos -o nobrowse -u "${SUDO_UID:-0}" -g 20 -m 755 "/dev/$part" "$MOUNT"
		fi
		echo "$MOUNT" ;;
	unmount) sync; unmount_at "$MOUNT" ;;
	boot-args)
		[ -n "${value+x}" ] || { echo "usage: bigsurf-esp boot-args VALUE" >&2; exit 2; }
		nvram boot-args="$value"; nvram boot-args ;;
	reboot) sync; shutdown -r now ;;
	*) echo "usage: bigsurf-esp device | resolve [--guid G] | inspect --guid G | mount-ro [--guid G] | mount-rw [--shared-esp] [--guid G] | unmount | boot-args VALUE | reboot" >&2; exit 2 ;;
esac
