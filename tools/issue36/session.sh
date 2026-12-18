#!/bin/sh
# #36 measurement session on the Surface, run as root (nohup) after a boot with
# phyreadmaxus=1 tracephyreadus=1000 tlbto_us=0 and BigSurfXe not armed.
# #102: also allowed with BigSurfXe armed in the combined RAM-scanout boot (bigsurfxe=1 bigsurf-ram-xe=1 on
# DisplayEarly's redirect, BigSurfXe stage 2a admission since 06e8152), with or without tlbto_us=0: between
# stages 5 and 6 (xe live, GuC running) and after stage 6. The
# script itself never reads or touches BigSurfXe; fbwrite draws into IONDRV's RAM block there.
#
# usage: session.sh [desktop|fbwrite|reads]   (default desktop)
#
# Profile desktop. Phases (seconds from trace start), recorded with epoch and local times in phases.txt:
#   0-60      idle login window (its own WindowServer drawing), no config reads
#   60-300    login window drawing + 00:02.0 config reads every 2 s
#   300-750   + animated window, half the screen, 30 fps (WindowServer ~90 %)
#   750-1200  + animated full-screen window, 30 fps (WindowServer ~220 %)
# Profile fbwrite (tools/issue36/fbwrite.c: CPU drawing into the framebuffer's VRAM mapping; BAR2 on the
# IONDRV baseline, the RAM aperture under BigSurfFramebuffer's RAM scanout):
#   0-60      idle, no config reads
#   60-120    00:02.0 config reads every 2 s (they continue to the end)
#   120-300   P4-fbwrite-w       fbwrite w (stores only), 180 s
#   300-480   P5-fbwrite-scroll  fbwrite scroll (vcputc-style row copies: loads and stores), 180 s
#   480-540   P6-after           reads only
# FBW_SECS (default 180) sets the length of each fbwrite phase; the session is then 180 + 2*FBW_SECS s.
# Profile reads: 0-60 idle, 60-300 config reads only; nothing is drawn (the stall check without screen noise).
# fbwrite stops its phase at the first row operation over 200 ms (exit 3, the H0 rule); the next fbwrite phase is
# then skipped unless FBW_CONTINUE=1. fbwrite runs as the on-console user's uid (FBW_UID, default the first
# kCGSSessionUserIDKey in IOConsoleUsers, 88 at the login window): the shared client maps VRAM only for a task whose
# uid is an on-console user's (clientHasPrivilege "local", IOFramebufferSharedUserClient::clientMemoryForType);
# plain root over ssh gets 0xe00002c2. Without FBW_UID the console user is re-read before each fbwrite phase, since the
# owner may log in during a session (H5 R1 started at the login window as uid 88 and its fbwrite then failed). FBW_ARGS passes the frame to fbwrite (default: the only IOFramebuffer,
# 1024x768 at 4096 bytes per row, offset 0; for an IONDRV VRAM range larger than the frame run `fbwrite info 1`
# first and give -o). Output: fbwrite-w.txt, fbwrite-scroll.txt next to cfgread.txt.
#
# Streams pmap (0x0170), MP (0x0190) and physical-read (0x01aa) events to a
# file, and aggregates every timed 00:02.0 ECAM read in DTrace (sdt physread
# fires for reads longer than phyreadmaxus, here 1 us).
PROFILE=${1:-desktop}
case "$PROFILE" in
desktop) TOTAL=1200 ;;
fbwrite) FBW_SECS=${FBW_SECS:-180}; TOTAL=$((180 + 2 * FBW_SECS)) ;;
reads) TOTAL=300 ;;
*) echo "usage: $0 [desktop|fbwrite|reads]" >&2; exit 2 ;;
esac
# This XNU experiment consumes timed physical-read events. Check before starting its multi-minute recorders.
running=" $(sysctl -n kern.bootargs) "
for token in phyreadmaxus=1 tracephyreadus=1000; do
    case "$running" in
        *" $token "*) ;;
        *) echo "physical-read capture needs $token in the running boot arguments" >&2; exit 2 ;;
    esac
done
D=/Users/Shared/i36/run
B=/Users/Shared/i36
mkdir -p "$D" && cd "$D" || exit 1
WS=$(pgrep -x WindowServer)
phase() { echo "$(date +%s) $(date +%Y-%m-%dT%H:%M:%S) $*" >> "$D/phases.txt"; }
cuid() { ioreg -d1 -k IOConsoleUsers -w0 | sed -n 's/.*"kCGSSessionUserIDKey"=\([0-9]*\).*/\1/p' | head -n 1; }
FBW_FIXED=${FBW_UID:+1}
FBW_UID=${FBW_UID:-$(cuid)}
refresh_uid() { [ -n "$FBW_FIXED" ] || FBW_UID=$(cuid); }
phase session-start ws=$WS profile=$PROFILE fbw_uid=$FBW_UID
caffeinate -d -i -t $((TOTAL + 100)) &
dtrace -q -o "$D/dtrace.txt" \
  -n 'sdt:::physread /arg1 >= 0xc0010000 && arg1 < 0xc0011000/ { @n[execname, arg1, arg2, arg3] = count(); @lat[execname] = quantize(arg0); @mx[execname] = max(arg0); }' \
  -n 'sdt:::physread /arg0 >= 1000000/ { @slow[execname, arg1] = count(); @slowmax = max(arg0); }' \
  -n "tick-$((TOTAL + 50))s { exit(0); }" > "$D/dtrace.out" 2>&1 &
DT=$!
ktrace dump -T $((TOTAL + 30)) -f S0x0170,S0x0190,S0x01aa -b 256 "$D/session.ktrace" > "$D/ktrace.out" 2>&1 &
KT=$!
( while :; do echo "$(date +%s) $(ps -o time=,%cpu= -p "$WS")"; sleep 10; done ) > "$D/ws.txt" &
WP=$!
sleep 5; phase P0-idle
sleep 55; phase P1-reads
"$B/cfgread" 0 2 0 2 $((TOTAL - 60)) > "$D/cfgread.txt" 2>&1 &
CR=$!
if [ "$PROFILE" = desktop ]; then
  sleep 240; phase P2-window
  launchctl asuser 88 "$B/draw" 450 30 0.5 > "$D/draw-P2.log" 2>&1
  phase P3-fullscreen
  launchctl asuser 88 "$B/draw" 450 30 1 > "$D/draw-P3.log" 2>&1
  phase P3-end
elif [ "$PROFILE" = fbwrite ]; then
  sleep 60; refresh_uid; phase P4-fbwrite-w fbw_uid=$FBW_UID
  # shellcheck disable=SC2086  # FBW_ARGS is a word list on purpose
  sudo -u "#$FBW_UID" "$B/fbwrite" w "$FBW_SECS" -s 200 $FBW_ARGS > "$D/fbwrite-w.txt" 2>&1
  RC=$?
  phase P4-fbwrite-w-end rc=$RC
  if [ "$RC" = 3 ] && [ "${FBW_CONTINUE:-0}" != 1 ]; then
    phase fbwrite-scroll-skipped after-stall
    sleep "$FBW_SECS"
  else
    refresh_uid; phase P5-fbwrite-scroll fbw_uid=$FBW_UID
    # shellcheck disable=SC2086
    sudo -u "#$FBW_UID" "$B/fbwrite" scroll "$FBW_SECS" -s 200 $FBW_ARGS > "$D/fbwrite-scroll.txt" 2>&1
    phase P5-fbwrite-scroll-end rc=$?
  fi
  phase P6-after
fi
wait $CR; phase reads-end
wait $KT; phase trace-end
wait $DT; kill $WP
phase session-end
