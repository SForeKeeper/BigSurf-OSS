// SPDX-License-Identifier: MIT
#include "ResultSink.hpp"

namespace bsxe {

namespace {
constexpr const char *kStageDicts[kStageCount] = {
    nullptr, "BigSurfXeS1Shim", "BigSurfXeS2Probe", "BigSurfXeS3Guc", "BigSurfXeS4Engines",
    "BigSurfXeS5Store", "BigSurfXeS6Release", "BigSurfXeRc6", "BigSurfXeU",
};

int64_t toSigned(uint64_t v) { return v > static_cast<uint64_t>(INT64_MAX) ? INT64_MAX : static_cast<int64_t>(v); }
}  // namespace

const char *stageDictName(int stage) { return stage > 0 && stage < kStageCount ? kStageDicts[stage] : nullptr; }

bool publishVersion(ResultSink &s, const VersionInfo &v) {
    bool ok = s.beginDict("BigSurfXeVersion");
    ok &= s.string("build", v.build ? v.build : "");
    ok &= s.string("glue-sources-sha256", v.glueSourcesSha256 ? v.glueSourcesSha256 : "");
    ok &= s.string("fork-script-sha256", v.forkScriptSha256 ? v.forkScriptSha256 : "");
    ok &= s.string("guc-fw-name", v.gucFwName ? v.gucFwName : "");
    ok &= s.string("guc-fw-sha256", v.gucFwSha256 ? v.gucFwSha256 : "");
    ok &= s.number("guc-fw-bytes", toSigned(v.gucFwBytes));
    ok &= s.string("linux", v.linuxVersion ? v.linuxVersion : "");
    ok &= s.string("drm-kmod", v.drmKmod ? v.drmKmod : "");
    ok &= s.endDict();
    return ok;
}

bool publishState(ResultSink &s, const StageMachine &m) {
    char state[64];
    bool ok = m.formatState(state, sizeof state);
    ok &= s.string("BigSurfXeState", state);
    ok &= s.number("BigSurfXeStage", m.highest());
    ok &= s.beginArray("BigSurfXeResults");
    for (int i = 0; i < m.resultCount(); ++i) ok &= s.number(nullptr, m.result(i));
    ok &= s.endArray();
    if (m.previousGuard()) ok &= s.string("BigSurfXeGuard", m.previousGuard());
    return ok;
}

bool publishStage(ResultSink &s, const StageMachine &m, int stage, const char *logTail) {
    const char *name = stageDictName(stage);
    if (!name) return false;
    const StageRecord &r = m.record(stage);
    if (!r.ran) return true;
    bool ok = s.beginDict(name);
    ok &= s.number("result", r.result);
    uint64_t end = r.endMs ? r.endMs : r.beginMs;
    ok &= s.number("elapsed-ms", toSigned(end >= r.beginMs ? end - r.beginMs : 0));
    ok &= s.number("progress", r.progress);
    ok &= s.number("wdog-s", r.watchdogSeconds);
    ok &= s.number("seq-begin", toSigned(r.seqBegin));
    ok &= s.number("seq-end", toSigned(r.seqEnd));
    ok &= s.number("cfg-reads", toSigned(r.cfgReads));
    ok &= s.number("cfg-max-us", toSigned(r.cfgMaxNs / 1000));
    if (r.late) {
        ok &= s.number("late-rc", r.lateRc);
        ok &= s.number("late-ms", toSigned(r.lateMs));
        if (r.lateGate) ok &= s.number("late-gate", r.lateGate);
    }
    for (unsigned i = 0; i < r.valueCount; ++i) {
        const RecordValue &v = r.values[i];
        ok &= v.isString ? s.string(v.key, r.stringAt(v)) : s.number(v.key, v.number);
    }
    if (logTail) ok &= s.string("log-tail", logTail);
    ok &= s.endDict();
    return ok;
}

bool publishCfg(ResultSink &s, const CfgStats &cfg) {
    const CfgCounters &c = cfg.counters();
    bool ok = s.beginDict("BigSurfXeCfg");
    ok &= s.number("reads", toSigned(c.reads));
    ok &= s.number("writes", toSigned(c.writes));
    ok &= s.number("cached", toSigned(c.cached));
    ok &= s.number("refused", toSigned(c.refused));
    ok &= s.number("over-1ms", toSigned(c.over_1ms));
    ok &= s.number("max-us", toSigned(c.max_ns / 1000));
    ok &= s.beginArray("buckets");
    for (unsigned i = 0; i < kCfgBuckets; ++i) ok &= s.number(nullptr, toSigned(c.buckets[i]));
    ok &= s.endArray();
    ok &= s.beginArray("slow");
    for (unsigned i = 0; i < cfg.slowCount(); ++i) {
        const CfgSlowEntry &e = cfg.slow(i);
        ok &= s.beginDict(nullptr);
        ok &= s.number("reg", e.reg);
        ok &= s.number("width", e.width);
        ok &= s.string("rw", e.width == 0 ? "call" : e.rw == CfgRw::Read ? "r" : "w");
        ok &= s.number("us", toSigned(e.ns / 1000));
        ok &= s.number("stage", e.stage);
        ok &= s.string("tag", e.tag);
        ok &= s.endDict();
    }
    ok &= s.endArray();
    ok &= s.endDict();
    return ok;
}

bool publishUapi(ResultSink &s, const UapiStats &u) {
    bool ok = s.beginDict("BigSurfXeUapi");
    ok &= s.number("version", u.version);
    for (unsigned i = 0; i < kUapiCounterCount; ++i) ok &= s.number(kUapiCounterNames[i], toSigned(u.values[i]));
    ok &= s.beginDict("malloc-inuse");
    for (unsigned i = 0; i < u.mallocTypes && i < kUapiMallocMax; ++i)
        ok &= s.number(u.mallocInuse[i].name, toSigned(u.mallocInuse[i].inuse));
    ok &= s.endDict();
    ok &= s.endDict();
    return ok;
}

bool publishAll(ResultSink &s, const StageMachine &m, const CfgStats *cfg) {
    bool ok = publishState(s, m);
    for (int i = 1; i < kStageCount; ++i) ok &= publishStage(s, m, i, nullptr);
    if (cfg) ok &= publishCfg(s, *cfg);
    return ok;
}

}  // namespace bsxe
