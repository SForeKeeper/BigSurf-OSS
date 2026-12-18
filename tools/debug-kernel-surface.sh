#!/bin/bash
# Build, install, verify and revert the KDK development/KASan kernel collections
# on the Surface. Runs ON the Surface (bash; the Surface has no usable python3).
#
#   debug-kernel-surface.sh precheck                    read-only state report
#   debug-kernel-surface.sh build VARIANT   [--execute] kmutil create into $SCRATCH (Data volume only)
#   debug-kernel-surface.sh install VARIANT [--execute] copy kernel + KCs to the live system volume,
#                                                        bless --create-snapshot, check Preboot
#   debug-kernel-surface.sh verify                      read-only: which kernel is running
#   debug-kernel-surface.sh revert          [--execute] remove variant files, Preboot copies,
#                                                        bless --last-sealed-snapshot
# VARIANT is development or kasan. Without --execute every mutating command is
# printed, not run. Never touches NVRAM, boot-args, csr-active-config or the ESP:
# those go through tools/surface.py from the host.
set -u

KDK=${BSDK_KDK:-/Library/Developer/KDKs/KDK_26.7.1_25G241.kdk}
BUILD=${BSDK_BUILD:-25G241}
SCRATCH=${BSDK_SCRATCH:-/Users/Shared/bigsurf-debugkc}
MNT=${BSDK_MNT:-/Users/Shared/bigsurf-livemount}
PREBOOT=${BSDK_PREBOOT:-/System/Volumes/Preboot}
SYSKC=${BSDK_SYSKC:-/System/Library/KernelCollections}
EXECUTE=0

die() { echo "debug-kernel: $*" >&2; exit 1; }
say() { echo "== $*"; }
run() {  # mutating command: printed always, executed only with --execute
	echo "+ $*"
	if [ "$EXECUTE" = 1 ]; then "$@" || die "failed: $*"; fi
}
sha() { shasum -a 256 "$1" 2>/dev/null | awk '{print $1}'; }

variant_ok() {
	case "$1" in development|kasan) ;; *) die "variant must be development or kasan, not '$1'";; esac
}
root_device() { mount | awk '$3 == "/" {print $1; exit}'; }
system_volume() { root_device | sed -E 's/s[0-9]+$//'; }  # /dev/disk2s4s1 -> /dev/disk2s4
group_uuid() { diskutil info / | awk -F': *' '/APFS Volume Group/ {print $2; exit}' | tr -d ' '; }
preboot_kcs() { echo "$PREBOOT/$(group_uuid)/boot/System/Library/KernelCollections"; }
sip_disabled() { csrutil status | grep -q 'disabled'; }
arv_disabled() { csrutil authenticated-root status | grep -q 'disabled'; }
buildconfig() { sysctl -n kern.osbuildconfig 2>/dev/null || echo unknown; }

check_build() {
	local build
	build=$(sw_vers -buildVersion)
	[ "$build" = "$BUILD" ] || die "running build $build, KDK is for $BUILD"
	[ -f "$KDK/System/Library/Kernels/kernel.development" ] || die "KDK not installed at $KDK"
}

precheck() {
	say "build: $(sw_vers -buildVersion)  kernel: $(uname -v)"
	say "kern.osbuildconfig: $(buildconfig)"
	say "boot-args: $(sysctl -n kern.bootargs)"
	say "$(csrutil status)"
	say "$(csrutil authenticated-root status)"
	say "root: $(root_device) (system volume $(system_volume)); $(mount | awk '$3 == "/"')"
	say "volume group: $(group_uuid)"
	say "KDK: $( [ -d "$KDK" ] && echo "$KDK" || echo "missing ($KDK)")"
	say "system KCs:"; ls -la "$SYSKC"
	say "Preboot KCs:"; ls -la "$(preboot_kcs)"
	say "built variants in $SCRATCH:"; ls -la "$SCRATCH"/* 2>/dev/null || echo "   none"
	local ready=yes
	sip_disabled || ready="no (SIP enabled)"
	arv_disabled || ready="no (authenticated root enabled: install debug-kernel kit first)"
	say "ready for install: $ready"
}

elides() {  # --elide-identifier for every kext the release collection elides
	local f
	for f in "$SYSKC/BootKernelExtensions.kc.elides" "$SYSKC/SystemKernelExtensions.kc.elides"; do
		[ -f "$f" ] && tr -s ' \n' '\n\n' < "$f"
	done | sort -u | awk 'NF {print "--elide-identifier"; print}'
}

build() {
	local v=$1 out
	variant_ok "$v"; check_build
	out="$SCRATCH/$v"
	local args=()
	while IFS= read -r line; do args+=("$line"); done < <(elides)
	run mkdir -p "$out"
	run kmutil create -a x86_64 -z -V "$v" -n boot sys -R / --kdk "$KDK" \
		-k "$KDK/System/Library/Kernels/kernel.$v" \
		-B "$out/BootKernelExtensions.kc.$v" -S "$out/SystemKernelExtensions.kc.$v" \
		--no-variant-extension "${args[@]}"
	[ "$EXECUTE" = 1 ] || return 0
	[ -s "$out/BootKernelExtensions.kc.$v" ] && [ -s "$out/SystemKernelExtensions.kc.$v" ] || die "kmutil wrote no collections"
	kmutil inspect -V "$v" -B "$out/BootKernelExtensions.kc.$v" -S "$out/SystemKernelExtensions.kc.$v" > "$out/inspect.txt" 2>&1 \
		|| die "kmutil inspect failed, see $out/inspect.txt"
	( cd "$out" && shasum -a 256 BootKernelExtensions.kc."$v" SystemKernelExtensions.kc."$v" > SHA256SUMS )
	cp "$KDK/System/Library/Kernels/kernel.$v" "$out/kernel.$v"
	say "built $v: $(wc -l < "$out/inspect.txt") inspect lines"; cat "$out/SHA256SUMS"
}

install_variant() {
	local v=$1 out dev kcs boot sys before_boot before_sys before_preboot
	variant_ok "$v"; check_build
	out="$SCRATCH/$v"
	[ -s "$out/BootKernelExtensions.kc.$v" ] || die "run build $v first"
	( cd "$out" && shasum -a 256 -c SHA256SUMS >/dev/null ) || die "built collections do not match SHA256SUMS"
	sip_disabled || die "SIP is enabled"
	arv_disabled || die "authenticated root is enabled; install the debug-kernel kit (csr 0x87f) and reboot first"
	dev=$(system_volume)
	[ -n "$dev" ] || die "cannot find the system volume"
	kcs=$(preboot_kcs)
	[ -d "$kcs" ] || die "no Preboot KC directory at $kcs"
	before_boot=$(sha "$SYSKC/BootKernelExtensions.kc")
	before_sys=$(sha "$SYSKC/SystemKernelExtensions.kc")
	before_preboot=$(sha "$kcs/BootKernelExtensions.kc")
	run mkdir -p "$MNT"
	run mount -o nobrowse -t apfs "$dev" "$MNT"
	run ditto "$out/kernel.$v" "$MNT/System/Library/Kernels/kernel.$v"
	for kc in BootKernelExtensions.kc SystemKernelExtensions.kc; do
		run ditto "$out/$kc.$v" "$MNT/System/Library/KernelCollections/$kc.$v"
	done
	if [ "$EXECUTE" = 1 ]; then
		[ "$(sha "$MNT/System/Library/KernelCollections/BootKernelExtensions.kc")" = "$before_boot" ] || die "release BootKC changed on the live volume"
		[ "$(sha "$MNT/System/Library/KernelCollections/SystemKernelExtensions.kc")" = "$before_sys" ] || die "release SystemKC changed on the live volume"
	fi
	run bless --mount "$MNT" --bootefi --create-snapshot
	if [ "$EXECUTE" = 1 ]; then
		boot=$(sha "$out/BootKernelExtensions.kc.$v")
		if [ "$(sha "$kcs/BootKernelExtensions.kc.$v")" != "$boot" ]; then
			say "bless did not place BootKernelExtensions.kc.$v in Preboot; copying it"
			run ditto "$out/BootKernelExtensions.kc.$v" "$kcs/BootKernelExtensions.kc.$v"
			[ "$(sha "$kcs/BootKernelExtensions.kc.$v")" = "$boot" ] || die "Preboot copy does not verify"
		fi
		[ "$(sha "$kcs/BootKernelExtensions.kc")" = "$before_preboot" ] || say "WARNING: Preboot release BootKC changed (bless re-copied it); release boot must be rechecked"
		sys=$(sha "$out/SystemKernelExtensions.kc.$v")
		[ "$(sha "$MNT/System/Library/KernelCollections/SystemKernelExtensions.kc.$v")" = "$sys" ] || die "SystemKC.$v does not verify"
	fi
	run umount "$MNT"
	say "installed $v; next: from the host add kcsuffix=$v (tools/debug-kernel.py boot-args) and reboot"
}

verify() {
	say "$(uname -v)"
	say "kern.osbuildconfig: $(buildconfig)"
	say "boot-args: $(sysctl -n kern.bootargs)"
	say "root: $(mount | awk '$3 == "/"')"
	say "$(csrutil authenticated-root status)"
	say "BigSurf kexts loaded: $(kmutil showloaded --list-only 2>/dev/null | grep -c 'org.bigsurf\|com.alexandred\|com.xavier' )"
	case "$(buildconfig)" in
		development|kasan) say "debug kernel running" ;;
		release) say "release kernel running" ;;
		*) say "unknown kernel configuration" ;;
	esac
}

revert() {
	local dev kcs v
	case "$(buildconfig)" in release) ;; *) die "boot the release kernel (remove kcsuffix) before reverting";; esac
	sysctl -n kern.bootargs | grep -q 'kcsuffix=' && die "boot-args still set kcsuffix; remove it first"
	dev=$(system_volume); kcs=$(preboot_kcs)
	run mkdir -p "$MNT"
	run mount -o nobrowse -t apfs "$dev" "$MNT"
	for v in development kasan; do
		run rm -f "$MNT/System/Library/Kernels/kernel.$v" \
			"$MNT/System/Library/KernelCollections/BootKernelExtensions.kc.$v" \
			"$MNT/System/Library/KernelCollections/SystemKernelExtensions.kc.$v" \
			"$kcs/BootKernelExtensions.kc.$v"
	done
	run bless --mount "$MNT" --bootefi --last-sealed-snapshot
	run umount "$MNT"
	say "reverted to the last sealed snapshot; reboot, check 'Sealed: Yes', then the csr may go back to 0x7f"
}

[ $# -ge 1 ] || { sed -n '2,17p' "$0"; exit 2; }
cmd=$1; shift
variant=""
for a in "$@"; do
	case "$a" in
		--execute) EXECUTE=1 ;;
		*) variant=$a ;;
	esac
done
if [ "$EXECUTE" = 1 ] && [ "$(id -u)" != 0 ] && [ -z "${BSDK_TEST:-}" ]; then die "--execute needs root (sudo)"; fi
case "$cmd" in
	precheck) precheck ;;
	build) build "$variant" ;;
	install) install_variant "$variant" ;;
	verify) verify ;;
	revert) revert ;;
	*) die "unknown command $cmd" ;;
esac
