#!/bin/bash
# settings.sh DIR T0 PARAMS: root, on the Surface, called by run007.sh before up T0.
# T0 open System Settings; window lists and screenshots back to back to T0+6; T0+7.5 click Appearance;
# screenshots to +5 s; T0+15.5 BigSurfGUI `quit "System Settings"` (named quit, never a generic frontmost key).
# Every helper reply carries tick_before/tick_after (mach_absolute_time); settings.log records them beside up-times.
D=${1:?DIR}; T0=${2:?T0}; . "${3:?PARAMS}"; cd "$D"
at() { awk "BEGIN{print $T0 + $1}"; }
G=${WR_GUI:-/Users/$WR_USER/Applications/BigSurfGUI.app/Contents/MacOS/BigSurfGUI}
g() { if [ "$(id -un)" = "$WR_USER" ]; then "$G" "$@"; else sudo -u "$WR_USER" "$G" "$@"; fi; }
bt=$(sysctl -n kern.boottime 2>/dev/null | sed -E 's/^\{ sec = ([0-9]+),.*/\1/')
if [ -z "$bt" ]; then
  if [ -n "${SURFACE_DOUBLE_ROOT:-}" ]; then bt=$(date +%s); else echo "kern.boottime read came back empty" >&2; exit 1; fi
fi
now() { perl -MTime::HiRes=time -e "printf '%.3f', time-$bt"; }
until_up() { perl -MTime::HiRes=time,sleep -e "my \$d=$1-(time-$bt); sleep(\$d) if \$d>0"; }
note() { echo "$(now) $*" >> settings.log; }
ticks() { grep -o '"ok":[a-z]*\|"error":"[^"]*"\|"tick_before":[0-9]*\|"tick_after":[0-9]*' | tr '\n' ' '; }
shot() { note "shot $1 $(g screenshot $D/$1.png | ticks)"; }
wins() { r=$(g windows); n=$(printf '%s' "$r" | grep -oE '"layer":0,"name":"[^"]*","owner":"System Settings"' | wc -l | tr -d ' ')
         note "windows $1 settings_windows=$n $(printf '%s' "$r" | ticks)"; }
until_up $T0
note "open $(g open -a 'System Settings' | ticks)"
# The helper serves one request at a time and a screenshot takes ~0.65 s: a window list and a shot per pass, back to
# back, named by the offset at which the pass started.
while [ "$(awk "BEGIN{print ($(now) < $(at 6))}")" = 1 ]; do
  o=$(awk "BEGIN{printf \"%.1f\", $(now)-$T0}"); wins open+$o; shot open+${o}s
done
PID=$(pgrep -x "System Settings" | head -1); note "pid=$PID"
H=$(g status | perl -MJSON::PP -0ne 'print decode_json($_)->{points}[1]')
g ax $PID 9 > ax.json
# Appearance in the sidebar (on screen, below the title bar); run-004 boot B found it at 479 644.
perl -MJSON::PP -0ne '
  my $d = decode_json($_);
  for my $n (@{$d->{nodes}}) { next unless ($n->{role}//"") eq "AXStaticText" && ($n->{value}//"") eq "Appearance" && $n->{frame} && $n->{frame}[2] > 0;
    my ($x,$y,$w,$h) = @{$n->{frame}}; next unless $y > 30 && $y + $h < '"$H"' - 8; printf "%d %d\n", $x+$w/2, $y+$h/2; last }' ax.json > appearance.txt 2>/dev/null
read X Y < appearance.txt
if [ -z "$X" ]; then X=479; Y=644; note "appearance not in ax.json; run-004 position $X $Y"; else note "appearance at $X $Y (ax)"; fi
until_up $(at 7.5)
note "click Appearance $X $Y $(g click $X $Y | ticks)"
t0=$(now)
while [ "$(awk "BEGIN{print ($(now) < $t0 + 5)}")" = 1 ]; do
  o=$(awk "BEGIN{printf \"%.1f\", $(now)-$t0}"); shot click+${o}s
done
until_up $(at 15.5)
wait
note "quit $(g quit "System Settings" 5 | grep -o '"[a-z_]*":[a-z0-9]*' | tr '\n' ' ')"
sleep 1.5; pgrep -x "System Settings" > /dev/null && note "still running" || note "quit ok"
