// Redact.hpp (Field F2a, #881): the secrets scrub every log line passes at capture. It runs at every redaction level:
// a line that names a credential keeps its text up to the keyword and loses the rest. The light redaction of the
// packet (home paths, identity, own network tokens) is tools/field_reduce.py's, since raw files stay on the device.
#pragma once

#include <cctype>
#include <string>

namespace bsf {

inline const char *const kSecretWords[] = {"password", "passwd", "passphrase", "psk", "secret", "token",
                                           "authorization", "bearer", "private key", "pmk", "eap-identity"};

inline size_t find_secret(const std::string &line)
{
    std::string low(line);
    for (auto &c : low) c = char(tolower((unsigned char)c));
    size_t best = std::string::npos;
    for (const char *w : kSecretWords) {
        size_t at = low.find(w);
        if (at != std::string::npos && at < best) best = at + std::char_traits<char>::length(w);
    }
    return best;
}

inline std::string scrub_line(const std::string &line)
{
    size_t at = find_secret(line);
    if (at == std::string::npos) return line;
    return line.substr(0, at) + " <scrubbed>";
}

inline std::string scrub_lines(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    size_t at = 0;
    while (at < text.size()) {
        size_t e = text.find('\n', at);
        out += scrub_line(text.substr(at, e == std::string::npos ? std::string::npos : e - at));
        if (e == std::string::npos) break;
        out += '\n';
        at = e + 1;
    }
    return out;
}

}  // namespace bsf
