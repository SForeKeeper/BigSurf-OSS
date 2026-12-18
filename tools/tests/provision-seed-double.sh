#!/bin/sh
# Host test of tools/provision-seed.sh against an APFS image double of a freshly installed Data volume. No sudo.
# Every write goes to the image this script created and attached, or to WORKDIR. The Mac's `diskutil list` must be
# identical before and after.   Usage: provision-seed-double.sh WORKDIR PAYLOAD_DIR
#   PAYLOAD_DIR: a `provision.py seed --payload-out` folder (provision-seed.sh and payload/)
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin
W=$1 PAY=$2
SEED=$PAY/provision-seed.sh
IMG=$W/newdata.sparseimage OTHER=$W/other.sparseimage M=$W/mnt
NODE=
mkdir -p "$W" || exit 1
log() { echo "TEST $*"; }
die() { echo "TEST ABORT: $*"; [ -n "$NODE" ] && hdiutil detach -force "$NODE" >/dev/null 2>&1; exit 1; }
FAILS=0
expect() { if eval "$2"; then log "$1: ok"; else log "$1: FAIL"; FAILS=$((FAILS + 1)); fi; }
run() {   # run NAME EXPECTED_RC IMAGE ARGS...
	name=$1 want=$2 img=$3; shift 3
	log "---- case $name (expect rc $want)"
	env PSEED_TEST_IMAGE="$img" sh "$SEED" "$@" > "$W/out-$name.txt" 2>&1; rc=$?
	sed 's/^/  | /' "$W/out-$name.txt"
	[ "$rc" = "$want" ] && log "case $name: rc $rc as expected" || { log "case $name: FAIL rc $rc, wanted $want"; FAILS=$((FAILS + 1)); }
}
BS="$M/Library/Application Support/BigSurf"
PLIST="$M/Library/LaunchDaemons/org.bigsurf.provision-firstboot.plist"
tree() { (cd "$1" && find . -type f | LC_ALL=C sort | while IFS= read -r f; do shasum -a 256 "$f"; done) | shasum -a 256 | cut -c1-64; }

diskutil list > "$W/mac-diskutil-before.txt"
log "seeder under test: $SEED sha256 $(shasum -a 256 < "$SEED" | cut -c1-64)"
rm -f "$IMG" "$OTHER"
hdiutil create -size 512m -fs APFS -volname NEWDATA -type SPARSE "$IMG" >/dev/null || die "create image"
mkdir -p "$M"
NODE=$(hdiutil attach -mountpoint "$M" "$IMG" | awk '$2 == "GUID_partition_scheme" {sub("/dev/", "", $1); print $1}')
[ -n "$NODE" ] && [ "$(diskutil info -plist "$M" | plutil -extract MountPoint raw -o - -)" = "$M" ] || die "attach"
log "double: $IMG as $NODE at $M"

run relative 10 "$IMG" install mnt
run root 10 "$IMG" install /
expect "root refused as the running system" 'grep -q "REFUSED (nothing written): / is the running system" "$W/out-root.txt"'
run system-data 10 "$IMG" install /System/Volumes/Data
expect "the running Data volume refused" 'grep -q "is the running system.s volume" "$W/out-system-data.txt"'
mkdir -p "$W/plain"
run not-mounted 10 "$IMG" install "$W/plain"
expect "a plain directory is not a mount point" 'grep -q "is not a mount point" "$W/out-not-mounted.txt"'
run no-layout 10 "$IMG" install "$M"
expect "no layout refused before writing" 'grep -q "no macOS Data layout" "$W/out-no-layout.txt" && [ ! -e "$M/Library" ]'
mkdir -p "$M/private/var/db" "$M/Library/Preferences"
run test-guard 40 "$OTHER" install "$M"
mkdir -p "$BS"; echo in-use > "$BS/role"
run role-in-use 10 "$IMG" install "$M"
expect "role in-use refused" 'grep -q "says .in-use., not fresh-install" "$W/out-role-in-use.txt" && [ ! -e "$PLIST" ]'
rm -rf "$M/Library/Application Support"; mkdir -p "$W/outside"; ln -s "$W/outside" "$M/Library/Application Support"
run symlink 10 "$IMG" install "$M"
expect "a link on the way is refused, nothing outside" 'grep -q "is a symbolic link" "$W/out-symlink.txt" && [ -z "$(ls -A "$W/outside")" ]'
rm "$M/Library/Application Support"
cp -R "$PAY" "$W/damaged"; echo x >> "$W/damaged/payload/steps.tsv"
SEED_SAVED=$SEED SEED=$W/damaged/provision-seed.sh
run damaged 10 "$IMG" install "$M"
SEED=$SEED_SAVED
expect "a damaged payload is refused" 'grep -q "does not verify" "$W/out-damaged.txt" && [ ! -e "$PLIST" ]'
run install 0 "$IMG" install "$M/"
expect "payload on the volume equals the source" '[ "$(tree "$BS/provision/payload")" = "$(tree "$PAY/payload")" ]'
expect "plist in LaunchDaemons" 'cmp -s "$PLIST" "$PAY/payload/org.bigsurf.provision-firstboot.plist" && [ "$(stat -f %Lp "$PLIST")" = 644 ]'
expect "role fresh-install" '[ "$(cat "$BS/role")" = fresh-install ]'
expect "plist names firstboot.sh on the new system" 'plutil -extract ProgramArguments.1 raw -o - "$PLIST" | grep -qx "/Library/Application Support/BigSurf/provision/payload/firstboot.sh"'
run rerun 0 "$IMG" install "$M"
expect "rerun copies nothing" 'grep -q "payload already in place" "$W/out-rerun.txt" && ! grep -q "wrote Library" "$W/out-rerun.txt"'
run remove 0 "$IMG" remove "$M"
expect "remove leaves no trace" '[ ! -e "$PLIST" ] && [ ! -e "$BS" ] && [ -d "$M/Library/Preferences" ]'
hdiutil detach "$NODE" >/dev/null 2>&1 || hdiutil detach -force "$NODE" >/dev/null; NODE=
rm -f "$IMG"
diskutil list > "$W/mac-diskutil-after.txt"
expect "Mac diskutil list identical before/after" 'cmp -s "$W/mac-diskutil-before.txt" "$W/mac-diskutil-after.txt"'
log "FAILS $FAILS"
[ $FAILS = 0 ]
