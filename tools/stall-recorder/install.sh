#!/bin/sh
# install.sh (#502): run as root on the Surface (tools/surface.py root-script) after the build directory was copied to
# /tmp/bigsurf-stall/. Installs the recorder and its LaunchDaemon and starts it; it then runs from every boot.
# Remove: launchctl bootout system/org.bigsurf.stall; rm /Library/LaunchDaemons/org.bigsurf.stall.plist
#         /usr/local/libexec/bigsurf-stall (the log in /var/log/bigsurf-stall/ stays).
set -eu
S=/tmp/bigsurf-stall
cd "$S"
shasum -a 256 -c SHA256SUMS
mkdir -p /usr/local/libexec /var/log/bigsurf-stall
chmod 0755 /var/log/bigsurf-stall
launchctl bootout system/org.bigsurf.stall 2>/dev/null || true
install -m 0755 -o root -g wheel bigsurf-stall /usr/local/libexec/bigsurf-stall
install -m 0644 -o root -g wheel org.bigsurf.stall.plist /Library/LaunchDaemons/org.bigsurf.stall.plist
launchctl bootstrap system /Library/LaunchDaemons/org.bigsurf.stall.plist
sleep 2
launchctl print system/org.bigsurf.stall | grep -E '^\s*(state|pid|last exit code) ='
tail -n 3 /var/log/bigsurf-stall/stall.log
