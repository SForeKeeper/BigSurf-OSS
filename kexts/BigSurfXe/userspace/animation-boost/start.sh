#!/bin/sh
# A root LaunchDaemon starts once on ordinary boots. In hint mode enter the
# console session so that AX, NSWorkspace and the event tap observe its Dock.
set -eu
case " $(/usr/sbin/sysctl -n kern.bootargs) " in
    *" bigsurf-gpu-animation-boost=1 "*) ;;
    *) exit 0 ;;
esac
uid=$(/usr/bin/stat -f %u /dev/console)
[ "$uid" -ge 501 ] || exit 1
exec /bin/launchctl asuser "$uid" '/Library/Application Support/BigSurf/AnimationBoost/animation-boost' "$(/usr/bin/id -un "$uid")"
