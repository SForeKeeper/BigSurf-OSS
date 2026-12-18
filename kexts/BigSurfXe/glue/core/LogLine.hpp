// SPDX-License-Identifier: MIT
// `BigSurfXe: v1` kernel log line builder (glue-plan.md §2.7 with PLAN.md §4.3 additions).
//
// Line contract:
//   BigSurfXe: v1 seq=<n> t_ms=<ms> stage=<0-8> ev=<event> rc=<int>[ <key>=<value>]...[ dropped=<n>]
// Fixed fields come first in that order; free pairs follow in insertion order. Keys match
// [a-z][a-z0-9_.-]{0,31}; values are non-empty and use only [A-Za-z0-9_.:/+-]; hex is written 0x… lowercase.
// A line never exceeds kLogLineMax bytes (no newline included). A free pair that is malformed, duplicates a
// key already on the line, or does not fit is dropped and counted; a non-zero count is appended as the last
// pair `dropped=<n>`, for which room is always reserved.
#ifndef BSXE_LOGLINE_HPP
#define BSXE_LOGLINE_HPP

#include "Core.hpp"

namespace bsxe {

enum class Event : uint8_t {
    Arm, Guard, Begin, Step, Gate, End, Scanout, Wdog, Late, IrqFirst, Handback, Abort,
    CfgSlow, CfgRefused, Refused, Gfx0Busy,
    UapiOpen, UapiClose, UapiOverrun, UapiRefused,  // D2 window
    Count
};

const char *eventName(Event ev);
bool eventFromName(const char *name, Event &out);

constexpr size_t kLogLineMax = 900;
constexpr size_t kLogKeyMax = 32;
// Room kept free for " dropped=<n>" (n <= 999 is printed exactly; larger counts print 999).
constexpr size_t kLogTrailerReserve = 13;
constexpr const char kLogPrefix[] = "BigSurfXe: v1 ";

bool logKeyValid(const char *key);
bool logValueValid(const char *value);

class LogLine {
public:
    // storage must hold at least kLogLineMax + 1 bytes.
    LogLine(char *storage, size_t cap);

    // Starts a new line. Returns false (and leaves an empty line) when the event is out of range, the stage is
    // not 0-8 (7 = R, 8 = U), or the storage is too small.
    bool begin(uint64_t seq, uint64_t tMs, int stage, Event ev, int64_t rc);

    bool addInt(const char *key, int64_t value);
    bool addUint(const char *key, uint64_t value);
    bool addHex(const char *key, uint64_t value);
    bool addStr(const char *key, const char *value);
    // Parses "k=v k=v" (single or repeated spaces separate pairs) and adds each pair; returns false if any pair
    // was dropped. A null or empty string adds nothing and returns true.
    bool addPairs(const char *pairs);

    // Appends the dropped trailer if needed and returns the finished line (valid until the next begin()).
    const char *finish();
    unsigned dropped() const { return dropped_; }
    bool started() const { return started_; }

private:
    bool addRaw(const char *key, const char *value, size_t valueLen);
    bool hasKey(const char *key, size_t keyLen) const;

    char *buf_;
    size_t cap_;
    size_t len_;
    unsigned dropped_;
    bool started_;
    bool finished_;
};

// Linux kernel messages (fork edit E-LKPI-KMSG): LinuxKPI's
// dev_emerg..dev_notice, pr_emerg..pr_notice and WARN_ON still print to the kernel message buffer and are also
// copied into the log ring (debug.bigsurfxe_log), because the unified log drops every os_log of this kext.
//   BigSurfXe: kmsg t_ms=<ms> lvl=<0-5> [<device>: ]<text>
// One ring line per line of the message; control characters become spaces; a line longer than kLogLineMax is cut.
// The prefix is not a `BigSurfXe: v<n> ` prefix, so v1 parsers skip these lines.
constexpr const char kKmsgPrefix[] = "BigSurfXe: kmsg ";
constexpr int kKmsgMaxLevel = 5;          // LOG_NOTICE: info and debug stay out of the ring
constexpr unsigned kKmsgPerSecond = 64;   // ring lines admitted per 1000 ms window of t_ms

// Writes the next ring line of `text` starting at `pos` into out (cap >= kLogLineMax + 1) and moves `pos` past
// it. Returns the line length, or 0 (out = "") when no non-blank line is left. who may be null or empty.
size_t kmsgLine(char *out, size_t cap, uint64_t tMs, int level, const char *who, const char *text, size_t &pos);
// The line that reports messages left out of the ring: `BigSurfXe: kmsg t_ms=<ms> lvl=4 dropped=<n>
// not-preemptible=<m>` (n over the per-second budget, m printed where the ring lock may not be taken).
size_t kmsgDroppedLine(char *out, size_t cap, uint64_t tMs, uint64_t dropped, uint64_t notPreemptible);

// Per-window budget for kmsg ring lines (one admit() per message). A message is admitted while fewer than
// kKmsgPerSecond were admitted in its 1000 ms window of t_ms; when a later window opens, `overflow` returns the
// earlier windows' refused count once (the caller reports it with kmsgDroppedLine).
class KmsgBudget {
public:
    bool admit(uint64_t tMs, uint64_t &overflow);

private:
    uint64_t window_ = 0;
    unsigned used_ = 0;
    uint64_t refused_ = 0;
};

}  // namespace bsxe

#endif
