// SPDX-License-Identifier: BSD-3-Clause
// Ace S10: the frame meter's arithmetic (FrameMeterCore.swift): the flip dump read back, new flips taken across
// readings (a full ring, flips lost between readings, a bridge restart, the sample seq wrapping), the last second's
// interval statistics and period buckets at 120 and 60 Hz, pauses, the meter's own flips, and the app words the
// plugin packs (vectors from userspace/BigSurfMetal/tests/LiveChannelTests.c's layout).

import Foundation

var checks = 0
func expect(_ ok: Bool, _ what: String, line: Int = #line) {
    checks += 1
    if !ok { print("FAIL line \(line): \(what)"); exit(1) }
}

let MS: UInt64 = 1_000_000
let P120: UInt64 = 8_333_333, P60: UInt64 = 16_666_667

/// A FlipDump as the kernel writes it: header, then 32-byte samples (tick, seq, total_us, 8 u16).
func dump(recorded: UInt64, ticks: [UInt64], seq0: UInt32 = 1) -> [UInt8] {
    var b = [UInt8]("BSXF".utf8)
    func put32(_ v: UInt32) { for i in 0..<4 { b.append(UInt8((v >> (8 * UInt32(i))) & 0xff)) } }
    func put64(_ v: UInt64) { for i in 0..<8 { b.append(UInt8((v >> (8 * UInt64(i))) & 0xff)) } }
    put32(1); put32(32); put32(32); put32(UInt32(ticks.count)); put32(0); put64(recorded)
    for (i, t) in ticks.enumerated() { put64(t); put32(seq0 &+ UInt32(i)); put32(900); for _ in 0..<8 { b.append(0); b.append(0) } }
    return b
}

@main
struct FrameMeterTests {
    static func main() {
        // The dump and the last-flip reading.
        let d = dump(recorded: 5, ticks: [10, 20, 30])
        let p = FrameMeterCore.parseDump(d)
        expect(p?.recorded == 5 && p?.ticks == [10, 20, 30], "dump read back")
        expect(FrameMeterCore.parseDump(Array(d.prefix(40))) == nil, "a short dump is refused")
        expect(FrameMeterCore.parseDump([UInt8](repeating: 0, count: 64)) == nil, "no magic")
        var last = [UInt8](repeating: 0, count: 40); last[0] = 7; last[8] = 0x40
        expect(FrameMeterCore.parseLast(last)! == (7, 0x40), "flip last")

        // New flips: the first reading takes the ring; then `recorded` decides; a full ring still yields its new flips.
        var t = FlipTracker()
        expect(t.ingest(recorded: 3, ticks: [1, 2, 3]) == 3, "first reading")
        expect(t.ingest(recorded: 3, ticks: [1, 2, 3]) == 0, "unchanged")
        expect(t.ingest(recorded: 5, ticks: [2, 3, 4, 5]) == 2 && t.flips == [1, 2, 3, 4, 5], "two new")
        expect(t.ingest(recorded: 9005, ticks: Array(1001...9000).map(UInt64.init)) == 8000 && t.lost == 1000,
               "9000 new, 8000 in the dump: 1000 lost")
        // The bridge restarted: recorded went down; the samples since the restart are the new ones.
        expect(t.ingest(recorded: 2, ticks: [50_000, 50_001]) == 2 && t.restarts == 1 && t.flips == [50_000, 50_001], "restart")
        // seq wrapping inside the samples changes nothing (the tracker orders by `recorded` and tick).
        var w = FlipTracker()
        let wrapped = FrameMeterCore.parseDump(dump(recorded: 4, ticks: [100, 200, 300, 400], seq0: UInt32.max - 1))!
        expect(w.ingest(recorded: wrapped.recorded, ticks: wrapped.ticks) == 4 && w.flips == [100, 200, 300, 400], "seq wrap")

        // A 120 Hz second: 118 flips one period apart and one dropped frame (2P); median 8.33 ms, worst 16.67 ms.
        var flips: [UInt64] = []; var at: UInt64 = 5_000 * MS
        for i in 0..<119 { at += (i == 60 ? 2 * P120 : P120); flips.append(at) }
        let now = flips.last!
        let a = FrameMeterCore.window(flips, now: now, periodNs: P120, updates: [])
        expect(a.flips == 119 || a.flips == 118, "flips in the second: \(a.flips)")
        expect(abs(a.medianMs - 8.333) < 0.01 && abs(a.worstMs - 16.667) < 0.01, "median \(a.medianMs) worst \(a.worstMs)")
        expect(a.buckets[1] == 1 && a.buckets[2] == 0 && a.buckets[3] == 0 && a.buckets[0] == a.intervals.count - 1, "1P and one 2P")
        // The same intervals at 60 Hz: 8.33 ms rounds to 1P (one period at least), 16.67 ms is 1P, 30 ms 2P, 65 ms 4P+.
        let b = FrameMeterCore.window([0, P120, P120 + P60, P120 + P60 + 30 * MS, P120 + P60 + 95 * MS].map { $0 + 10_000 * MS },
                                      now: 10_000 * MS + P120 + P60 + 95 * MS, periodNs: P60, updates: [])
        expect(b.buckets == [2, 1, 0, 1], "60 Hz buckets \(b.buckets)")
        // A pause (an idle desktop) is counted and left out; the meter's own flip after an idle pause is set apart,
        // and so is the interval that starts at it.
        let base = 20_000 * MS
        let idle = [base, base + 500 * MS /* meter update at +499 ms */, base + 508 * MS, base + 900 * MS]
        let c = FrameMeterCore.window(idle, now: base + 900 * MS, periodNs: P120, updates: [base + 499 * MS])
        expect(c.own == 1 && c.flips == 3 && c.pauses == 1 && c.intervals.isEmpty, "own \(c.own) flips \(c.flips) pauses \(c.pauses) \(c.intervals)")
        // A flip after an update while the screen is busy (no pause before it) is an ordinary flip.
        let busy = [base, base + P120, base + 2 * P120]
        let e = FrameMeterCore.window(busy, now: base + 2 * P120, periodNs: P120, updates: [base + P120 - MS])
        expect(e.own == 0 && e.intervals.count == 2, "busy desktop")
        // Missed samples: an empty window says nothing.
        expect(FrameMeterCore.window([], now: base, periodNs: P120, updates: []) == FlipWindow(), "no flips")

        // App words (nvlv_pack): frames 30, commits 60, late 1, seq 2; enc 60000 us, gpu 110000 us; max enc 1000,
        // max gpu 20000, wait 0; late gpu 1; frame period 2P.
        let words: [UInt64] = [30 << 48 | 60 << 32 | 1 << 16 | 2, 60000 << 32 | 110000, 1000 << 48 | 20000 << 32, 1 << 52 | 2]
        let app = AppWindow(words: words)
        expect(app.frames == 30 && app.commits == 60 && app.late == 1 && app.seq == 2 && !app.warmingUp, "w0")
        expect(app.encUs == 60000 && app.gpuUs == 110000 && app.encMaxUs == 1000 && app.gpuMaxUs == 20000, "w1 w2")
        expect(app.lateGpu == 1 && app.lateNone == 0 && app.periodMultiple == 2, "w3")
        expect(abs(app.gpuMsPerFrame - 3.667) < 0.01 && abs(app.encMsPerFrame - 2) < 0.01, "per frame")
        expect(AppWindow(words: [1]).frames == 0, "short words")
        // State write gate: the first reading writes; an unchanged one never; a change waits out the second.
        var g = StateWriteGate()
        let S = 1_000 * MS
        expect(g.shouldWrite(now: 100 * S, values: [1, 0, 0, 0, 5]), "first write")
        expect(!g.shouldWrite(now: 101 * S, values: [1, 0, 0, 0, 5]) && !g.shouldWrite(now: 160 * S, values: [1, 0, 0, 0, 5]), "idle: no write")
        expect(!g.shouldWrite(now: 100 * S + 500 * MS, values: [2, 0, 0, 0, 5]), "changed inside the second waits")
        expect(g.shouldWrite(now: 101 * S, values: [2, 0, 0, 0, 5]), "changed after the second writes")
        expect(!g.shouldWrite(now: 101 * S + 600 * MS, values: [2, 1, 0, 0, 5]) && g.shouldWrite(now: 102 * S, values: [2, 1, 0, 0, 5]), "rate one per second")

        // Sparse, irregular flips on an idle desktop should leave the panel text unchanged.
        let idleRecord: [UInt64] = [400, 800, 1300, 1800, 3100, 3300, 4300].map { (10000 + UInt64($0)) * MS }
        var shown = Set<[String]>(), sawFlips = false
        for k in 0..<24 {
            let now = 10_000 * MS + UInt64(k) * 500 * MS
            let win = FrameMeterCore.window(idleRecord.filter { $0 <= now }, now: now, periodNs: P120, updates: [])
            sawFlips = sawFlips || win.flips > 0
            shown.insert(FrameMeterCore.panelLines(win, hz: 120, lost: 0))
        }
        expect(sawFlips && shown.count == 1 && shown.first![0].hasPrefix("panel   0 fps"), "idle record: one text \(shown)")
        // The loop the Surface showed: each redraw makes a flip 40 ms later (beyond 3 periods, so not recognised as
        // the meter's own). A stray flip starts it; the meter redraws once (its first text) and never again.
        var feedback: [UInt64] = [30_000 * MS + 200 * MS], lastText: [String] = [], redraws = 0
        for k in 0..<40 {
            let now = 30_000 * MS + UInt64(k) * 500 * MS
            let lines = FrameMeterCore.panelLines(FrameMeterCore.window(feedback.filter { $0 <= now }, now: now, periodNs: P120, updates: []),
                                                  hz: 120, lost: 0)
            if lines != lastText { lastText = lines; redraws += 1; feedback.append(now + 40 * MS); feedback.sort() }
        }
        expect(redraws == 1, "idle feedback: \(redraws) redraws in 20 s")
        // Motion: Chess turning at about 15 fps (65 ms apart) reads as moving.
        let turning = (0..<16).map { 40_000 * MS + UInt64($0) * 65 * MS }
        let moving = FrameMeterCore.panelLines(FrameMeterCore.window(turning, now: turning.last!, periodNs: P120, updates: []), hz: 120, lost: 0)
        expect(moving[0].hasPrefix("panel  16 fps") && moving[1].hasPrefix("periods 1:0 2:0 3:0 4+:15"), "turning \(moving)")
        expect(FrameMeterCore.panelLines(FlipWindow(), hz: 120, lost: 3)[1].hasSuffix("lost 3"), "lost flips shown")

        // The named app's line: nothing published; a torn reading; the warm-up window; numbers; an app that stopped
        // drawing (its last window stays in the notify state) reads 0 fps once the seq stops moving; drawing again.
        var at2: UInt64 = 50_000 * MS
        var tr = AppTracker()
        expect(tr.lines(name: "Chess", now: at2) == ["Chess: no Metal frames"], "not answered")
        expect(!tr.read([0, 0, 0, 0], [0, 0, 0, 0], now: at2) && tr.window == nil, "nothing published")
        var warm = words; warm[0] = 30 << 48 | 60 << 32 | 1
        var torn = warm; torn[3] = 0
        expect(!tr.read(torn, warm, now: at2) && tr.window == nil, "torn reading dropped")
        expect(tr.read(warm, warm, now: at2) && tr.lines(name: "Chess", now: at2) == ["Chess: Metal numbers warming up"], "warm-up")
        at2 += 500 * MS
        expect(!tr.read(words, words, now: at2), "second window is not a first answer")
        let live = tr.lines(name: "Chess", now: at2)
        expect(live.count == 3 && live[0] == "Chess  60 fps  120 commits/s", "numbers \(live)")
        expect(tr.lines(name: "Chess", now: at2 + 1_000 * MS) == live, "within the stale time")
        tr.read(words, words, now: at2 + 1_300 * MS)   // same seq: no new window
        expect(tr.lines(name: "Chess", now: at2 + 1_300 * MS) == ["Chess: 0 fps"], "stopped drawing")
        var next = words; next[0] = 30 << 48 | 60 << 32 | 1 << 16 | 3
        tr.read(next, next, now: at2 + 1_500 * MS)
        expect(tr.lines(name: "Chess", now: at2 + 1_500 * MS).count == 3, "drawing again")
        // Five words (w4: presents, never shown). Maps: 60 presents in the half second, 42 shown,
        // 17 never shown, 230 commits. OpenGL through Metal commits and presents no drawable. A layer QuartzCore does
        // not answer for has presents and no frame count.
        var maps = AppTracker()
        let at3 = at2 + 10_000 * MS
        let m: [UInt64] = [42 << 48 | 230 << 32 | 9 << 16 | 4, 30000 << 32 | 250000, 900 << 48 | 8700 << 32, 9 << 4 | 1, 60 << 48 | 17 << 32]
        maps.read(m, m, now: at3)
        let ml = maps.lines(name: "Maps", now: at3)
        expect(maps.window?.presents == 60 && maps.window?.dropped == 17, "w4")
        expect(ml.count == 3 && ml[0] == "Maps  84 fps  460 commits/s  34 not shown", "shown and dropped \(ml)")
        var all = m; all[4] = 42 << 48
        maps.read(all, all, now: at3)
        expect(maps.lines(name: "Maps", now: at3)[0] == "Maps  84 fps  460 commits/s", "every present shown")
        var gl = m; gl[0] = 288 << 32 | 5; gl[4] = 0
        maps.read(gl, gl, now: at3)
        expect(maps.lines(name: "Chess", now: at3) == ["Chess  no drawable presents  576 commits/s"], "commits only")
        var blind = gl; blind[4] = 60 << 48
        maps.read(blind, blind, now: at3)
        expect(maps.lines(name: "Maps", now: at3) == ["Maps  120 presents/s, no shown times  576 commits/s"], "no answers")
        expect(AppWindow(words: Array(m.prefix(4))).presents == 0, "four words")
        // A window is as long as the plugin says (w4's low half, us): Maps' 60 presents in 0.508 s are
        // 118 per second, not 120, and its 48 frames 94 fps, not 96.
        var long = m; long[0] = 48 << 48 | 232 << 32 | 9 << 16 | 6; long[4] = 60 << 48 | 12 << 32 | 508_000
        maps.read(long, long, now: at3)
        expect(maps.window?.windowUs == 508_000 && maps.window?.rate(60) == 118, "window length")
        expect(maps.lines(name: "Maps", now: at3)[0] == "Maps  94 fps  457 commits/s  24 not shown", "rates over the length \(maps.lines(name: "Maps", now: at3))")
        expect(maps.lines(name: "Maps", now: at3 + 2_000 * MS) == ["Maps: 0 fps"], "a Metal app that stopped")
        // Chess (OpenGL through Metal) draws for a moment after its launch and then idles. Its first window already
        // reads as commits without drawable presents, and so does the idle app, until a window brings presents.
        var chess = AppTracker()
        var c1: [UInt64] = [140 << 32 | 1, 9000 << 32 | 30000, 300 << 48 | 900 << 32, 1, 502_000, 0]
        expect(chess.read(c1, c1, now: at3) && chess.lines(name: "Chess", now: at3) == ["Chess  no drawable presents  279 commits/s"], "first window, commits only")
        c1[0] = 12 << 32 | 2
        chess.read(c1, c1, now: at3 + 500 * MS)
        expect(chess.commitsOnly && chess.lines(name: "Chess", now: at3 + 2_500 * MS) == ["Chess  no drawable presents  0 commits/s"], "idle Chess")
        chess.read(long, long, now: at3 + 3_000 * MS)
        expect(!chess.commitsOnly && chess.lines(name: "Chess", now: at3 + 5_000 * MS) == ["Chess: 0 fps"], "presents seen since")
        print("PASS frame meter: \(checks) checks")
    }
}
