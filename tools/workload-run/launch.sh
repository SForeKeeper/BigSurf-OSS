#!/bin/sh
# launch.sh (#757): root, on the Surface, through `tools/surface.py root-script`. tools/workload-run.py has copied
# tools/workload-run/ and this run's params.sh into /tmp/workload-run; this starts protocol.sh detached (nohup), so an
# ssh drop (Wi-Fi) does not end the run, and returns at once. The host polls /Users/Shared/workload-run/state.
X=/tmp/workload-run
[ -f $X/params.sh ] && [ -f $X/protocol.sh ] || { echo "launch: $X/params.sh or protocol.sh missing"; exit 1; }
nohup /bin/bash $X/protocol.sh $X/params.sh > $X/protocol.out 2>&1 < /dev/null &
echo "launch: protocol pid $!"
