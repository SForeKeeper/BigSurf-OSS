#!/bin/sh
# provision-seed.sh: put a `provision.py seed` payload and its first-boot LaunchDaemon on the Data volume of a
# freshly installed macOS that is not running, from another running macOS, as root. Base tools only.
#   provision-seed.sh install VOLUME   VOLUME: the mount point of the new system's Data volume
#   provision-seed.sh remove VOLUME    delete what install wrote (payload, plist, role file)
# The payload is the directory payload/ next to this script (firstboot.sh, steps.tsv, blobs/, the plist, an optional
# authorized_key, SHA256SUMS). install writes only under VOLUME:
#   Library/Application Support/BigSurf/provision/payload/   the payload, verified by SHA256SUMS in place
#   Library/LaunchDaemons/org.bigsurf.provision-firstboot.plist   root:wheel 644
#   Library/Application Support/BigSurf/role                 "fresh-install" (written when absent)
# Refused, nothing written: VOLUME is not an absolute APFS mount point, is the running system's volume or in its
# APFS container, has no macOS Data layout (private/var/db, Library), has a BigSurf role file other than
# fresh-install, or a directory on the way is a symbolic link; the payload does not verify. Rerun: identical
# files are left alone. Volume ownership is turned on (diskutil enableOwnership) when it is off, since launchd
# loads only a root-owned plist.
# A host test sets PSEED_TEST_IMAGE (the image VOLUME's disk must be attached from); then, only, ownership is
# neither changed nor turned on.
# Exit: 0 done, 2 usage, 10 refused (nothing written), 20 a write did not read back, 40 test guard.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin
DU=/usr/sbin/diskutil PL=/usr/bin/plutil SHA=/usr/bin/shasum AWK=/usr/bin/awk HDIUTIL=/usr/bin/hdiutil
HERE=$(cd "$(dirname "$0")" && pwd)
LABEL=org.bigsurf.provision-firstboot
REL_BS="Library/Application Support/BigSurf"
REL_DIR="$REL_BS/provision"
REL_PLIST="Library/LaunchDaemons/$LABEL.plist"
ROLE=fresh-install
TEST_IMAGE=${PSEED_TEST_IMAGE:-}

say() { echo "SEED $*"; }
refuse() { say "REFUSED (nothing written): $*"; exit 10; }
fail() { say "FAILED rc 20: $*"; exit 20; }
info() { $DU info -plist "$1" 2>/dev/null | $PL -extract "$2" raw -o - - 2>/dev/null; }
testing() { [ -n "$TEST_IMAGE" ]; }
owner() { testing || chown "$@"; }
tree_sha() { (cd "$1" && find . -type f | LC_ALL=C sort | while IFS= read -r f; do $SHA -a 256 "$f"; done) | $SHA -a 256 | $AWK '{print $1}'; }

ACTION=${1:-} V=${2:-}
case $ACTION in install|remove) ;; *) echo "usage: provision-seed.sh install|remove VOLUME" >&2; exit 2 ;; esac
[ $# = 2 ] || { echo "usage: provision-seed.sh install|remove VOLUME" >&2; exit 2; }

# ---- the volume ----
case $V in /*) ;; *) refuse "VOLUME must be an absolute mount point, not '$V'" ;; esac
while [ "${V%/}" != "$V" ]; do V=${V%/}; done
[ -n "$V" ] || refuse "/ is the running system"
[ -d "$V" ] && [ ! -L "$V" ] || refuse "$V is not a directory"
[ "$(info "$V" MountPoint)" = "$V" ] || refuse "$V is not a mount point (diskutil reads '$(info "$V" MountPoint)')"
DEV=$(info "$V" DeviceIdentifier)
[ "$(info "$V" FilesystemType)" = apfs ] || refuse "$V ($DEV) is not APFS"
for s in / /System/Volumes/Data; do
	[ "$(info "$s" DeviceIdentifier)" != "$DEV" ] || refuse "$V ($DEV) is the running system's volume ($s)"
done
C=$(info "$V" APFSContainerReference)
[ -n "$C" ] && [ "$C" != "$(info / APFSContainerReference)" ] || refuse "$V ($DEV) is in the running system's APFS container ${C:-?}"
if testing; then
	store=$(info "$V" APFSPhysicalStores.0.APFSPhysicalStore)
	$HDIUTIL info | $AWK -v img="$TEST_IMAGE" -v dev="/dev/$(info "$store" ParentWholeDisk)" '
		/^image-path/ { p = substr($0, index($0, ":") + 2) } $1 == dev && p == img { ok = 1 } END { exit !ok }' \
		|| { say "TEST ABORT: $V is not on a disk attached from $TEST_IMAGE"; exit 40; }
fi
for d in private private/var private/var/db Library; do
	[ -d "$V/$d" ] && [ ! -L "$V/$d" ] || refuse "$V has no macOS Data layout ($d missing or a link)"
done
nolink() {   # REL: no existing component of VOLUME/REL is a symbolic link
	p=$V rest=$1/
	while [ -n "$rest" ]; do
		p=$p/${rest%%/*} rest=${rest#*/}
		[ ! -L "$p" ] || refuse "$p is a symbolic link; not writing through it"
	done
}
nolink "$REL_DIR/payload"; nolink "$REL_PLIST"
if [ -e "$V/$REL_BS/role" ]; then
	r=$(cat "$V/$REL_BS/role")
	[ "$r" = $ROLE ] || refuse "$V/$REL_BS/role says '$r', not $ROLE: not a fresh install"
fi
say "volume $V: $DEV in container $C, macOS Data layout, not the running system's"

if [ "$ACTION" = remove ]; then
	rm -f "$V/$REL_PLIST" && rm -rf "$V/$REL_DIR" || fail "cannot remove"
	[ -e "$V/$REL_BS/role" ] && rm -f "$V/$REL_BS/role"
	rmdir "$V/$REL_BS" 2>/dev/null
	[ ! -e "$V/$REL_PLIST" ] && [ ! -e "$V/$REL_DIR" ] || fail "$V still holds $REL_PLIST or $REL_DIR"
	say "REMOVED: $LABEL, $REL_DIR and the role file from $V"
	exit 0
fi

# ---- install ----
[ -f "$HERE/payload/SHA256SUMS" ] && (cd "$HERE/payload" && $SHA -a 256 -s -c SHA256SUMS) \
	|| refuse "the payload next to this script ($HERE/payload) does not verify against its SHA256SUMS"
if ! testing && [ "$(info "$V" GlobalPermissionsEnabled)" != true ]; then
	$DU enableOwnership "$V" >/dev/null || refuse "cannot turn on ownership on $V"
	[ "$(info "$V" GlobalPermissionsEnabled)" = true ] || refuse "ownership on $V stays off"
	say "ownership turned on for $V"
fi
WANT=$(tree_sha "$HERE/payload")
mkdir -p "$V/$REL_DIR" "$V/Library/LaunchDaemons" || fail "cannot create $REL_DIR"
owner root:wheel "$V/$REL_BS" "$V/$REL_DIR"
if [ -d "$V/$REL_DIR/payload" ] && [ "$(tree_sha "$V/$REL_DIR/payload")" = "$WANT" ]; then
	say "payload already in place ($WANT)"
else
	rm -rf "$V/$REL_DIR/payload.new" && cp -R "$HERE/payload" "$V/$REL_DIR/payload.new" || fail "cannot copy the payload"
	owner -R root:wheel "$V/$REL_DIR/payload.new"
	[ "$(tree_sha "$V/$REL_DIR/payload.new")" = "$WANT" ] || fail "the copied payload does not read back"
	rm -rf "$V/$REL_DIR/payload" && mv "$V/$REL_DIR/payload.new" "$V/$REL_DIR/payload" || fail "cannot move the payload in place"
	rm -f "$V/$REL_DIR/provision.status"
	say "payload copied ($WANT)"
fi
(cd "$V/$REL_DIR/payload" && $SHA -a 256 -s -c SHA256SUMS) || fail "the payload on $V does not verify"
src=$HERE/payload/$LABEL.plist
if [ "$($SHA -a 256 < "$V/$REL_PLIST" 2>/dev/null)" != "$($SHA -a 256 < "$src")" ]; then
	cp "$src" "$V/$REL_PLIST.new" && chmod 644 "$V/$REL_PLIST.new" && owner root:wheel "$V/$REL_PLIST.new" \
		&& mv "$V/$REL_PLIST.new" "$V/$REL_PLIST" || fail "cannot write $REL_PLIST"
	say "wrote $REL_PLIST"
fi
[ "$($SHA -a 256 < "$V/$REL_PLIST")" = "$($SHA -a 256 < "$src")" ] || fail "$REL_PLIST does not read back"
[ -e "$V/$REL_BS/role" ] || { echo $ROLE > "$V/$REL_BS/role" && owner root:wheel "$V/$REL_BS/role"; } || fail "cannot write the role file"
say "DONE: $LABEL runs at the next boot of the system on $V; it writes $REL_DIR/provision.status"
exit 0
