// Control.hpp (Field F2a/F6c, #881/#909): socket peer authorization and request routing for bigsurf-field.
// Separated from bigsurf-field.cpp so host tests run the exact validation and peer-UID rules without System.hpp.
#pragma once

#include "Telemetry.hpp"

#include <sys/types.h>

#include <string>
#include <vector>

namespace bsf {

inline std::vector<std::string> split_tabs(const std::string &line)
{
    std::vector<std::string> out;
    size_t at = 0;
    while (true) {
        size_t e = line.find('\t', at);
        out.push_back(line.substr(at, e == std::string::npos ? std::string::npos : e - at));
        if (e == std::string::npos) break;
        at = e + 1;
    }
    return out;
}

// Root, the daemon's own user (for non-root host trials), and the console session owner may connect (#881, #909).
// When no user is logged into /dev/console (`console_user_uid == 0`), only root and `daemon_uid` pass.
inline bool peer_allowed(uid_t peer_uid, uid_t daemon_uid, uid_t console_user_uid)
{
    return peer_uid == 0 || peer_uid == daemon_uid || (console_user_uid != 0 && peer_uid == console_user_uid);
}

// Persistent daemon configuration (`set telemetry`) stays restricted to root or the daemon's own user so the
// console user's session cannot disable recording (#881).
inline bool privileged_peer(uid_t peer_uid, uid_t daemon_uid)
{
    return peer_uid == 0 || peer_uid == daemon_uid;
}

// Parses `app <class>` (space or tab separator). Returns 1 and fills `cls` when `cls` is one of the 8 allowed
// tokens, 0 for a malformed or unknown `app` request (such as a bundle identifier), and -1 for other commands.
inline int parse_app_request(const std::string &line, std::string &cls)
{
    cls.clear();
    if (line == "app") return 0;
    if (line.compare(0, 4, "app ") != 0 && line.compare(0, 4, "app\t") != 0) return -1;
    const std::string arg = line.substr(4);
    if (!valid_app_class(arg)) return 0;
    cls = arg;
    return 1;
}

// Request sink invoked on bigsurf-field's socket thread for authenticated peers.
struct ControlHandler {
    virtual ~ControlHandler() = default;
    virtual std::string dump(const std::string &last) = 0;
    virtual std::string set_telemetry(const std::string &v) = 0;
    virtual std::string mark(const std::string &via, const std::string &category, const std::string &note) = 0;
    virtual std::string add_note(const std::string &run, const std::string &category, const std::string &note) = 0;
    virtual std::string annotate(const std::string &run, const std::string &category, const std::string &note) = 0;
    virtual std::string set_app(const std::string &cls) = 0;
    virtual std::string status() = 0;
};

// Dispatches one validated socket request line from an already-authenticated peer (`peer_allowed` must hold).
inline std::string route_request(ControlHandler &h, const std::string &line, uid_t peer_uid, uid_t daemon_uid)
{
    std::string app_cls;
    const int app_rc = parse_app_request(line, app_cls);
    if (app_rc == 1) return h.set_app(app_cls);
    if (app_rc == 0) return "error: app class must be one of browser dev media office terminal game system other";
    auto f = split_tabs(line);
    if (f[0] == "dump") return h.dump(f.size() > 1 && !f[1].empty() ? f[1] : "10m");
    if (f[0] == "set" && f.size() == 3 && f[1] == "telemetry")
        return privileged_peer(peer_uid, daemon_uid) ? h.set_telemetry(f[2]) : "error: not allowed";
    if (f[0] == "mark") return h.mark(f.size() > 1 ? f[1] : "", f.size() > 2 ? f[2] : "", f.size() > 3 ? f[3] : "");
    if (f[0] == "note" && f.size() >= 2) return h.add_note(f[1], f.size() > 2 ? f[2] : "", f.size() > 3 ? f[3] : "");
    if (f[0] == "annotate" && f.size() >= 2) return h.annotate(f[1], f.size() > 2 ? f[2] : "", f.size() > 3 ? f[3] : "");
    if (f[0] == "status") return h.status();
    return "error: unknown request";
}

}  // namespace bsf
