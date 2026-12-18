// Json.hpp (Field F2a): the few JSON pieces bigsurf-field writes (incident.json, FINAL-handoff.json, boot records,
// registry readouts). Pure; no system calls.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

namespace bsf {

inline std::string jstr(const std::string &s)
{
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char b[8];
                snprintf(b, sizeof b, "\\u%04x", c);
                out += b;
            } else out += char(c);
        }
    }
    return out + "\"";
}

inline std::string jnum(double v)
{
    char b[48];
    if (v == double(int64_t(v)) && v < 9e15 && v > -9e15) snprintf(b, sizeof b, "%lld", (long long)v);
    else snprintf(b, sizeof b, "%.6f", v);
    return b;
}

inline std::string jint(uint64_t v) { return std::to_string((unsigned long long)v); }

// {"k":v,...} built in order; values are already JSON.
struct JObj {
    std::string s = "{";
    JObj &raw(const std::string &k, const std::string &v)
    {
        if (s.size() > 1) s += ",";
        s += jstr(k) + ":" + v;
        return *this;
    }
    JObj &str(const std::string &k, const std::string &v) { return raw(k, jstr(v)); }
    JObj &num(const std::string &k, double v) { return raw(k, jnum(v)); }
    JObj &u64(const std::string &k, uint64_t v) { return raw(k, jint(v)); }
    JObj &boolean(const std::string &k, bool v) { return raw(k, v ? "true" : "false"); }
    std::string done() const { return s + "}"; }
};

}  // namespace bsf
