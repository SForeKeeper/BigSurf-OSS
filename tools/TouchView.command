#!/bin/sh
# TouchView: live view of what the Flex touchpad driver receives (#403).
# Enable with boot argument bigsurf-touch-diag=1 and reboot, then double-click on the Surface. Base system only: sh, ioreg, awk, sleep, stty.
# Reads MultitouchLive from the TypeCoverHID instance whose Transport is
# "Bluetooth Low Energy" and HIDIdleTime from IOHIDSystem every 0.05 s.
#   TouchView.command --once FILE...  render one poll per captured ioreg FILE
#                                     (each with a PARSED line); host check.
# MultitouchLive layout (VoodooI2CMultitouchHIDEventDriver::publishLive):
#   [0] frame [1] ms [2] count [3] max x [4] max y [5] transitions
#   [6..17] 2 contacts x (id tip conf palm x y)
#   [18..49] 8 transitions x (id down ms frame), oldest first
#   [50..51] 2 contacts x hardware ID handed to VoodooInput
#   [52] frames handed on under 1 ms after the previous one (MT2 time)
#   [53..54] MT2 and arrival us from the latest touch-down to the next frame
# STALL? needs a contact whose x/y changed in the last 300 ms while macOS
# idle is over 300 ms; a motionless finger shows "finger resting".

PROG='
function now_s(  t) { srand(); t = srand(); return t }
function clr(c) { return "\033[" c "m" }
function put(r, c, s) { if (r >= 0 && r < H && c >= 0 && c < W) cell[r, c] = s }
function logline(ms, s) {
    logs[logn % 8] = sprintf("%10d  %s", ms, s); logn++
}
function bigdigit(d, row,   f) {
    # 3-row block font, 3 cells wide
    split("█▀█| ▀█|▀▀█|▀▀█|█ █|█▀▀|█▀▀|▀▀█|█▀█|█▀█", t0, "|")
    split("█ █|  █|▄▀▀| ▀▄|▀▀█|▀▀▄|█▀▄|  █|█▀█|▀▀█", t1, "|")
    split("▀▀▀|  ▀|▀▀▀|▀▀▀|  ▀|▀▀▀|▀▀▀|  ▀|▀▀▀|▀▀▀", t2, "|")
    if (row == 0) f = t0[d + 1]; else if (row == 1) f = t1[d + 1]; else f = t2[d + 1]
    return f
}
function fit(s, n) { while (length(s) < n) s = s " "; return s }
function poll(   i, n, v, a, k, id, down, ms, fr, key, r, c, line, s, col, gap,
                 rate, oldest, j, tip, conf, palm, x, y, mx, my, avail, A, base,
                 out, stall, resting, moving, idle, fresh, cnt, cur, sid, dur, nf, short, lbl, age, trow, tcol) {
    polls++
    t = now_s()
    if (t != last_sec) { if (last_sec) poll_ms = int(1000 / (polls - sec_polls)); last_sec = t; sec_polls = polls }
    if (!poll_ms) poll_ms = 60
    idle = int(idle_ns / 1000000)
    n = split(live, v, ",")
    fresh = 0
    if (n >= 18) {
        if (v[2] != cur_ms || v[1] != cur_frame) fresh = 1
        if (fresh) {
            if (cur_ms && cur_count > 0 && v[2] - cur_ms > 100)
                logline(v[2], sprintf("GAP %d ms", v[2] - cur_ms))
            if (cur_frame && v[3] != cur_count)
                logline(v[2], sprintf("count %d -> %d", cur_count, v[3]))
            prev_frame = cur_frame
            cur_frame = v[1]; cur_ms = v[2]; cur_count = v[3]
            if (v[4] > 0) maxx = v[4]; if (v[5] > 0) maxy = v[5]
            hist_ms[histn % 64] = cur_ms; hist_fr[histn % 64] = cur_frame; histn++
            polls_since = 0
            # transitions, oldest first; log the ones not seen yet
            for (i = 0; i < v[6] && i < 8; i++) {
                base = 19 + i * 4
                id = v[base]; down = v[base + 1]; ms = v[base + 2]; fr = v[base + 3]
                key = fr ":" id ":" down
                if (key in seen || fr <= seen_floor) continue
                seen[key] = 1
                if (down) {
                    down_ms[id] = ms; down_fr[id] = fr
                    logline(ms, sprintf("down  id %d", id))
                } else {
                    dur = (id in down_ms) ? ms - down_ms[id] : -1
                    nf = (id in down_fr) ? fr - down_fr[id] : -1
                    short = (dur >= 0 && (dur < 150 || nf < 8)) ? "  SHORT" : ""
                    logline(ms, sprintf("lift  id %d  %d ms  %d frames%s", id, dur, nf, short))
                    delete down_ms[id]; delete down_fr[id]
                }
            }
            if (v[6] == 8) seen_floor = v[19 + 3] - 1
        } else polls_since++
    }
    now = cur_ms + polls_since * poll_ms
    gap = cur_ms ? now - cur_ms : 0
    # frames in the last second
    rate = 0; oldest = -1
    for (j = 0; j < 64 && j < histn; j++) {
        k = (histn - 1 - j) % 64
        if (hist_ms[k] < now - 1000) { oldest = k; break }
    }
    if (cur_ms && now - cur_ms <= 1000) {
        if (oldest >= 0) rate = cur_frame - hist_fr[oldest]
        else if (histn) rate = cur_frame - hist_fr[(histn >= 64 ? histn % 64 : 0)]
    }
    # contacts in this sample
    cnt = 0; tip_any = 0
    for (i = 0; i < 2; i++) {
        base = 7 + i * 6
        sid[i] = v[base]; stip[i] = v[base + 1]; sconf[i] = v[base + 2]; spalm[i] = v[base + 3]
        sx[i] = v[base + 4]; sy[i] = v[base + 5]; spath[i] = (n >= 52) ? v[51 + i] : "-"
        if (i < cur_count && n >= 18) { cnt++; if (stip[i]) tip_any = 1 }
    }
    # the last time each touching contact moved (by its frame clock)
    moving = 0
    if (!tip_any) { delete mv_x; delete mv_y; delete mv_ms }
    for (i = 0; i < cnt; i++) {
        id = sid[i]
        if (!stip[i]) { delete mv_x[id]; delete mv_y[id]; delete mv_ms[id]; continue }
        if (fresh && (!(id in mv_x) || mv_x[id] != sx[i] || mv_y[id] != sy[i])) {
            if (id in mv_x) mv_ms[id] = cur_ms
            mv_x[id] = sx[i]; mv_y[id] = sy[i]
        }
        if ((id in mv_ms) && now - mv_ms[id] <= 300) moving = 1
    }
    # STALL?: a contact moved in the last 300 ms and macOS idle is over 300 ms
    stall = moving && idle > 300
    resting = tip_any && !stall && idle > 300
    if (stall && !in_stall) logline(cur_ms, sprintf("STALL?  macOS idle %d ms, frames %d/s", idle, rate))
    in_stall = stall
    if (dbg) printf "PARSED frame=%d ms=%d count=%d maxx=%d maxy=%d trans=%d c0=%s/%s/%s/%s/%s/%s c1=%s/%s/%s/%s/%s/%s idle=%d state=%s\n", \
        v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15], v[16], v[17], v[18], idle, \
        (stall ? "stall" : (resting ? "resting" : "-"))

    # pad geometry: real aspect ratio, cells about twice as tall as wide
    mx = maxx ? maxx : 1000; my = maxy ? maxy : 600
    A = mx / my
    avail = rows - 22; if (avail < 6) avail = 6
    H = avail; W = int(2 * A * H + 0.5)
    if (W > cols - 4) { W = cols - 4; H = int(W / (2 * A) + 0.5) }
    if (W < 12) W = 12; if (H < 4) H = 4
    delete cell
    # trails: fading dots in the contact colour
    for (i = 0; i < cnt; i++) {
        id = sid[i]
        if (!stip[i]) continue
        c = int(sx[i] * (W - 3) / mx); r = int(sy[i] * (H - 2) / my)
        col = spalm[i] ? "35" : (sconf[i] ? "32" : "33")
        if (fresh && (tr_n[id] == 0 || tr_r[id, (tr_n[id] - 1) % 6] != r || tr_c[id, (tr_n[id] - 1) % 6] != c)) {
            tr_r[id, tr_n[id] % 6] = r; tr_c[id, tr_n[id] % 6] = c; tr_n[id]++
        }
        tr_col[id] = col
    }
    for (id in tr_n) {
        for (j = 1; j < 6 && j < tr_n[id]; j++) {
            k = (tr_n[id] - 1 - j) % 6
            put(tr_r[id, k] + 1, tr_c[id, k] + 1, clr((j < 3 ? "" : "2;") tr_col[id]) (j < 3 ? "•" : "·") clr(0))
        }
    }
    # lifted last poll: a grey outline for one poll
    for (id in last_r) {
        live_now = 0
        for (i = 0; i < cnt; i++) if (sid[i] == id && stip[i]) live_now = 1
        if (!live_now && !(id in gone)) {
            r = last_r[id]; c = last_c[id]
            put(r, c, clr(90) "┌"); put(r, c + 1, (id % 10) ""); put(r, c + 2, "┐" clr(0))
            put(r + 1, c, clr(90) "└"); put(r + 1, c + 1, "─"); put(r + 1, c + 2, "┘" clr(0))
            gone[id] = 1; delete tr_n[id]
        } else if (!live_now) { delete last_r[id]; delete last_c[id]; delete gone[id] }
    }
    for (i = 0; i < cnt; i++) {
        if (!stip[i]) continue
        id = sid[i]
        c = int(sx[i] * (W - 3) / mx); r = int(sy[i] * (H - 2) / my)
        col = spalm[i] ? "35" : (sconf[i] ? "32" : "33")
        lbl = (id % 10) ""
        put(r, c, clr(col) "█"); put(r, c + 1, clr("7;" col) lbl clr(0) clr(col)); put(r, c + 2, "█" clr(0))
        put(r + 1, c, clr(col) "█"); put(r + 1, c + 1, "█"); put(r + 1, c + 2, "█" clr(0))
        last_r[id] = r; last_c[id] = c; delete gone[id]
    }

    out = "\033[H"
    # header: big finger count, rate, gap, frame
    for (j = 0; j < 3; j++) {
        line = (j == 1 ? clr(1) " FINGERS: " clr(0) : "          ") clr(1) bigdigit(cnt > 9 ? 9 : cnt, j) clr(0)
        if (j == 0) line = line sprintf("   frame %d", cur_frame)
        if (j == 1) line = line sprintf("   %d frames/s   gap %d ms", rate, gap)
        if (j == 2) line = line sprintf("   tips %s%s   max %dx%d", (cnt > 0 ? stip[0] : "-"), (cnt > 1 ? stip[1] : "-"), maxx, maxy)
        out = out line "\033[K\n"
    }
    if (n < 18 && !cur_frame) out = out " No live data: set boot argument bigsurf-touch-diag=1 and reboot.\033[K\n"
    s = sprintf("macOS input idle: %d ms", idle)
    if (stall) out = out clr("1;97;41") "  STALL?  finger down, frames arriving, macOS idle " idle " ms  " clr(0) "  " s "\033[K\n"
    else if (resting) out = out " " s "  (finger resting)\033[K\n"
    else out = out " " s "\033[K\n"
    # pad
    line = " ┌"; for (c = 0; c < W; c++) line = line "─"; out = out line "┐\033[K\n"
    for (r = 0; r < H; r++) {
        line = " │"
        for (c = 0; c < W; c++) line = line (((r, c) in cell) ? cell[r, c] : " ")
        out = out line "│\033[K\n"
    }
    line = " └"; for (c = 0; c < W; c++) line = line "─"; out = out line "┘\033[K\n"
    # contact table
    out = out clr(1) " slot   id  tip conf palm      x      y  frames     ms  path" clr(0) "\033[K\n"
    for (i = 0; i < 2; i++) {
        if (i < cnt) {
            id = sid[i]
            nf = (stip[i] && (id in down_fr)) ? cur_frame - down_fr[id] : 0
            dur = (stip[i] && (id in down_ms)) ? now - down_ms[id] : 0
            out = out sprintf("   %d  %4d  %3d %4d %4d %6d %6d  %6d %6d  %4s", i, id, stip[i], sconf[i], spalm[i], sx[i], sy[i], nf, dur, spath[i]) "\033[K\n"
        } else out = out sprintf("   %d     -", i) "\033[K\n"
    }
    # log, oldest first
    out = out clr(1) " events (ms)" clr(0) "\033[K\n"
    for (j = 0; j < 8; j++) {
        k = logn - 8 + j
        out = out " " ((k >= 0) ? logs[k % 8] : "") "\033[K\n"
    }
    printf "%s\033[J", out
    fflush()
}
/^@@POLL/ { rows = $2 + 0; cols = $3 + 0; if (!rows) rows = 50; if (!cols) cols = 100
            live = ""; idle_ns = 0; obj_live = ""; obj_ble = 0; next }
/\+-o / { if (obj_ble && obj_live != "") live = obj_live; obj_live = ""; obj_ble = 0; next }
/"Transport" = "Bluetooth Low Energy"/ { obj_ble = 1; next }
/"MultitouchLive" = \(/ { s = $0; sub(/.*"MultitouchLive" = \(/, "", s); sub(/\).*/, "", s); obj_live = s; next }
/"HIDIdleTime" = / { s = $0; sub(/.*"HIDIdleTime" = /, "", s); idle_ns = s + 0; next }
/^@@END/ { if (obj_ble && obj_live != "") live = obj_live; poll() }
'

if [ "$1" = "--once" ]; then
    shift
    for f in "$@"; do echo "@@POLL 50 100"; /bin/cat "$f"; echo "@@END"; done | /usr/bin/awk -v dbg=1 "$PROG"
    exit $?
fi

trap 'printf "\033[?25h\033[0m\n"; exit 0' INT TERM HUP
printf "\033[?25l\033[2J"
size="50 100"
n=0
while :; do
    if [ $((n % 20)) -eq 0 ]; then
        size=$(/bin/stty size </dev/tty 2>/dev/null) || size="50 100"
    fi
    n=$((n + 1))
    echo "@@POLL $size"
    /usr/sbin/ioreg -r -d 1 -w 0 -k MultitouchLive
    /usr/sbin/ioreg -r -d 1 -w 0 -c IOHIDSystem -k HIDIdleTime
    echo "@@END"
    /bin/sleep 0.05
done | /usr/bin/awk "$PROG"
