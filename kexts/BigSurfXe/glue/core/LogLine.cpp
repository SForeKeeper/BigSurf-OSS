// SPDX-License-Identifier: MIT
#include "LogLine.hpp"

namespace bsxe {

namespace {

constexpr const char *kEventNames[] = {
    "arm", "guard", "begin", "step", "gate", "end", "scanout", "wdog", "late", "irq-first", "handback", "abort",
    "cfg-slow", "cfg-refused", "refused", "gfx0-busy",
    "uapi-open", "uapi-close", "uapi-overrun", "uapi-refused",
};
static_assert(sizeof(kEventNames) / sizeof(kEventNames[0]) == static_cast<size_t>(Event::Count),
              "event table out of sync");

constexpr const char *kFixedKeys[] = {"seq", "t_ms", "stage", "ev", "rc", "dropped"};

bool keyChar(char c, bool first) {
    if (c >= 'a' && c <= 'z') return true;
    if (first) return false;
    return (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
}

bool valueChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' ||
           c == ':' || c == '/' || c == '+' || c == '-';
}

bool keyValidN(const char *key, size_t n) {
    if (!key || n == 0 || n > kLogKeyMax) return false;
    for (size_t i = 0; i < n; ++i)
        if (!keyChar(key[i], i == 0)) return false;
    return true;
}

bool valueValidN(const char *value, size_t n) {
    if (!value || n == 0) return false;
    for (size_t i = 0; i < n; ++i)
        if (!valueChar(value[i])) return false;
    return true;
}

bool fixedKey(const char *key, size_t n) {
    for (const char *k : kFixedKeys) {
        size_t kn = strLen(k, kLogKeyMax);
        if (kn == n && byteEq(k, key, n)) return true;
    }
    return false;
}

}  // namespace

const char *eventName(Event ev) {
    auto i = static_cast<size_t>(ev);
    return i < static_cast<size_t>(Event::Count) ? kEventNames[i] : nullptr;
}

bool eventFromName(const char *name, Event &out) {
    for (size_t i = 0; i < static_cast<size_t>(Event::Count); ++i) {
        if (strEq(name, kEventNames[i])) { out = static_cast<Event>(i); return true; }
    }
    return false;
}

bool logKeyValid(const char *key) { return keyValidN(key, strLen(key, kLogKeyMax + 1)); }
bool logValueValid(const char *value) { return valueValidN(value, strLen(value, kLogLineMax + 1)); }

LogLine::LogLine(char *storage, size_t cap)
    : buf_(storage), cap_(cap), len_(0), dropped_(0), started_(false), finished_(false) {
    if (buf_ && cap_) buf_[0] = 0;
}

bool LogLine::begin(uint64_t seq, uint64_t tMs, int stage, Event ev, int64_t rc) {
    len_ = 0;
    dropped_ = 0;
    started_ = false;
    finished_ = false;
    if (!buf_ || cap_ < kLogLineMax + 1) return false;
    buf_[0] = 0;
    const char *name = eventName(ev);
    if (!name || stage < 0 || stage > kStageU) return false;
    Text t(buf_, kLogLineMax + 1);
    t.put(kLogPrefix);
    t.put("seq="); t.putUnsigned(seq);
    t.put(" t_ms="); t.putUnsigned(tMs);
    t.put(" stage="); t.putUnsigned(static_cast<uint64_t>(stage));
    t.put(" ev="); t.put(name);
    t.put(" rc="); t.putSigned(rc);
    len_ = t.length();  // at most ~110 bytes, never overflows
    started_ = true;
    return true;
}

bool LogLine::hasKey(const char *key, size_t keyLen) const {
    // Values cannot contain '=' or ' ', so " key=" only matches at a key position.
    for (size_t i = 0; i + keyLen + 2 <= len_; ++i) {
        if (buf_[i] == ' ' && buf_[i + keyLen + 1] == '=' && byteEq(buf_ + i + 1, key, keyLen)) return true;
    }
    return false;
}

bool LogLine::addRaw(const char *key, const char *value, size_t valueLen) {
    if (!started_ || finished_) return false;
    size_t keyLen = strLen(key, kLogKeyMax + 1);
    if (!keyValidN(key, keyLen) || !valueValidN(value, valueLen) || fixedKey(key, keyLen) ||
        hasKey(key, keyLen)) {
        ++dropped_;
        return false;
    }
    size_t need = 1 + keyLen + 1 + valueLen;
    if (len_ + need > kLogLineMax - kLogTrailerReserve) {
        ++dropped_;
        return false;
    }
    buf_[len_++] = ' ';
    byteCopy(buf_ + len_, key, keyLen);
    len_ += keyLen;
    buf_[len_++] = '=';
    byteCopy(buf_ + len_, value, valueLen);
    len_ += valueLen;
    buf_[len_] = 0;
    return true;
}

bool LogLine::addInt(const char *key, int64_t value) {
    char tmp[24];
    Text t(tmp, sizeof tmp);
    t.putSigned(value);
    return addRaw(key, tmp, t.length());
}

bool LogLine::addUint(const char *key, uint64_t value) {
    char tmp[24];
    Text t(tmp, sizeof tmp);
    t.putUnsigned(value);
    return addRaw(key, tmp, t.length());
}

bool LogLine::addHex(const char *key, uint64_t value) {
    char tmp[24];
    Text t(tmp, sizeof tmp);
    t.putHex(value);
    return addRaw(key, tmp, t.length());
}

bool LogLine::addStr(const char *key, const char *value) {
    return addRaw(key, value, strLen(value, kLogLineMax + 1));
}

bool LogLine::addPairs(const char *pairs) {
    if (!pairs) return true;
    bool ok = true;
    const char *p = pairs;
    while (*p) {
        while (*p == ' ') ++p;
        if (!*p) break;
        const char *tok = p;
        while (*p && *p != ' ') ++p;
        size_t tokLen = static_cast<size_t>(p - tok);
        size_t eq = 0;
        while (eq < tokLen && tok[eq] != '=') ++eq;
        if (eq == 0 || eq >= tokLen || eq > kLogKeyMax) {
            if (started_ && !finished_) ++dropped_;
            ok = false;
            continue;
        }
        char key[kLogKeyMax + 1];
        byteCopy(key, tok, eq);
        key[eq] = 0;
        if (!addRaw(key, tok + eq + 1, tokLen - eq - 1)) ok = false;
    }
    return ok;
}

const char *LogLine::finish() {
    if (!started_) return buf_ ? buf_ : "";
    if (!finished_ && dropped_) {
        Text t(buf_ + len_, kLogLineMax + 1 - len_);
        t.put(" dropped=");
        t.putUnsigned(dropped_ > 999 ? 999 : dropped_);
        len_ += t.length();
    }
    finished_ = true;
    return buf_;
}

size_t kmsgLine(char *out, size_t cap, uint64_t tMs, int level, const char *who, const char *text, size_t &pos) {
    if (!out || cap < kLogLineMax + 1) return 0;
    out[0] = 0;
    if (!text) return 0;
    for (;;) {
        size_t start = pos, end = pos;
        while (text[end] && text[end] != '\n') ++end;
        pos = text[end] ? end + 1 : end;
        bool blank = true;
        for (size_t i = start; i < end && blank; ++i)
            if (static_cast<unsigned char>(text[i]) > ' ' && text[i] != 0x7f) blank = false;
        if (!blank) {
            Text t(out, kLogLineMax + 1);
            t.put(kKmsgPrefix);
            t.put("t_ms="); t.putUnsigned(tMs);
            t.put(" lvl="); t.putUnsigned(level < 0 ? 0 : static_cast<uint64_t>(level));
            t.put(' ');
            if (who && *who) { t.put(who); t.put(": "); }
            for (size_t i = start; i < end && !t.overflow(); ++i) {
                auto ch = static_cast<unsigned char>(text[i]);
                t.put(ch < ' ' || ch == 0x7f ? ' ' : static_cast<char>(ch));
            }
            size_t n = t.length();
            while (n && out[n - 1] == ' ') --n;   // Linux messages end in "\n"; trailing blanks are not text
            t.truncate(n);
            return n;
        }
        if (!text[pos]) return 0;
    }
}

size_t kmsgDroppedLine(char *out, size_t cap, uint64_t tMs, uint64_t dropped, uint64_t notPreemptible) {
    if (!out || cap < kLogLineMax + 1) return 0;
    Text t(out, kLogLineMax + 1);
    t.put(kKmsgPrefix);
    t.put("t_ms="); t.putUnsigned(tMs);
    t.put(" lvl=4 dropped="); t.putUnsigned(dropped);
    t.put(" not-preemptible="); t.putUnsigned(notPreemptible);
    return t.length();
}

bool KmsgBudget::admit(uint64_t tMs, uint64_t &overflow) {
    overflow = 0;
    uint64_t window = tMs / 1000;
    if (window != window_) {
        overflow = refused_;
        refused_ = 0;
        window_ = window;
        used_ = 0;
    }
    if (used_ >= kKmsgPerSecond) {
        ++refused_;
        return false;
    }
    ++used_;
    return true;
}

}  // namespace bsxe
