#!/bin/sh
# provision-firstboot.sh: the provisioning steps of tools/provision.py that run as root without a user session,
# from a payload built by `provision.py seed`. Two entry points run this one file:
#   (no argument)  the LaunchDaemon org.bigsurf.provision-firstboot that `provision-seed.sh install` puts on a
#                  freshly installed system: runs at every boot and every 60 s until it has finished, then removes
#                  its plist and payload (the log and the status file stay);
#   --now          `Install BigSurf.command` in Terminal (sudo) on the running system; the key goes to SUDO_USER.
# Steps, each logged with its rc to provision.log: Remote Login on (launchctl enable + bootstrap of
# com.openssh.sshd; no systemsetup, no TCC prompt), then payload/steps.tsv in order (updates: automatic macOS
# updates off; pmset; files: install(1) as root:wheel with the manifest's mode, hash read back, launchd job
# bootstrapped), then, once the first account (uid >= 501) has a home, the authorized key for it.
# provision.status: OK, WAITING <why> or FAILED step N <id>, followed by the components left to the ssh run
# ("remaining over ssh: ID (KIND)"). Every step reads back first and writes only what differs, so reruns and the
# later ssh `provision.py` run (whose read-backs are the same) find them done.
# A host test sets BSFB_TEST_ROOT (stands in for /) and BSFB_TEST_BIN (doubles of launchctl, pmset,
# softwareupdate, defaults, dscl); then, only, ownership is not changed.
# Exit: 0 OK or WAITING, 1 a step failed, 2 the payload is damaged.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin
HERE=$(cd "$(dirname "$0")" && pwd)
R=${BSFB_TEST_ROOT:-}
B=${BSFB_TEST_BIN:-}
LAUNCHCTL=${B:-/bin}/launchctl PMSET=${B:-/usr/bin}/pmset SWU=${B:-/usr/sbin}/softwareupdate
DEFAULTS=${B:-/usr/bin}/defaults DSCL=${B:-/usr/bin}/dscl
SHA=/usr/bin/shasum AWK=/usr/bin/awk INSTALL=/usr/bin/install
LABEL=org.bigsurf.provision-firstboot
P="$R/Library/Application Support/BigSurf/provision"
LOG=$P/provision.log STATUS=$P/provision.status
SWU_PREF=/Library/Preferences/com.apple.SoftwareUpdate
HIBERNATE_STATE=/Users/Shared/bigsurf-hibernate-pmset.json
MODE=daemon
[ "${1:-}" = --now ] && MODE=now
TAB=$(printf '\t')

mkdir -p "$P" || exit 2
log() { echo "$(date -u +%Y-%m-%dT%H:%M:%SZ) $*" >> "$LOG"; echo "FIRSTBOOT $*"; }
status() { { echo "$1"; [ -f "$HERE/remaining.txt" ] && cat "$HERE/remaining.txt"; } > "$STATUS.new" && mv "$STATUS.new" "$STATUS"; }
sha() { $SHA -a 256 < "$1" 2>/dev/null | $AWK '{print $1}'; }
owner() { [ -n "$R" ] || chown "$@"; }
N=0 FAILED=
step() {   # step ID KIND RC DETAIL
	log "STEP $N $1 ($2) rc=$3 $4"
	[ "$3" = 0 ] || { [ -n "$FAILED" ] || FAILED="FAILED step $N $1"; }
}

log "start ($MODE)"
(cd "$HERE" && $SHA -a 256 -s -c SHA256SUMS) || { log "payload damaged: SHA256SUMS does not verify"; status "FAILED payload"; exit 2; }

# ---- Remote Login ----
N=1
$LAUNCHCTL enable system/com.openssh.sshd
$LAUNCHCTL print system/com.openssh.sshd >/dev/null 2>&1 \
	|| $LAUNCHCTL bootstrap system /System/Library/LaunchDaemons/ssh.plist
$LAUNCHCTL print system/com.openssh.sshd >/dev/null 2>&1; step sshd remote-login $? "launchctl print system/com.openssh.sshd"

# ---- the manifest steps ----
pmset_ok() {   # READBACK "k=v k=v": every key reads as wanted in pmset -g
	got=$($PMSET -g)
	for kv in $1; do
		echo "$got" | $AWK -v k="${kv%%=*}" -v v="${kv#*=}" '$1 == k && $2 == v {ok = 1} END {exit !ok}' || return 1
	done
}
files_ok() {   # ID LABEL: every file of ID at its hash, the job loaded
	$AWK -F "$TAB" -v id="$1" '$1 == "file" && $2 == id {print $4 "\t" $6}' "$HERE/steps.tsv" > "$P/.want"
	while IFS="$TAB" read -r dest want; do
		[ "$(sha "$R$dest")" = "$want" ] || return 1
	done < "$P/.want"
	[ "$2" = - ] || $LAUNCHCTL print "system/$2" >/dev/null 2>&1
}
files_apply() {   # ID LABEL PLIST
	$AWK -F "$TAB" -v id="$1" '$1 == "file" && $2 == id {print $3 "\t" $4 "\t" $5 "\t" $6}' "$HERE/steps.tsv" > "$P/.files"
	while IFS="$TAB" read -r blob dest mode want; do
		[ "$(sha "$HERE/blobs/$blob")" = "$want" ] || { log "blob $blob is not $want"; return 1; }
		[ "$(sha "$R$dest")" = "$want" ] && continue
		$INSTALL -d -m 755 "$R${dest%/*}" && owner root:wheel "$R${dest%/*}" || return 1
		$INSTALL -m "$mode" "$HERE/blobs/$blob" "$R$dest.bigsurf-new" && owner root:wheel "$R$dest.bigsurf-new" \
			&& mv "$R$dest.bigsurf-new" "$R$dest" || return 1
		log "  installed $dest ($mode)"
	done < "$P/.files"
	if [ "$2" != - ]; then
		$LAUNCHCTL bootout "system/$2" 2>/dev/null
		$LAUNCHCTL bootstrap system "$R$3" || return 1
	fi
}
while IFS="$TAB" read -r rec n id kind a1 a2; do
	[ "$rec" = step ] || continue
	N=$((n + 2))
	case $kind in
	updates)
		if [ "$($DEFAULTS read "$R$SWU_PREF" AutomaticallyInstallMacOSUpdates 2>/dev/null)" = 0 ]; then
			step "$id" updates 0 already
		else
			[ -n "$R" ] || $SWU --schedule off >> "$LOG" 2>&1
			$DEFAULTS write "$R$SWU_PREF" AutomaticallyInstallMacOSUpdates -bool false
			[ "$($DEFAULTS read "$R$SWU_PREF" AutomaticallyInstallMacOSUpdates 2>/dev/null)" = 0 ]
			step "$id" updates $? "AutomaticallyInstallMacOSUpdates 0, softwareupdate --schedule off"
		fi ;;
	pmset)
		if [ -f "$R$HIBERNATE_STATE" ]; then step "$id" pmset 0 "skipped: hibernation armed"
		elif pmset_ok "$a2"; then step "$id" pmset 0 already
		else
			# shellcheck disable=SC2086
			$PMSET -a $a1; pmset_ok "$a2"; step "$id" pmset $? "pmset -a $a1"
		fi ;;
	files)
		if files_ok "$id" "$a1"; then step "$id" files 0 already
		else files_apply "$id" "$a1" "$a2" && files_ok "$id" "$a1"; step "$id" files $? "read back by hash, job $a1"; fi ;;
	*)
		step "$id" "$kind" 1 "unknown step kind" ;;
	esac
done < "$HERE/steps.tsv"
rm -f "$P/.want" "$P/.files"
[ -z "$FAILED" ] || { status "$FAILED"; log "$FAILED"; exit 1; }

# ---- the first account and its authorized key ----
N=$((N + 1))
if [ "$MODE" = now ]; then user=${SUDO_USER:-}
else user=$($DSCL . -list /Users UniqueID | $AWK '$2 >= 501 && $1 !~ /^_/ {print $1; exit}'); fi
if [ -z "$user" ]; then status "WAITING for the first user account (Setup Assistant)"; log "waiting for the first account"; exit 0; fi
home=$($DSCL . -read "/Users/$user" NFSHomeDirectory | $AWK '{print $2}')
if [ -z "$home" ] || [ ! -d "$R$home" ]; then status "WAITING for the home of $user"; log "waiting for $user's home"; exit 0; fi
if [ -s "$HERE/authorized_key" ]; then
	key=$(cat "$HERE/authorized_key")
	ak=$R$home/.ssh/authorized_keys
	if [ -f "$ak" ] && grep -qxF "$key" "$ak"; then step authorized-key key 0 "already in $home/.ssh/authorized_keys"
	else
		mkdir -p "$R$home/.ssh" && chmod 700 "$R$home/.ssh" && echo "$key" >> "$ak" && chmod 600 "$ak" \
			&& owner "$user:staff" "$R$home/.ssh" "$ak" && grep -qxF "$key" "$ak"
		step authorized-key key $? "for $user in $home/.ssh/authorized_keys"
	fi
	[ -z "$FAILED" ] || { status "$FAILED"; log "$FAILED"; exit 1; }
fi

status OK
log "OK; remaining over ssh: $(grep -c . "$HERE/remaining.txt" 2>/dev/null || echo 0) components (provision.status)"
if [ "$MODE" = daemon ]; then
	rm -f "$R/Library/LaunchDaemons/$LABEL.plist"
	rm -rf "$P/payload"
	log "removed $LABEL and the payload; the log and provision.status stay"
	[ -n "$R" ] || $LAUNCHCTL bootout "system/$LABEL" 2>/dev/null
fi
exit 0
