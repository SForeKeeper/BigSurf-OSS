#!/bin/sh
# ws-ca.d.sh OUT [SECONDS] [APP]: root, on the Surface (SIP off). Two dtrace passes of SECONDS (default 10) each
# over WindowServer and one client app (default TextEdit, the frontmost app if TextEdit is not running), no -C:
#   OUT/dtrace-verified.txt   probes whose functions appear in WindowServer's sample of this build (25G241,
#                              runI/powB/ws.sample.txt): render-loop counts per second, client commits received,
#                              the client's own CA commits, CPU samples by process and WindowServer's hottest functions.
#   OUT/dtrace-unverified.txt wildcards over names not seen in a sample of this build (-Z: an empty match is allowed):
#                              CA::Render animation code in WindowServer, NSTextInsertionIndicator in the client.
# Reading: ws_render ~ flips/s with client_commit ~ 1/s means the animation runs inside WindowServer (committed once a
# second); client_commit ~ flips/s means the client drives every frame.
OUT=${1:?OUT dir}; SEC=${2:-10}; APP=${3:-TextEdit}
WS=$(pgrep -x WindowServer | head -1)
CL=$(pgrep -x "$APP" | head -1)
if [ -z "$CL" ]; then
    FRONT=$(launchctl asuser "$(id -u "$(stat -f %Su /dev/console)")" lsappinfo info -only pid "$(launchctl asuser "$(id -u "$(stat -f %Su /dev/console)")" lsappinfo front)" 2>/dev/null | sed -E 's/.*=([0-9]+).*/\1/')
    CL=${FRONT:-$WS}; APP="front(pid $CL)"
fi
echo "ws=$WS client=$APP pid=$CL seconds=$SEC" > "$OUT/dtrace-pids.txt"

dtrace -q -Z -n "
pid$WS:QuartzCore:CARenderUpdateBegin2:entry { @n[\"ws CARenderUpdateBegin2\"] = count(); }
pid$WS:QuartzCore:CARenderUpdateAddContext2:entry { @n[\"ws CARenderUpdateAddContext2\"] = count(); }
pid$WS:QuartzCore:CARenderUpdateFinish:entry { @n[\"ws CARenderUpdateFinish\"] = count(); }
pid$WS:QuartzCore:CARenderOGLRenderDisplayWithOptions:entry { @n[\"ws_render CARenderOGLRenderDisplayWithOptions\"] = count(); }
pid$WS:QuartzCore:*CmdStreamMsg*run*:entry { @n[\"ws client_commit CA::Render::Server::CmdStreamMsg::run\"] = count(); }
pid$WS:QuartzCore:*apply_streams*:entry { @n[\"ws CA::Render::Context::apply_streams\"] = count(); }
pid$WS:SkyLight:CGXUpdateDisplay:entry { @n[\"ws CGXUpdateDisplay\"] = count(); }
pid$WS:SkyLight:*prepare_coreanimation*:entry { @n[\"ws WS::Updater::prepare_coreanimation\"] = count(); }
pid$CL:QuartzCore:*commit_transaction*:entry { @n[\"client CA::Context::commit_transaction\"] = count(); }
profile-997 /pid == $WS/ { @f[ufunc(arg1)] = count(); }
profile-997 /arg1/ { @p[execname] = count(); }
tick-${SEC}s {
    normalize(@n, $SEC); printf(\"== per second over $SEC s\\n\"); printa(\"%-70s %@8d\\n\", @n);
    trunc(@p, 15); printf(\"== CPU samples (997 Hz, user mode) by process\\n\"); printa(\"%-30s %@8d\\n\", @p);
    trunc(@f, 40); printf(\"== WindowServer user functions\\n\"); printa(@f);
    exit(0);
}" > "$OUT/dtrace-verified.txt" 2>&1
echo "verified rc $?" >> "$OUT/dtrace-pids.txt"

dtrace -q -Z -n "
pid$WS:QuartzCore:*Render*nimation*:entry { @a[probefunc] = count(); }
objc$CL:NSTextInsertionIndicator*::entry { @a[strjoin(probemod, strjoin(\" \", probefunc))] = count(); }
tick-${SEC}s { normalize(@a, $SEC); trunc(@a, 40); printf(\"== per second over $SEC s\\n\"); printa(\"%-110s %@8d\\n\", @a); exit(0); }
" > "$OUT/dtrace-unverified.txt" 2>&1
echo "unverified rc $?" >> "$OUT/dtrace-pids.txt"
