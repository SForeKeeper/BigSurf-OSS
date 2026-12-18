// Bundle.hpp (Field F4, #875): deterministic incident bundle packer and window summary generator.
//
// Builds compact (`<= 2 MiB`) or full (`<= 20 MiB`, on `field-request: set=bundle`) POSIX ustar .tar.gz archives
// containing the files a remote agent needs while the Surface is offline. Pure in-memory compression (`pack_bundle`)
// lets FieldTests.cpp exercise determinism, cap enforcement, BSXF trimming, and window summarization under ASan/UBSan;
// `pack_run_dir` reads a run directory on disk and writes the queued archive atomically.
#pragma once

#include "Json.hpp"
#include "Window.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace bsf {

constexpr size_t kCompactBundleMaxBytes = 2u << 20;   // 2 MiB
constexpr size_t kFullBundleMaxBytes = 20u << 20;     // 20 MiB

enum class BundleMode { Compact, Full };

struct BundleFile {
    std::string rel;    // relative path inside archive (e.g. "incident.json", "snap/flips.bin")
    std::string data;
};

struct BundleReport {
    BundleMode mode = BundleMode::Compact;
    size_t cap_bytes = kCompactBundleMaxBytes;
    size_t tgz_bytes = 0;
    size_t raw_bytes = 0;
    std::vector<std::string> included;
    std::vector<std::string> trimmed;
    std::vector<std::string> dropped;
};

// True when `text` contains a `field-request: ... set=bundle` directive.
inline bool has_bundle_request(const std::string &text)
{
    size_t at = 0;
    while (at < text.size()) {
        size_t e = text.find('\n', at);
        std::string line = text.substr(at, e == std::string::npos ? std::string::npos : e - at);
        std::string low = line;
        for (char &c : low) c = char(tolower((unsigned char)c));
        size_t p = low.find("field-request:");
        if (p != std::string::npos && low.find("set=bundle", p) != std::string::npos) return true;
        if (e == std::string::npos) break;
        at = e + 1;
    }
    return false;
}

// ---- window/summary.json ---------------------------------------------------------------------------------------

namespace bundle_detail {

inline bool json_field_number(const std::string &line, const char *key, double &v)
{
    const std::string needle = std::string("\"") + key + "\"";
    size_t at = line.find(needle);
    if (at == std::string::npos) return false;
    at = line.find(':', at + needle.size());
    if (at == std::string::npos) return false;
    const char *s = line.c_str() + at + 1;
    while (*s == ' ' || *s == '\t') s++;
    char *end = nullptr;
    v = strtod(s, &end);
    return end != s;
}

inline bool json_field_first_int_in_array(const std::string &line, const char *key, int &v)
{
    const std::string needle = std::string("\"") + key + "\":[";
    size_t at = line.find(needle);
    if (at == std::string::npos) return false;
    const char *s = line.c_str() + at + needle.size();
    while (*s == ' ' || *s == '\t') s++;
    if (*s == 'n') return false;   // null
    char *end = nullptr;
    long x = strtol(s, &end, 10);
    if (end == s) return false;
    v = int(x);
    return true;
}

inline void parse_json_u64_object(const std::string &line, const char *obj_key, std::map<std::string, uint64_t> &sums)
{
    const std::string needle = std::string("\"") + obj_key + "\":{";
    size_t at = line.find(needle);
    if (at == std::string::npos) return;
    size_t p = at + needle.size();
    size_t close = line.find('}', p);
    if (close == std::string::npos) return;
    while (p < close) {
        size_t q1 = line.find('"', p);
        if (q1 == std::string::npos || q1 >= close) break;
        size_t q2 = line.find('"', q1 + 1);
        if (q2 == std::string::npos || q2 >= close) break;
        std::string k = line.substr(q1 + 1, q2 - q1 - 1);
        size_t colon = line.find(':', q2 + 1);
        if (colon == std::string::npos || colon >= close) break;
        char *end = nullptr;
        unsigned long long v = strtoull(line.c_str() + colon + 1, &end, 10);
        if (end != line.c_str() + colon + 1) sums[k] += uint64_t(v);
        p = size_t(end - line.c_str());
    }
}

inline void split_lines(const std::string &text, std::vector<std::string> &out)
{
    size_t at = 0;
    while (at < text.size()) {
        size_t e = text.find('\n', at);
        std::string l = text.substr(at, e == std::string::npos ? std::string::npos : e - at);
        if (!l.empty()) out.push_back(std::move(l));
        if (e == std::string::npos) break;
        at = e + 1;
    }
}

}  // namespace bundle_detail

// Summarizes rolling window / previous-boot segment JSONL into compact `window/summary.json`.
inline std::string summarize_window(const std::vector<BundleFile> &files)
{
    size_t n_1hz = 0, n_5s = 0, n_24h = 0, prev_segs = 0;
    double t_first = 0, t_last = 0;
    bool have_t = false;
    int gt_min = -1, gt_max = -1, mp_max = -1;
    double gt_sum = 0;
    size_t gt_n = 0;
    double rc6_sum = 0;
    size_t rc6_n = 0;
    std::map<std::string, uint64_t> counters;

    auto feed_line = [&](const std::string &line) {
        if (line.empty() || line.front() != '{' || line.back() != '}') return;
        const bool is_s = line.find("\"k\":\"s\"") != std::string::npos;
        const bool is_c = line.find("\"k\":\"c\"") != std::string::npos;
        const bool is_m = line.find("\"k\":\"m\"") != std::string::npos;
        if (!is_s && !is_c && !is_m) return;
        double t = 0;
        if (bundle_detail::json_field_number(line, "t", t)) {
            if (!have_t || t < t_first) t_first = t;
            if (!have_t || t > t_last) t_last = t;
            have_t = true;
        }
        if (is_s) {
            n_1hz++;
            int gt = 0, rc6 = 0, mp = 0;
            if (bundle_detail::json_field_first_int_in_array(line, "gt", gt) && gt >= 0) {
                if (gt_min < 0 || gt < gt_min) gt_min = gt;
                if (gt > gt_max) gt_max = gt;
                gt_sum += gt;
                gt_n++;
            }
            if (bundle_detail::json_field_first_int_in_array(line, "rc6", rc6) && rc6 >= 0) {
                rc6_sum += rc6;
                rc6_n++;
            }
            double mpv = 0;
            if (bundle_detail::json_field_number(line, "mp", mpv)) {
                mp = int(mpv);
                if (mp > mp_max) mp_max = mp;
            }
        } else if (is_c) {
            n_5s++;
            bundle_detail::parse_json_u64_object(line, "d", counters);
        } else if (is_m) {
            n_24h++;
        }
    };

    for (const auto &f : files) {
        if (f.rel.compare(0, 5, "prev/") == 0 && f.rel.size() > 4 &&
            f.rel.compare(f.rel.size() - 4, 4, ".seg") == 0)
            prev_segs++;
        const bool is_win = f.rel == "pre/window-1hz.jsonl" || f.rel == "pre/window-5s.jsonl" ||
                            f.rel == "pre/window-24h.jsonl" || f.rel.compare(0, 5, "prev/") == 0;
        if (!is_win) continue;
        std::vector<std::string> ls;
        bundle_detail::split_lines(f.data, ls);
        for (const auto &l : ls) feed_line(l);
    }

    JObj o;
    o.u64("v", 1)
        .u64("samples_1hz", n_1hz)
        .u64("samples_5s", n_5s)
        .u64("samples_24h", n_24h)
        .u64("prev_segments", prev_segs);
    if (have_t) {
        o.num("t_first", t_first).num("t_last", t_last).num("span_s", std::max(0.0, t_last - t_first));
    }
    if (gt_n) {
        o.num("gt_mhz_min", gt_min)
            .num("gt_mhz_mean", std::round(gt_sum / double(gt_n) * 10.0) / 10.0)
            .num("gt_mhz_max", gt_max);
    }
    if (rc6_n) o.num("rc6_permille_mean", std::round(rc6_sum / double(rc6_n) * 10.0) / 10.0);
    if (mp_max >= 0) o.num("mp_max", mp_max);
    JObj c;
    for (const auto &kv : counters) c.u64(kv.first, kv.second);
    o.raw("counters", c.done());
    return o.done() + "\n";
}

// ---- BSXF trim helper ------------------------------------------------------------------------------------------

// Keeps the BSXF v1 header (`recorded` intact) and as many newest samples as fit in `max_bytes`.
inline std::string trim_bsxf_oldest(const std::string &raw, size_t max_bytes)
{
    if (raw.size() <= max_bytes || raw.size() < 32 || memcmp(raw.data(), "BSXF", 4) != 0) return raw;
    uint32_t ver = 0, hb = 0, sb = 0, count = 0;
    memcpy(&ver, raw.data() + 4, 4);
    memcpy(&hb, raw.data() + 8, 4);
    memcpy(&sb, raw.data() + 12, 4);
    memcpy(&count, raw.data() + 16, 4);
    if (ver != 1 || hb < 32 || sb < 32 || uint64_t(hb) + uint64_t(sb) * count > raw.size() || max_bytes < hb)
        return raw;
    const uint32_t keep = std::min(count, uint32_t((max_bytes - hb) / sb));
    const uint32_t drop = count - keep;
    std::string out(size_t(hb) + size_t(sb) * keep, '\0');
    memcpy(&out[0], raw.data(), hb);
    memcpy(&out[16], &keep, 4);
    if (keep) memcpy(&out[hb], raw.data() + hb + size_t(sb) * drop, size_t(sb) * keep);
    return out;
}

// ---- deterministic POSIX ustar + gzip packer -------------------------------------------------------------------

namespace bundle_detail {

inline void write_octal(char *dst, size_t width, uint64_t val)
{
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%0*llo", int(width - 1), (unsigned long long)val);
    memcpy(dst, tmp, width - 1);
    dst[width - 1] = '\0';
}

inline bool make_ustar_header(const std::string &rel, uint64_t size, char (&hdr)[512])
{
    memset(hdr, 0, sizeof hdr);
    std::string name = rel, prefix;
    if (name.size() > 99) {
        size_t slash = name.rfind('/', 154);
        if (slash == std::string::npos || slash == 0 || name.size() - slash - 1 > 99) return false;
        prefix = name.substr(0, slash);
        name = name.substr(slash + 1);
    }
    memcpy(hdr + 0, name.data(), name.size());
    memcpy(hdr + 100, "0000644\0", 8);
    memcpy(hdr + 108, "0000000\0", 8);
    memcpy(hdr + 116, "0000000\0", 8);
    write_octal(hdr + 124, 12, size);
    memcpy(hdr + 136, "00000000000\0", 12);   // deterministic mtime=0
    memset(hdr + 148, ' ', 8);
    hdr[156] = '0';
    memcpy(hdr + 257, "ustar\0", 6);
    memcpy(hdr + 263, "00", 2);
    memcpy(hdr + 265, "root", 4);
    memcpy(hdr + 297, "wheel", 5);
    memcpy(hdr + 329, "0000000\0", 8);
    memcpy(hdr + 337, "0000000\0", 8);
    if (!prefix.empty()) memcpy(hdr + 345, prefix.data(), prefix.size());

    unsigned sum = 0;
    for (unsigned char c : hdr) sum += c;
    char chk[16];
    snprintf(chk, sizeof chk, "%06o", sum & 0777777u);
    memcpy(hdr + 148, chk, 6);
    hdr[154] = '\0';
    hdr[155] = ' ';
    return true;
}

inline bool gzip_bytes(const std::string &in, std::string &out)
{
    out.clear();
    z_stream zs{};
    if (deflateInit2(&zs, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
    gz_header hdr{};
    hdr.time = 0;
    hdr.os = 3;   // Unix, deterministic across builds
    deflateSetHeader(&zs, &hdr);

    zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(in.data()));
    zs.avail_in = uInt(in.size());
    char buf[16384];
    int rc = Z_OK;
    do {
        zs.next_out = reinterpret_cast<Bytef *>(buf);
        zs.avail_out = sizeof buf;
        rc = deflate(&zs, Z_FINISH);
        if (rc == Z_STREAM_ERROR) {
            deflateEnd(&zs);
            return false;
        }
        out.append(buf, sizeof(buf) - zs.avail_out);
    } while (zs.avail_out == 0);
    deflateEnd(&zs);
    return rc == Z_STREAM_END;
}

inline std::string tail_text(const std::string &s, size_t max_bytes)
{
    if (s.size() <= max_bytes) return s;
    size_t start = s.size() - max_bytes;
    size_t nl = s.find('\n', start);
    if (nl != std::string::npos && nl + 1 < s.size()) start = nl + 1;
    return s.substr(start);
}

inline std::string head_text(const std::string &s, size_t max_bytes)
{
    if (s.size() <= max_bytes) return s;
    size_t end = s.rfind('\n', max_bytes);
    if (end == std::string::npos || end < max_bytes / 2) end = max_bytes;
    return s.substr(0, end) + "\n";
}

}  // namespace bundle_detail

inline bool ends_with_ci(const std::string &s, const char *suf)
{
    const size_t n = strlen(suf);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; i++)
        if (tolower((unsigned char)s[s.size() - n + i]) != tolower((unsigned char)suf[i])) return false;
    return true;
}

inline int bundle_file_priority(const std::string &rel, BundleMode mode)
{
    if (rel == "bundle.tar.gz" || ends_with_ci(rel, ".tmp")) return -1;
    if (rel == "incident.json" || rel == "note.json" || rel == "packet.json" || rel == "FINAL-handoff.json" ||
        rel == "issue.md" || rel == "state.json" || rel == "window/summary.json" || rel == "snap/panic.log" ||
        rel == "field-request.txt")
        return 0;
    if (rel == "snap/flips.bin" || rel == "snap/flip-heads.bin" || rel == "snap/xe-log.txt" ||
        rel == "snap/sched-stats.bin" || rel == "snap/sched-policy.bin" || rel == "snap/sched-status.txt" ||
        rel == "snap/sched-guard.txt" || rel == "post/ws.sample" || rel == "post/front.sample" ||
        rel == "post/schedd-status.txt")
        return 1;
    if (rel == "post/log.txt" || rel.compare(0, 4, "pre/") == 0 || rel.compare(0, 5, "prev/") == 0)
        return mode == BundleMode::Full ? 4 : -1;
    if (rel == "snap/vblanks.bin" || rel == "snap/cursor-times.bin" || rel == "snap/xe-uapi-stats.bin")
        return 3;
    if (rel.compare(0, 5, "snap/") == 0 || rel.compare(0, 5, "post/") == 0) return 2;
    return -1;
}

inline bool pack_tar_gz(std::vector<BundleFile> entries, std::string &out_tgz)
{
    std::sort(entries.begin(), entries.end(), [](const BundleFile &a, const BundleFile &b) { return a.rel < b.rel; });
    std::string tar;
    size_t est = 1024;
    for (const auto &e : entries) est += 512 + ((e.data.size() + 511) & ~size_t(511));
    tar.reserve(est);
    for (const auto &e : entries) {
        char hdr[512];
        if (!bundle_detail::make_ustar_header(e.rel, e.data.size(), hdr)) continue;
        tar.append(hdr, sizeof hdr);
        tar.append(e.data);
        const size_t pad = (512 - (e.data.size() % 512)) % 512;
        if (pad) tar.append(pad, '\0');
    }
    tar.append(1024, '\0');
    return bundle_detail::gzip_bytes(tar, out_tgz);
}

// Packs `input_files` into a deterministic `.tar.gz` strictly within `cap_override` (or 2 MiB / 20 MiB).
// Synthesizes `window/summary.json` automatically if window files are present and `window/summary.json` is not
// already supplied.
inline bool pack_bundle(const std::vector<BundleFile> &input_files, BundleMode mode, std::string &out_tgz,
                        BundleReport *report = nullptr, size_t cap_override = 0)
{
    const size_t cap = cap_override ? cap_override
                                    : (mode == BundleMode::Full ? kFullBundleMaxBytes : kCompactBundleMaxBytes);

    struct Item {
        BundleFile file;
        int prio = 0;
        bool trimmed = false;
    };
    std::map<std::string, Item> selected;
    bool have_window_summary = false;
    for (const auto &f : input_files) {
        if (f.rel == "window/summary.json") have_window_summary = true;
        const int prio = bundle_file_priority(f.rel, mode);
        if (prio < 0) continue;
        selected[f.rel] = {f, prio, false};
    }
    if (!have_window_summary) {
        std::string sum = summarize_window(input_files);
        if (!sum.empty()) selected["window/summary.json"] = {{"window/summary.json", std::move(sum)}, 0, false};
    }

    auto try_pack = [&]() -> bool {
        std::vector<BundleFile> v;
        v.reserve(selected.size());
        for (const auto &kv : selected) v.push_back(kv.second.file);
        return pack_tar_gz(std::move(v), out_tgz);
    };

    if (!try_pack()) return false;

    std::vector<std::string> dropped;
    auto trim_text_cap = [&](const std::string &rel, size_t limit, bool head) {
        auto it = selected.find(rel);
        if (it == selected.end() || it->second.file.data.size() <= limit) return false;
        it->second.file.data = head ? bundle_detail::head_text(it->second.file.data, limit)
                                    : bundle_detail::tail_text(it->second.file.data, limit);
        it->second.trimmed = true;
        return true;
    };

    // Trim oversized text logs first while keeping metadata and binary rings intact.
    if (out_tgz.size() > cap) {
        for (auto &kv : selected) {
            if (kv.second.prio >= 2 && ends_with_ci(kv.first, ".log")) trim_text_cap(kv.first, 65536, false);
        }
        if (mode == BundleMode::Full) trim_text_cap("post/log.txt", 4u << 20, false);
        if (!try_pack()) return false;
    }

    // Drop lowest-priority optional binaries/full-window segments if still over cap.
    if (out_tgz.size() > cap) {
        for (int target_prio : {4, 3}) {
            std::vector<std::string> keys;
            for (const auto &kv : selected)
                if (kv.second.prio == target_prio) keys.push_back(kv.first);
            // Drop largest or oldest first deterministically.
            std::sort(keys.begin(), keys.end(), [&](const std::string &a, const std::string &b) {
                if (selected[a].file.data.size() != selected[b].file.data.size())
                    return selected[a].file.data.size() > selected[b].file.data.size();
                return a < b;
            });
            for (const auto &k : keys) {
                if (out_tgz.size() <= cap) break;
                selected.erase(k);
                dropped.push_back(k);
                if (!try_pack()) return false;
            }
        }
    }

    // Trim sample / xe-log / flips.bin (keeping newest flips) if still over cap.
    if (out_tgz.size() > cap) {
        for (size_t text_lim : {size_t(128u << 10), size_t(32u << 10), size_t(8u << 10)}) {
            if (out_tgz.size() <= cap) break;
            trim_text_cap("snap/xe-log.txt", text_lim, false);
            trim_text_cap("post/ws.sample", text_lim, true);
            trim_text_cap("post/front.sample", text_lim, true);
            for (auto &kv : selected)
                if (kv.second.prio == 2 && kv.second.file.data.size() > text_lim)
                    trim_text_cap(kv.first, text_lim, false);
            if (!try_pack()) return false;
        }
        auto fl = selected.find("snap/flips.bin");
        if (fl != selected.end() && out_tgz.size() > cap) {
            for (size_t lim : {size_t(128u << 10), size_t(64u << 10), size_t(16u << 10)}) {
                if (out_tgz.size() <= cap || fl->second.file.data.size() <= lim) break;
                fl->second.file.data = trim_bsxf_oldest(fl->second.file.data, lim);
                fl->second.trimmed = true;
                if (!try_pack()) return false;
            }
        }
    }

    // Final backstop: drop non-Tier-0 items largest first until strictly <= cap.
    if (out_tgz.size() > cap) {
        for (int target_prio : {2, 1}) {
            while (out_tgz.size() > cap) {
                std::string victim;
                size_t best_sz = 0;
                for (const auto &kv : selected) {
                    if (kv.second.prio == target_prio && kv.second.file.data.size() >= best_sz) {
                        best_sz = kv.second.file.data.size();
                        victim = kv.first;
                    }
                }
                if (victim.empty()) break;
                selected.erase(victim);
                dropped.push_back(victim);
                if (!try_pack()) return false;
            }
        }
    }

    if (report) {
        report->mode = mode;
        report->cap_bytes = cap;
        report->tgz_bytes = out_tgz.size();
        report->raw_bytes = 0;
        report->included.clear();
        report->trimmed.clear();
        report->dropped = std::move(dropped);
        for (const auto &kv : selected) {
            report->raw_bytes += kv.second.file.data.size();
            report->included.push_back(kv.first);
            if (kv.second.trimmed) report->trimmed.push_back(kv.first);
        }
    }
    return out_tgz.size() <= cap;
}

// ---- filesystem collector / writer -----------------------------------------------------------------------------

namespace bundle_detail {

inline bool read_file_bounded(const std::string &path, size_t max_bytes, std::string &out)
{
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
        close(fd);
        return false;
    }
    const size_t n = std::min<size_t>(size_t(st.st_size), max_bytes);
    out.assign(n, '\0');
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, &out[got], n - got, off_t(got));
        if (r <= 0) break;
        got += size_t(r);
    }
    close(fd);
    out.resize(got);
    return true;
}

inline void collect_dir(const std::string &root, const std::string &sub, std::vector<BundleFile> &out, size_t max_file)
{
    const std::string dir = sub.empty() ? root : root + "/" + sub;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    while (dirent *e = readdir(d)) {
        std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        std::string rel = sub.empty() ? name : sub + "/" + name;
        std::string full = dir + "/" + name;
        struct stat st{};
        if (lstat(full.c_str(), &st)) continue;
        if (S_ISDIR(st.st_mode)) {
            if (sub.empty() && (name == "snap" || name == "post" || name == "pre" || name == "prev"))
                collect_dir(root, rel, out, max_file);
        } else if (S_ISREG(st.st_mode)) {
            std::string data;
            if (read_file_bounded(full, max_file, data)) out.push_back({std::move(rel), std::move(data)});
        }
    }
    closedir(d);
}

inline int write_atomic(const std::string &path, const std::string &data, uid_t uid, gid_t gid)
{
    const std::string tmp = path + ".tmp";
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return errno;
    size_t off = 0;
    while (off < data.size()) {
        ssize_t w = write(fd, data.data() + off, data.size() - off);
        if (w <= 0) {
            int e = errno ? errno : EIO;
            close(fd);
            unlink(tmp.c_str());
            return e;
        }
        off += size_t(w);
    }
    if (uid && getuid() == 0) fchown(fd, uid, gid);
    close(fd);
    return rename(tmp.c_str(), path.c_str()) ? errno : 0;
}

}  // namespace bundle_detail

inline BundleMode detect_bundle_mode(const std::vector<BundleFile> &files)
{
    for (const auto &f : files) {
        if ((f.rel == "incident.json" || f.rel == "note.json" || f.rel == "field-request.txt" ||
             f.rel == "packet.json") &&
            has_bundle_request(f.data))
            return BundleMode::Full;
    }
    return BundleMode::Compact;
}

// Collects run files from `run_dir`, packs compact (`<= 2 MiB`) or requested full (`<= 20 MiB`) `.tar.gz`,
// and writes atomically to `out_tgz_path` (plus optionally `copy_path` when non-empty).
inline int pack_run_dir(const std::string &run_dir, const std::string &out_tgz_path,
                        std::optional<BundleMode> mode_override = std::nullopt, uid_t uid = 0, gid_t gid = 0,
                        BundleReport *report = nullptr, const std::string &copy_path = "")
{
    std::vector<BundleFile> files;
    bundle_detail::collect_dir(run_dir, "", files, 32u << 20);
    const BundleMode mode = mode_override.value_or(detect_bundle_mode(files));
    std::string tgz;
    if (!pack_bundle(files, mode, tgz, report)) return EOVERFLOW;
    int err = bundle_detail::write_atomic(out_tgz_path, tgz, uid, gid);
    if (!err && !copy_path.empty()) bundle_detail::write_atomic(copy_path, tgz, uid, gid);
    return err;
}

}  // namespace bsf
