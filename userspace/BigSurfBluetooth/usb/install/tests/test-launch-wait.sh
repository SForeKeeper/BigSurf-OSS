#!/bin/sh
# Host test of bigsurf-btusb-launch (#602): it execs the bridge with its
# arguments at once when AppleUSBUserHCIResources exists, waits while it is
# absent and execs when it appears, and execs anyway after its poll bound.
# The ioreg and bridge are stubs; no root, launchd or hardware is involved.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd -P)
LAUNCH="$HERE/../bigsurf-btusb-launch"
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { printf 'test-launch-wait: FAIL: %s\n' "$*" >&2; exit 1; }

# Stub ioreg: reports the service once the counter file reaches $T/appear.
cat > "$T/ioreg" <<'EOF'
#!/bin/sh
d=$(dirname "$0"); n=$(cat "$d/count" 2>/dev/null || echo 0); n=$((n + 1)); echo "$n" > "$d/count"
[ "$*" = "-r -c AppleUSBUserHCIResources -d 1" ] || { echo "bad args: $*" >&2; exit 2; }
[ "$n" -ge "$(cat "$d/appear")" ] && echo '+-o AppleUSBUserHCIResources  <class AppleUSBUserHCIResources, id 0x1, registered>'
exit 0
EOF
cat > "$T/bridge" <<'EOF'
#!/bin/sh
printf '%s\n' "$*" > "$(dirname "$0")/ran"
EOF
chmod 755 "$T/ioreg" "$T/bridge"

run() {  # appear-at-call, poll bound
    rm -f "$T/count" "$T/ran"; echo "$1" > "$T/appear"
    BIGSURF_BTUSB_IOREG="$T/ioreg" BIGSURF_BTUSB_BIN="$T/bridge" BIGSURF_BTUSB_WAIT_POLLS="$2" \
        sh "$LAUNCH" --service --verbose > "$T/out"
    [ "$(cat "$T/ran" 2>/dev/null)" = "--service --verbose" ] || fail "bridge not run with its arguments ($1, $2)"
}

run 1 1200
grep -q 'present after 0 polls$' "$T/out" || fail "present at once: $(cat "$T/out")"
[ "$(cat "$T/count")" = 1 ] || fail "present at once took $(cat "$T/count") ioreg calls"

run 4 1200
grep -q 'present after 3 polls$' "$T/out" || fail "appears on 4th call: $(cat "$T/out")"

run 1000 2
grep -q 'absent after 2 polls; starting anyway$' "$T/out" || fail "bound: $(cat "$T/out")"
[ "$(cat "$T/count")" = 3 ] || fail "bound took $(cat "$T/count") ioreg calls"

printf 'test-launch-wait: 3 cases passed\n'
