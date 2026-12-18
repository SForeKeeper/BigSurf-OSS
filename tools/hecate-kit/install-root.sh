#!/bin/sh
# Installs a Hecate host kit from tools/kit-hecate-x86.sh on the Surface (#486 #489 #493). Run as root
# (tools/surface.py root-script) after the kit directory was copied to $K.
# Puts the host at /opt/bigsurf-hecate (the previous tree is kept as /opt/bigsurf-hecate.old), the owner's
# config at ~$U/.config/sunshine/bigsurf-hecate.conf (software encoder unless MODE=vaapi; an existing one
# is kept) and the LaunchAgent org.bigsurf.hecate in ~$U/Library/LaunchAgents. It does not start the host.
# The account is the first argument, else $U, else the console user (root-script pipes the script to sh, so
# there it is U=<name> or the logged-in user); with none of them, or root, it refuses to run.
# --check validates the copied kit and signatures without reading an account or changing the host.
set -eu
K=${K:-/Users/Shared/hecate-kit}
MODE=${MODE:-software}

validate_tree() {
  tree=$1
  # Privacy decisions are attached to the signed executable identity. Refuse a package that restores CMake's
  # commit-named symlink or carries an invalid signature before it can replace the rollback tree.
  [ -f "$tree/bin/sunshine" ] && [ ! -L "$tree/bin/sunshine" ] || {
    echo "install-root.sh: sunshine must be a real file at the stable path" >&2; return 3;
  }
  [ -z "$(find "$tree/bin" -maxdepth 1 -name 'sunshine-*' -print -quit)" ] || {
    echo "install-root.sh: versioned sunshine executable remains in kit" >&2; return 3;
  }
  codesign --verify --strict "$tree/bin/sunshine"
  codesign --verify --strict "$tree/bin/hecate-privacy-helper"
  host_id=$(codesign -d --verbose=4 "$tree/bin/sunshine" 2>&1 | sed -n 's/^Identifier=//p')
  helper_id=$(codesign -d --verbose=4 "$tree/bin/hecate-privacy-helper" 2>&1 | sed -n 's/^Identifier=//p')
  [ "$host_id" = dev.lizardbyte.sunshine ] || { echo "install-root.sh: unexpected host signing identifier $host_id" >&2; return 3; }
  [ "$helper_id" = org.bigsurf.hecate.privacy-helper ] || { echo "install-root.sh: unexpected privacy helper signing identifier $helper_id" >&2; return 3; }
}

if [ "${1:-}" != --check ]; then
  U=${1:-${U:-$(stat -f %Su /dev/console 2>/dev/null || true)}}
  case "$U" in
    ''|root) echo "install-root.sh: name the account (argument or U=<name>); nobody is logged in at the console" >&2; exit 2 ;;
  esac
  H=$(dscl . -read "/Users/$U" NFSHomeDirectory 2>/dev/null | awk '{print $2}')
  [ -n "$H" ] && [ -d "$H" ] || { echo "install-root.sh: account $U has no home directory" >&2; exit 2; }
fi

cd "$K"
shasum -a 256 -c SHA256SUMS
if [ "${1:-}" = --check ]; then
  temp=$(mktemp -d)
  trap 'rm -rf "$temp"' EXIT HUP INT TERM
  tar -xf opt-bigsurf-hecate.tar -C "$temp"
  validate_tree "$temp"
  plutil -lint org.bigsurf.hecate.plist
  echo "HECATE-KIT-CHECKED $(cat "$temp/BUILD")"
  exit 0
fi
rm -rf /opt/bigsurf-hecate.new
mkdir -p /opt/bigsurf-hecate.new
tar -xf opt-bigsurf-hecate.tar -C /opt/bigsurf-hecate.new
validate_tree /opt/bigsurf-hecate.new
chown -R root:wheel /opt/bigsurf-hecate.new
if [ -d /opt/bigsurf-hecate ]; then rm -rf /opt/bigsurf-hecate.old; mv /opt/bigsurf-hecate /opt/bigsurf-hecate.old; fi
mv /opt/bigsurf-hecate.new /opt/bigsurf-hecate
mkdir -p "$H/.config/sunshine" "$H/Library/LaunchAgents" /Users/Shared/bigsurf-hecate
[ -f "$H/.config/sunshine/bigsurf-hecate.conf" ] || cp "/opt/bigsurf-hecate/etc/$MODE.conf" "$H/.config/sunshine/bigsurf-hecate.conf"
sed "s#@HOME@#$H#g" org.bigsurf.hecate.plist >"$H/Library/LaunchAgents/org.bigsurf.hecate.plist"
chown "$U" "$H/.config" "$H/.config/sunshine" "$H/.config/sunshine/bigsurf-hecate.conf" "$H/Library/LaunchAgents/org.bigsurf.hecate.plist" /Users/Shared/bigsurf-hecate
plutil -lint "$H/Library/LaunchAgents/org.bigsurf.hecate.plist"
echo "HECATE-INSTALLED $(cat /opt/bigsurf-hecate/BUILD) mode=$(sed -n 's/^encoder = //p' "$H/.config/sunshine/bigsurf-hecate.conf")"
