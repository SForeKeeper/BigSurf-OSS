#!/bin/sh
# Dead-man revert for the first nir boot (#105 N6.5).
# Installed on the Surface as /usr/local/libexec/bigsurf-nir-deadman.sh, run once at boot by the root LaunchDaemon
# /Library/LaunchDaemons/org.bigsurf.nir-deadman.plist (RunAtLoad, LaunchOnlyOnce).
#
# DELAY seconds after it starts, unless /var/run/bigsurf-nir-ok exists (the operator creates it over ssh after the
# desktop-up check; /var/run is emptied at every boot):
#   - when the boot-args no longer hold a bigsurf_shader_compiler=nir or =nir-fallback token: nothing (a manual
#     revert is not followed by a second reboot);
#   - when the boot-args already equal the stored line: nothing (the operator restored them by hand);
#   - otherwise it writes the previous boot-args, exactly as stored by the operator in
#     /var/db/bigsurf-nir/boot-args.prev (one line, root-owned), with `nvram boot-args=VALUE` as
#     tools/surface-esp-helper.sh (surface.py boot-args) does. The stored line may hold
#     bigsurf_shader_compiler=nir-fallback (the everyday boot-args do) and is then restored with it; a stored line
#     that is empty or holds the strict =nir token is not usable, and it writes the current boot-args without the
#     token instead. It reads the value back and reboots only when it matches.
# On every path (ok file, nothing to do, revert, failed revert) it first removes its plist and itself, so it runs
# once and is not armed for the next boot; it says so when a file survives the removal. Never bless.
#
# Environment (from the plist): BIGSURF_DEADMAN_DELAY (default 300); BIGSURF_DEADMAN_REHEARSAL=1 treats the token as
# present and writes the boot-args it would set to /var/db/bigsurf-nir/rehearsal instead of NVRAM, without a reboot.
# BIGSURF_DEADMAN_ROOT and BIGSURF_DEADMAN_TEST_PATH exist for the host test only (fake root, command doubles).
ROOT=${BIGSURF_DEADMAN_ROOT:-}
PATH=${BIGSURF_DEADMAN_TEST_PATH:+$BIGSURF_DEADMAN_TEST_PATH:}/usr/sbin:/sbin:/bin:/usr/bin
export PATH
LABEL=org.bigsurf.nir-deadman
PLIST=$ROOT/Library/LaunchDaemons/$LABEL.plist
SELF=$ROOT/usr/local/libexec/bigsurf-nir-deadman.sh
OK=$ROOT/var/run/bigsurf-nir-ok
PREV=$ROOT/var/db/bigsurf-nir/boot-args.prev
MARK=$ROOT/var/db/bigsurf-nir/rehearsal
DELAY=${BIGSURF_DEADMAN_DELAY:-300}
REHEARSAL=${BIGSURF_DEADMAN_REHEARSAL:-0}
TOKEN=bigsurf_shader_compiler

say() { echo "bigsurf-nir-deadman: $*"; }
# The boot-args value: nvram prints "boot-args<TAB>value".
current() {
	out=$(nvram boot-args 2>/dev/null) || return 1
	printf '%s' "${out#boot-args	}"
}
strict_token() {
	set -f
	for w in $1; do
		case "$w" in "$TOKEN=nir") set +f; return 0 ;; esac
	done
	set +f
	return 1
}
has_token() {
	set -f
	for w in $1; do
		case "$w" in "$TOKEN=nir"|"$TOKEN=nir-fallback") set +f; return 0 ;; esac
	done
	set +f
	return 1
}
without_token() {
	set -f; r=
	for w in $1; do
		case "$w" in "$TOKEN="*) ;; *) r=${r:+$r }$w ;; esac
	done
	set +f
	printf '%s' "$r"
}
remove_self() {
	rm -f "$PLIST" "$SELF"
	for f in "$PLIST" "$SELF"; do [ -e "$f" ] && say "WARNING: $f still present after removal"; done
	return 0
}
finish() { remove_self; launchctl remove "$LABEL" >/dev/null 2>&1; exit "$1"; }

say "started; checking in ${DELAY}s"
sleep "$DELAY"

if [ -e "$OK" ]; then say "ok file present: boot-args left alone"; finish 0; fi
cur=$(current) || { say "cannot read boot-args: nothing done"; finish 1; }
new=
if [ -f "$PREV" ]; then IFS= read -r new < "$PREV" || :; fi   # a last line without a newline still lands in new
if [ "$REHEARSAL" != 1 ] && [ -n "$new" ] && [ "$cur" = "$new" ] && ! strict_token "$new"; then
	say "boot-args already equal the stored ones: nothing done"; finish 0
fi
if [ "$REHEARSAL" != 1 ] && ! has_token "$cur"; then say "boot-args hold no $TOKEN=nir token: nothing done"; finish 0; fi

if [ -z "$new" ] || strict_token "$new"; then
	say "no usable stored boot-args ($PREV): removing the token from the current ones"
	new=$(without_token "$cur")
fi

if [ "$REHEARSAL" = 1 ]; then
	printf '%s\n' "$new" > "$MARK"
	say "rehearsal: would set boot-args=$new and reboot (written to $MARK)"
	finish 0
fi

say "no ok file after ${DELAY}s: restoring boot-args=$new"
remove_self
nvram boot-args="$new"
back=$(current)
if [ "$back" != "$new" ]; then
	nvram boot-args="$new"; back=$(current)
fi
if [ "$back" != "$new" ]; then say "REVERT FAILED: boot-args read back as '$back' - not rebooting"; finish 1; fi
say "boot-args restored; rebooting"
reboot
