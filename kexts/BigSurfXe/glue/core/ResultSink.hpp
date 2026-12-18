// SPDX-License-Identifier: MIT
// Registry result serialisation (glue-plan.md §2.4, PLAN.md §6.5).
//
// The core writes property trees through ResultSink. The kernel implementation builds OSDictionary/OSArray
// objects and sets each top-level key as a property of the BigSurfXe service; the host implementation in
// tests/core builds a tree and prints an `ioreg -a` style plist. Keys at one level are written in a fixed
// order; the plist printer sorts them as CoreFoundation does.
#ifndef BSXE_RESULTSINK_HPP
#define BSXE_RESULTSINK_HPP

#include "CfgStats.hpp"
#include "Core.hpp"
#include "StageMachine.hpp"
#include "UapiStats.hpp"

namespace bsxe {

class ResultSink {
public:
    // `key` is null for elements of an array and non-null inside a dictionary (and at the top level).
    virtual bool beginDict(const char *key) = 0;
    virtual bool endDict() = 0;
    virtual bool beginArray(const char *key) = 0;
    virtual bool endArray() = 0;
    virtual bool number(const char *key, int64_t value) = 0;
    virtual bool string(const char *key, const char *value) = 0;
    virtual bool boolean(const char *key, bool value) = 0;

protected:
    ~ResultSink() = default;
};

// BigSurfXeS1Shim ... BigSurfXeS6Release, BigSurfXeRc6 (7), BigSurfXeU (8, D2 window); null otherwise.
const char *stageDictName(int stage);

struct VersionInfo {
    const char *build;
    const char *glueSourcesSha256;
    const char *forkScriptSha256;
    const char *gucFwName;
    const char *gucFwSha256;
    uint64_t gucFwBytes;
    const char *linuxVersion;
    const char *drmKmod;
};

// BigSurfXeVersion.
bool publishVersion(ResultSink &sink, const VersionInfo &v);
// BigSurfXeState, BigSurfXeStage, BigSurfXeResults (m.resultCount() numbers), and BigSurfXeGuard when a previous
// guard was found.
bool publishState(ResultSink &sink, const StageMachine &m);
// One stage dictionary (skipped, returning true, if the stage never ran). logTail, if non-null, is added
// as `log-tail` (the watchdog path passes the last 2 KiB of the log ring).
bool publishStage(ResultSink &sink, const StageMachine &m, int stage, const char *logTail);
// BigSurfXeCfg.
bool publishCfg(ResultSink &sink, const CfgStats &cfg);
// BigSurfXeUapi (D2 window): `version`, every kUapiCounterNames counter, and `malloc-inuse` {type: bytes}.
bool publishUapi(ResultSink &sink, const UapiStats &stats);
// State, every stage that ran, and BigSurfXeCfg when cfg is non-null.
bool publishAll(ResultSink &sink, const StageMachine &m, const CfgStats *cfg);

}  // namespace bsxe

#endif
