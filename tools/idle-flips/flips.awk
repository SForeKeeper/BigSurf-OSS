# flips.awk: reads `od -A n -v -t u4` of a `sysctl -b debug.bigsurfxe_display_flips` dump (BSXF: 32-byte header,
# then 32-byte samples: u64 mach tick at the flip, u32 seq = slot-0 flip count after it, u32 total_us, 8 x u16).
#   awk -f flips.awk -v mode=rec            prints the header's `recorded` (slot-0 flips since the bridge started)
#   awk -f flips.awk -v from=R0 -v to=R1    summarises the samples with R0 < seq <= R1:
#     flips bursts burst_ms (mean) flips_per_burst (mean) period_ms (mean burst start to start) phase_ms (sd of
#     burst start mod 1000 ms) first_s last_s
# A burst is a run of flips with gaps <= 20 ms (at 120 Hz consecutive vblanks are 8.3 ms apart). Ticks are ns on
# Intel (mach timebase 1/1).
{ for (i = 1; i <= NF; i++) v[n++] = $i }
END {
    if (n < 8) { print "short-dump"; exit 1 }
    rec = v[6] + v[7] * 4294967296
    if (mode == "rec") { printf "%.0f\n", rec; exit 0 }
    hb = v[2] / 4; sb = v[3] / 4; cnt = v[4]
    k = 0
    for (s = 0; s < cnt; s++) {
        o = hb + s * sb
        seq = v[o + 2]
        if (seq > from + 0 && seq <= to + 0) { t[k] = (v[o] + v[o + 1] * 4294967296) / 1e6; q[k] = seq; k++ }
    }
    # samples are in ring order; sort by seq (insertion sort is fine for <= 8192, usually ~1000)
    for (i = 1; i < k; i++) { x = t[i]; y = q[i]; j = i - 1
        while (j >= 0 && q[j] > y) { t[j + 1] = t[j]; q[j + 1] = q[j]; j-- }
        t[j + 1] = x; q[j + 1] = y }
    if (k == 0) { printf "flips 0 bursts 0 burst_ms 0 flips_per_burst 0 period_ms 0 phase_sd_ms 0\n"; exit 0 }
    b = 0; bs[0] = t[0]; be[0] = t[0]; bn[0] = 1
    for (i = 1; i < k; i++) {
        if (t[i] - t[i - 1] > 20) { b++; bs[b] = t[i]; bn[b] = 0 }
        be[b] = t[i]; bn[b]++
    }
    nb = b + 1; sl = 0; sn = 0; sp = 0; np = 0; ph = 0; ph2 = 0
    for (i = 0; i < nb; i++) {
        sl += be[i] - bs[i]; sn += bn[i]
        p = bs[i] - 1000 * int(bs[i] / 1000); ph += p; ph2 += p * p
        if (i > 0) { sp += bs[i] - bs[i - 1]; np++ }
    }
    m = ph / nb; sd = ph2 / nb - m * m; sd = sd > 0 ? sqrt(sd) : 0
    printf "flips %d bursts %d burst_ms %.1f flips_per_burst %.1f period_ms %.1f phase_sd_ms %.1f first_s %.3f last_s %.3f\n",
        k, nb, sl / nb, sn / nb, np ? sp / np : 0, sd, t[0] / 1000, t[k - 1] / 1000
}
