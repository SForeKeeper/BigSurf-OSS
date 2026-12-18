#!/bin/sh
# #691: Chrome with its GPU sandbox off, user-level readings on the Surface with base-system tools.
# Run from the host as the owner's user (not root):  ssh $H 'sh -s -- MODE' < tools/chrome691-check.sh
#   pre     Chrome's state; exits 3 with a STOP line when Chrome runs without --disable-gpu-sandbox
#   launch  pre, then opens the launcher and reads the GPU process at +0, +10 and +60 s
#   gpu     one reading of the browser, GPU process and renderers (after the clips)
# Never quits, signals or relaunches Chrome.
APP="/Applications/Chrome (BigSurf GPU).app"
SWITCH=--disable-gpu-sandbox

procs() { /bin/ps -xww -o pid=,args=; }
browsers() { procs | /usr/bin/grep -E '^ *[0-9]+ /[^ -][^-]*/Google Chrome\.app/Contents/MacOS/Google Chrome( |$)'; }
gpu_lines() { procs | /usr/bin/grep -F 'Google Chrome Helper' | /usr/bin/grep -e '--type=gpu-process'; }
has() { /usr/bin/grep -q -E -e " $1( |\$)"; }

pre() {
    if [ ! -x "$APP/Contents/MacOS/ChromeGPULauncher" ]; then
        echo "PRE STOP: $APP is not installed"; exit 3
    fi
    b=$(browsers)
    if [ -z "$b" ]; then echo "PRE ok: Chrome is not running"; return; fi
    out=$(echo "$b" | while read -r pid rest; do
        if echo " $rest" | has "$SWITCH"; then echo "PRE ok: Chrome pid $pid runs with $SWITCH"
        else echo "PRE STOP: Chrome pid $pid runs without $SWITCH; the owner quits Chrome (Command-Q) first"; fi
    done)
    echo "$out"
    case "$out" in *STOP*) exit 3 ;; esac
}

gpu_reading() {  # $1 label
    g=$(gpu_lines)
    n=$(printf '%s' "$g" | /usr/bin/grep -c .)
    pid=$(echo "$g" | /usr/bin/awk 'NR==1 {print $1}')
    sw=no; echo "$g" | has "$SWITCH" && sw=yes
    gl=; echo "$g" | /usr/bin/grep -q -e '--use-gl=disabled' && gl=' use-gl=disabled'
    echo "GPU $1: processes=$n pid=${pid:-none} sandbox-off=$sw$gl"
    echo "$g" | /usr/bin/cut -c1-400
}

readings() {
    b=$(browsers); echo "BROWSER: $(echo "$b" | /usr/bin/cut -c1-300)"
    gpu_reading "$1"
    r=$(procs | /usr/bin/grep -e '--type=renderer' | /usr/bin/grep -c -e '--disable-gpu-compositing')
    echo "RENDERERS with --disable-gpu-compositing: $r"
}

case "$1" in
pre) pre ;;
launch)
    pre || exit 3
    /usr/bin/open "$APP" || { echo "LAUNCH FAIL: open returned $?"; exit 4; }
    i=0; while [ $i -lt 30 ] && [ -z "$(gpu_lines)" ]; do /bin/sleep 1; i=$((i + 1)); done
    readings t+0; p0=$(gpu_lines | /usr/bin/awk 'NR==1 {print $1}')
    /bin/sleep 10; gpu_reading t+10; p1=$(gpu_lines | /usr/bin/awk 'NR==1 {print $1}')
    /bin/sleep 50; readings t+60; p2=$(gpu_lines | /usr/bin/awk 'NR==1 {print $1}')
    if [ -n "$p0" ] && [ "$p0" = "$p1" ] && [ "$p1" = "$p2" ]; then echo "GPU STABLE pid=$p0"
    else echo "GPU CHANGED pids: ${p0:-none} ${p1:-none} ${p2:-none}"; fi ;;
gpu) readings now ;;
*) echo "usage: sh -s -- pre|launch|gpu"; exit 2 ;;
esac
