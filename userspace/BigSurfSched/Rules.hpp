// SPDX-License-Identifier: GPL-2.0-or-later
// Rules parsing, per-app matching, snapshot construction and debounced mode selection.
#pragma once
#include <stdint.h>
#include <string>
#include <utility>
#include <vector>
#include "Snapshot.hpp"

namespace bss {
// ---- JSON: the subset the rules file uses (objects, arrays, strings, integers, true/false/null). ----
struct Json {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool boolean = false;
    long long number = 0;
    std::string text;
    std::vector<Json> items;
    std::vector<std::pair<std::string, Json>> members;
    const Json *get(const char *key) const {
        for (auto &m : members) if (m.first == key) return &m.second;
        return nullptr;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string &s) : s_(s) {}
    bool parse(Json &out, std::string &error) {
        if (!value(out, 0)) { error = error_.empty() ? "malformed JSON" : error_; return false; }
        space();
        if (i_ != s_.size()) { error = "trailing characters at offset " + std::to_string(i_); return false; }
        return true;
    }

private:
    const std::string &s_;
    size_t i_ = 0;
    std::string error_;
    void space() { while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\n' || s_[i_] == '\r' || s_[i_] == '\t')) ++i_; }
    bool fail(const char *what) { error_ = std::string(what) + " at offset " + std::to_string(i_); return false; }
    bool literal(const char *word) {
        size_t n = 0;
        while (word[n]) ++n;
        if (s_.compare(i_, n, word) != 0) return fail("unknown literal");
        i_ += n;
        return true;
    }
    bool string(std::string &out) {
        if (s_[i_] != '"') return fail("expected string");
        ++i_;
        while (i_ < s_.size() && s_[i_] != '"') {
            char c = s_[i_++];
            if (uint8_t(c) < 0x20) return fail("control character in string");
            if (c == '\\') {
                if (i_ >= s_.size()) return fail("unterminated escape");
                c = s_[i_++];
                switch (c) {
                case '"': case '\\': case '/': break;
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                default: return fail("unsupported escape");
                }
            }
            out += c;
        }
        if (i_ >= s_.size()) return fail("unterminated string");
        ++i_;
        return true;
    }
    bool value(Json &out, int depth) {
        if (depth > 16) return fail("nesting too deep");
        space();
        if (i_ >= s_.size()) return fail("unexpected end");
        const char c = s_[i_];
        if (c == '{') {
            out.type = Json::Object;
            ++i_;
            space();
            if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
            for (;;) {
                space();
                std::string key;
                if (i_ >= s_.size() || !string(key)) return false;
                space();
                if (i_ >= s_.size() || s_[i_] != ':') return fail("expected ':'");
                ++i_;
                Json v;
                if (!value(v, depth + 1)) return false;
                out.members.emplace_back(std::move(key), std::move(v));
                space();
                if (i_ < s_.size() && s_[i_] == ',') { ++i_; continue; }
                if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
                return fail("expected ',' or '}'");
            }
        }
        if (c == '[') {
            out.type = Json::Array;
            ++i_;
            space();
            if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
            for (;;) {
                Json v;
                if (!value(v, depth + 1)) return false;
                out.items.push_back(std::move(v));
                space();
                if (i_ < s_.size() && s_[i_] == ',') { ++i_; continue; }
                if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
                return fail("expected ',' or ']'");
            }
        }
        if (c == '"') { out.type = Json::String; return string(out.text); }
        if (c == 't') { out.type = Json::Bool; out.boolean = true; return literal("true"); }
        if (c == 'f') { out.type = Json::Bool; return literal("false"); }
        if (c == 'n') { out.type = Json::Null; return literal("null"); }
        if (c == '-' || (c >= '0' && c <= '9')) {
            out.type = Json::Number;
            const bool negative = c == '-';
            if (negative) ++i_;
            if (i_ >= s_.size() || s_[i_] < '0' || s_[i_] > '9') return fail("expected digit");
            long long n = 0;
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') {
                if (n > 100000000000LL) return fail("number too large");
                n = n * 10 + (s_[i_++] - '0');
            }
            if (i_ < s_.size() && (s_[i_] == '.' || s_[i_] == 'e' || s_[i_] == 'E')) return fail("only integers are used");
            out.number = negative ? -n : n;
            return true;
        }
        return fail("unexpected character");
    }
};

inline std::string jsonQuote(const std::string &s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c == '\n') out += "\\n";
        else if (c == '\t') out += "\\t";
        else out += c;
    }
    return out + "\"";
}

// ---- Rules file. ----
enum class MatchKind : uint8_t { Bundle, Path, Team };
struct AppRule { MatchKind kind; std::string match; Override value; };

struct Rules {
    ModeTable tables[ModeCount];
    uint32_t leaveMinUs = DefaultLeaveMinUs, ipiMinUs = DefaultIpiMinUs;
    uint8_t unparkQueue = DefaultUnparkQueue;
    int saverBatteryPercent = 20;
    uint32_t debounceMs = 5000;
    std::vector<AppRule> apps;
    Rules() { for (unsigned m = 0; m < ModeCount; ++m) tables[m] = DefaultTables[m]; }
};

constexpr const char *ClassKeys[RuleClasses] = {"interactive", "default", "utility", "background"};
constexpr const char *KindKeys[] = {"bundle", "path", "team"};

// "P now displace leave", "E never leave", "any".
inline bool parseRule(const std::string &text, Rule &out) {
    std::vector<std::string> words;
    std::string w;
    for (char c : text + " ") {
        if (c == ' ') { if (!w.empty()) words.push_back(w); w.clear(); }
        else w += c;
    }
    if (words.size() == 1 && words[0] == "any") { out = AnyRule; return true; }
    if (words.size() < 2 || (words[0] != "P" && words[0] != "E") || (words[1] != "now" && words[1] != "never")) return false;
    out = {words[0] == "P" ? Prefer::P : Prefer::E, words[1] == "now" ? Spill::Now : Spill::Never, 0, 0};
    size_t i = 2;
    if (i < words.size() && words[i] == "displace") { out.displace = 1; ++i; }
    if (i < words.size() && words[i] == "leave") { out.leave = 1; ++i; }
    return i == words.size();
}
inline std::string ruleText(const Rule &r) {
    if (r.prefer == Prefer::Any) return "any";
    std::string s = r.prefer == Prefer::P ? "P" : "E";
    s += r.spill == Spill::Now ? " now" : " never";
    if (r.displace) s += " displace";
    if (r.leave) s += " leave";
    return s;
}
inline bool parseOverride(const std::string &s, Override &o) {
    if (s == "perf") o = Override::Perf;
    else if (s == "eco") o = Override::Eco;
    else if (s == "auto") o = Override::Auto;
    else return false;
    return true;
}

inline bool integer(const Json *j, long long lo, long long hi, long long &out) {
    if (!j || j->type != Json::Number || j->number < lo || j->number > hi) return false;
    out = j->number;
    return true;
}

// Unknown keys are refused, so a misspelt key is not silently ignored. Modes the file leaves out keep their default tables.
// Every mode table must pass the kext's own rule and parked-set checks on the default topology.
inline bool parseRules(const std::string &text, Rules &out, std::string &error) {
    Json root;
    if (!JsonParser(text).parse(root, error)) return false;
    if (root.type != Json::Object) { error = "top level is not an object"; return false; }
    Rules r;
    long long n = 0;
    for (auto &m : root.members) {
        const std::string &key = m.first;
        const Json &v = m.second;
        if (key == "version") {
            if (!integer(&v, 1, 1, n)) { error = "version must be 1"; return false; }
        } else if (key == "comment") {
        } else if (key == "modes") {
            if (v.type != Json::Object) { error = "modes is not an object"; return false; }
            for (auto &mode : v.members) {
                unsigned index = 0;
                while (index < ModeCount && mode.first != modeName(PolicyMode(index))) ++index;
                if (index == ModeCount || mode.second.type != Json::Object) { error = "unknown mode " + mode.first; return false; }
                ModeTable table {};
                bool seen[RuleClasses] = {};
                for (auto &cell : mode.second.members) {
                    if (cell.first == "parked") {
                        if (cell.second.type != Json::Array) { error = mode.first + ".parked is not an array"; return false; }
                        for (auto &cpu : cell.second.items) {
                            if (!integer(&cpu, 0, PolicyCPUs - 1, n)) { error = mode.first + ".parked names no CPU 0-7"; return false; }
                            table.parked |= CpuMask(1u << n);
                        }
                        continue;
                    }
                    unsigned c = 0;
                    while (c < RuleClasses && cell.first != ClassKeys[c]) ++c;
                    if (c == RuleClasses) { error = "unknown class " + mode.first + "." + cell.first; return false; }
                    if (cell.second.type != Json::String || !parseRule(cell.second.text, table.rule[c])) {
                        error = mode.first + "." + cell.first + ": expected \"any\" or \"P|E now|never [displace] [leave]\"";
                        return false;
                    }
                    seen[c] = true;
                }
                for (unsigned c = 0; c < RuleClasses; ++c)
                    if (!seen[c]) { error = mode.first + " lacks " + ClassKeys[c]; return false; }
                if (validateParked(table.parked, DefaultTopology) != InputError::None) {
                    error = mode.first + ".parked must leave each cluster an unparked core";
                    return false;
                }
                r.tables[index] = table;
            }
        } else if (key == "thresholds") {
            if (v.type != Json::Object) { error = "thresholds is not an object"; return false; }
            for (auto &t : v.members) {
                if (t.first == "leave_min_us" && integer(&t.second, 0, MaxIntervalUs, n)) r.leaveMinUs = uint32_t(n);
                else if (t.first == "ipi_min_us" && integer(&t.second, 0, MaxIntervalUs, n)) r.ipiMinUs = uint32_t(n);
                else if (t.first == "unpark_queue" && integer(&t.second, 1, 64, n)) r.unparkQueue = uint8_t(n);
                else if (t.first == "saver_battery_percent" && integer(&t.second, 0, 100, n)) r.saverBatteryPercent = int(n);
                else if (t.first == "debounce_ms" && integer(&t.second, 0, 60000, n)) r.debounceMs = uint32_t(n);
                else { error = "bad threshold " + t.first; return false; }
            }
        } else if (key == "apps") {
            if (v.type != Json::Array) { error = "apps is not an array"; return false; }
            for (auto &a : v.items) {
                if (a.type != Json::Object || a.members.size() != 2) { error = "each app rule has one match key and class"; return false; }
                AppRule rule {MatchKind::Bundle, "", Override::Auto};
                bool matched = false, classed = false;
                for (auto &f : a.members) {
                    if (f.second.type != Json::String || f.second.text.empty()) { error = "app rule values are strings"; return false; }
                    if (f.first == "class") { classed = parseOverride(f.second.text, rule.value); continue; }
                    for (unsigned k = 0; k < 3; ++k)
                        if (f.first == KindKeys[k]) { rule.kind = MatchKind(k); rule.match = f.second.text; matched = true; }
                }
                if (!matched || !classed) { error = "app rule needs bundle|path|team and class perf|eco|auto"; return false; }
                r.apps.push_back(rule);
            }
        } else {
            error = "unknown key " + key;
            return false;
        }
    }
    out = std::move(r);
    return true;
}

inline std::string serializeRules(const Rules &r) {
    std::string s = "{\n  \"version\": 1,\n  \"modes\": {\n";
    for (unsigned m = 0; m < ModeCount; ++m) {
        s += "    \"" + std::string(modeName(PolicyMode(m))) + "\": {";
        for (unsigned c = 0; c < RuleClasses; ++c)
            s += std::string(c ? ", " : "") + "\"" + ClassKeys[c] + "\": " + jsonQuote(ruleText(r.tables[m].rule[c]));
        s += ", \"parked\": [";
        bool first = true;
        for (unsigned c = 0; c < PolicyCPUs; ++c)
            if (r.tables[m].parked >> c & 1) { s += (first ? "" : ", ") + std::to_string(c); first = false; }
        s += std::string("]}") + (m + 1 < ModeCount ? "," : "") + "\n";
    }
    s += "  },\n  \"thresholds\": {\"leave_min_us\": " + std::to_string(r.leaveMinUs) +
         ", \"ipi_min_us\": " + std::to_string(r.ipiMinUs) + ", \"unpark_queue\": " + std::to_string(r.unparkQueue) +
         ", \"saver_battery_percent\": " + std::to_string(r.saverBatteryPercent) +
         ", \"debounce_ms\": " + std::to_string(r.debounceMs) + "},\n  \"apps\": [";
    for (size_t i = 0; i < r.apps.size(); ++i)
        s += std::string(i ? ",\n" : "\n") + "    {\"" + KindKeys[unsigned(r.apps[i].kind)] + "\": " + jsonQuote(r.apps[i].match) +
             ", \"class\": \"" + overrideName(r.apps[i].value) + "\"}";
    s += std::string(r.apps.empty() ? "" : "\n  ") + "]\n}\n";
    return s;
}

// `bigsurf-sched app set`: replaces the rule with the same match, or appends one.
inline void setAppRule(Rules &r, const AppRule &rule) {
    for (auto &a : r.apps)
        if (a.kind == rule.kind && a.match == rule.match) { a.value = rule.value; return; }
    r.apps.push_back(rule);
}

// ---- Process matching. A helper follows its app: the outermost .app bundle in its executable path. ----
inline std::string outermostApp(const std::string &path) {
    const size_t at = path.find(".app/");
    return at == std::string::npos ? std::string() : path.substr(0, at + 4);
}

struct ProcessIdentity { std::string path, app, bundle, team; };   // app: outermostApp(path); bundle: its id

// The first rule in file order that matches decides, `auto` included. A path rule names the executable or
// the app bundle; a bundle rule the app's identifier; a team rule the code-signing team.
inline Override matchProcess(const std::vector<AppRule> &rules, const ProcessIdentity &p, const AppRule **by) {
    for (auto &r : rules) {
        const bool hit = r.kind == MatchKind::Path ? (r.match == p.path || (!p.app.empty() && r.match == p.app))
                         : r.kind == MatchKind::Bundle ? (!p.bundle.empty() && r.match == p.bundle)
                                                       : (!p.team.empty() && r.match == p.team);
        if (hit) { if (by) *by = &r; return r.value; }
    }
    if (by) *by = nullptr;
    return Override::Auto;
}

inline bool needsTeam(const std::vector<AppRule> &rules) {
    for (auto &r : rules) if (r.kind == MatchKind::Team) return true;
    return false;
}

// ---- PolicyInput for one mode (what the daemon publishes). ----
struct LiveOverride { int32_t pid; uint64_t uniqueId; int32_t idVersion; Override value; };

inline PolicyInput makeInput(const Rules &r, PolicyMode mode, uint32_t generation, const std::vector<LiveOverride> &live,
                             unsigned *excess) {
    PolicyInput in {};
    in.version = PolicyInputVersion;
    in.size = sizeof(in);
    in.generation = generation;
    in.mode = mode;
    in.enabled = 1;
    const ModeTable &t = r.tables[unsigned(mode)];
    in.parked = t.parked;
    in.unparkQueue = r.unparkQueue;
    for (unsigned i = 0; i < RuleClasses; ++i) in.rules[i] = t.rule[i];
    in.leaveMinUs = r.leaveMinUs;
    in.ipiMinUs = r.ipiMinUs;
    unsigned skipped = 0;
    for (auto &o : live) {
        if (o.value == Override::Auto) continue;
        if (in.overrideCount == MaxOverrides) { ++skipped; continue; }
        in.overrides[in.overrideCount++] = {o.pid, o.idVersion, o.uniqueId, o.value, {}};
    }
    if (excess) *excess = skipped;
    return in;
}

// ---- Mode selection. ----
struct PowerState { bool external, lowPower; int batteryPercent; };   // batteryPercent -1: no battery

// Low Power Mode, or the battery at or below the threshold while on battery, is saver; otherwise external
// power is performance and battery is balanced.
inline PolicyMode autoMode(const PowerState &p, int saverPercent) {
    if (p.lowPower) return PolicyMode::Saver;
    if (p.external) return PolicyMode::Performance;
    if (p.batteryPercent >= 0 && p.batteryPercent <= saverPercent) return PolicyMode::Saver;
    return PolicyMode::Balanced;
}

// The automatic mode changes only after the new value has held for `debounce`; the first value applies at
// once. The owner's mode holds until `mode auto` (or a daemon restart, which a reboot is); the automatic
// mode keeps being tracked underneath it. Times in milliseconds.
class ModeSelector {
public:
    explicit ModeSelector(uint64_t debounceMs) : debounce_(debounceMs) {}
    void setDebounce(uint64_t ms) { debounce_ = ms; }
    // Returns true when the effective mode changed.
    bool update(PolicyMode autoNow, uint64_t now) {
        const PolicyMode before = effective();
        if (!started_) { started_ = true; applied_ = autoNow; pendingSet_ = false; return true; }
        if (autoNow == applied_) pendingSet_ = false;
        else if (!pendingSet_ || pending_ != autoNow) { pending_ = autoNow; since_ = now; pendingSet_ = true; }
        if (pendingSet_ && now - since_ >= debounce_) { applied_ = pending_; pendingSet_ = false; }
        return effective() != before;
    }
    bool setOwner(bool owned, PolicyMode mode) {
        const PolicyMode before = effective();
        owned_ = owned;
        owner_ = mode;
        return started_ && effective() != before;
    }
    PolicyMode effective() const { return owned_ ? owner_ : applied_; }
    PolicyMode automatic() const { return applied_; }
    bool owned() const { return owned_; }
    bool pending(PolicyMode &mode, uint64_t &remainingMs, uint64_t now) const {
        if (!pendingSet_) return false;
        mode = pending_;
        remainingMs = now - since_ >= debounce_ ? 0 : debounce_ - (now - since_);
        return true;
    }

private:
    uint64_t debounce_, since_ = 0;
    bool started_ = false, pendingSet_ = false, owned_ = false;
    PolicyMode applied_ = PolicyMode::Balanced, pending_ = PolicyMode::Balanced, owner_ = PolicyMode::Balanced;
};

// External power uses the configured preference unless a low-power or explicit mode takes precedence.
inline PolicyMode bootPowerMode(const std::string &bootArgs) {
    size_t i = 0;
    while (i < bootArgs.size()) {
        while (i < bootArgs.size() && bootArgs[i] == ' ') ++i;
        size_t end = bootArgs.find(' ', i);
        if (end == std::string::npos) end = bootArgs.size();
        const std::string token = bootArgs.substr(i, end - i);
        if (token.compare(0, 9, "bsp-mode=") == 0) {
            const std::string v = token.substr(9);
            return v == "balanced" ? PolicyMode::Balanced : v == "saver" ? PolicyMode::Saver : PolicyMode::Performance;
        }
        i = end;
    }
    return PolicyMode::Performance;
}

inline PolicyMode powerModeFor(const ModeSelector &s, PolicyMode boot) {
    if (s.owned()) return s.effective();
    return s.effective() == PolicyMode::Performance ? boot : s.effective();
}

// One write per change of the wanted mode, accepted or not. The refusals hold for the boot (ENOENT: engine off
// or BigSurfPower absent; EBUSY: the engine went static or stopped) or for the daemon's life (EPERM), so a
// retry would repeat the answer; the next change of the wanted mode writes again.
class PowerModeSync {
public:
    bool due(PolicyMode want) const { return !have_ || want != last_; }
    void record(PolicyMode want, int error) { have_ = true; last_ = want; error_ = error; ++writes_; }
    bool have() const { return have_; }
    PolicyMode last() const { return last_; }
    int error() const { return error_; }
    uint32_t writes() const { return writes_; }

private:
    bool have_ = false;
    PolicyMode last_ = PolicyMode::Performance;
    int error_ = 0;
    uint32_t writes_ = 0;
};
}  // namespace bss
