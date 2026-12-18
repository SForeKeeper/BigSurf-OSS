// SPDX-License-Identifier: MIT
// Host driver of the stage-1 self-test: runs bsxe_selftest_run() against the host-compiled shim subjects,
// checks every emitted record against the v1 log contract with X3's LogLine (the kernel service builds the
// same line), checks the outcome against this binary's expectation, and prints one JSON object on stdout
// ({"suite", "PASS", "FAIL", "expect_fail", "records", ...}) for tools/test-gpu-xe.py host. Diagnostics go to
// stderr.
//
// Expectation (compile time): BSXE_ST_EXPECT_FAIL is a comma-separated list of subtests that must fail
// (negative controls: the unfixed linux_schedule.c, or linux_rcu.c with the pre-0040 unlock); every other
// host-runnable subtest must pass, and every device-only subtest must report skipped with why=device-only.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../../../glue/core/LogLine.hpp"

extern "C" {
#include "../../../glue/selftest/bsxe_selftest.h"
}
#include "host_os.h"

#ifndef BSXE_ST_EXPECT_FAIL
#define BSXE_ST_EXPECT_FAIL ""
#endif
#ifndef BSXE_ST_SUITE
#define BSXE_ST_SUITE "selftest-host"
#endif

namespace {

struct Emitted {
    int rc;
    std::string line;
    bool ok;
};

std::vector<Emitted> &emitted() {
    static std::vector<Emitted> v;
    return v;
}

bool listed(const char *list, const char *name) {
    std::string s(list), n(name);
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t end = s.find(',', pos);
        if (end == std::string::npos)
            end = s.size();
        if (s.compare(pos, end - pos, n) == 0 && end - pos == n.size())
            return true;
        pos = end + 1;
    }
    return false;
}

std::string jsonStr(const std::string &s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char esc[8];
            std::snprintf(esc, sizeof(esc), "\\u%04x", static_cast<unsigned>(c));
            out += esc;
        } else {
            out += c;
        }
    }
    return out + "\"";
}

}  // namespace

// ThreadSanitizer: ConcurrencyKit's ck_pr loads and stores are volatile accesses ordered by explicit fences (its
// documented memory model; ck_pr.h "md" primitives), which TSan cannot see as atomics. Only races where one side
// is such a primitive are suppressed; every other race in the shim subjects, the fake or the cases still fails.
extern "C" const char *__tsan_default_suppressions() {
    return "race:ck_pr_md_load_\nrace:ck_pr_md_store_\n";
}

extern "C" void bsxe_host_emit(int rc, const char *pairs) {
    static char storage[bsxe::kLogLineMax + 1];
    static uint64_t seq = 0;
    bsxe::LogLine line(storage, sizeof(storage));
    bool ok = line.begin(++seq, 0, 1, bsxe::Event::Step, rc);
    ok = line.addPairs(pairs) && ok;
    const char *text = line.finish();
    ok = ok && line.dropped() == 0;
    emitted().push_back({rc, text, ok});
    std::fprintf(stderr, "%s%s\n", text, ok ? "" : "    <-- violates the v1 contract");
}

int main() {
    static bsxe_st_report report;
    static bsxe_st_record inventory[BSXE_ST_MAX];
    bsxe_st_env env = {};
    const char *expectFail = BSXE_ST_EXPECT_FAIL;

    hostkpi_start();
    unsigned ninv = bsxe_selftest_inventory(inventory, BSXE_ST_MAX);
    int stageRc = bsxe_selftest_run(&env, &report);

    unsigned pass = 0, fail = 0;
    std::string records;
    for (unsigned i = 0; i < report.n; i++) {
        const bsxe_st_record &r = report.rec[i];
        bool device = r.where == BSXE_ST_DEVICE_ONLY;
        bool expected;
        const char *outcome;
        if (device) {
            expected = r.rc == BSXE_ST_SKIP && std::strstr(r.detail, "why=device-only") != nullptr;
            outcome = "device-only";
        } else if (listed(expectFail, r.name)) {
            expected = r.rc < 0;
            outcome = expected ? "failed-as-expected" : "control-did-not-fail";
        } else {
            expected = r.rc == BSXE_ST_PASS;
            outcome = expected ? "pass" : (r.rc == 0 ? "unexpected-skip" : "fail");
        }
        bool lineOk = i < emitted().size() && emitted()[i].ok && emitted()[i].rc == r.rc;
        char key[BSXE_ST_KEY_MAX];
        bool keyOk = bsxe_st_registry_key(&r, key, sizeof(key)) > 0 && bsxe::logKeyValid(key);
        if (expected && lineOk && keyOk)
            pass++;
        else
            fail++;
        if (!records.empty())
            records += ",";
        records += "{\"name\":" + jsonStr(r.name) + ",\"class\":" + jsonStr(r.cls) +
                   ",\"where\":" + jsonStr(device ? "device" : "host+device") +
                   ",\"required\":" + std::to_string(r.required) + ",\"rc\":" + std::to_string(r.rc) +
                   ",\"ms\":" + std::to_string(r.elapsed_ms) + ",\"outcome\":" + jsonStr(outcome) +
                   ",\"line_ok\":" + (lineOk ? "true" : "false") + ",\"key\":" + jsonStr(key) +
                   ",\"line\":" + jsonStr(i < emitted().size() ? emitted()[i].line : "") + "}";
    }
    // Every expected-to-fail name must exist and be host-runnable, or the control proves nothing.
    std::string missing;
    for (std::string s(expectFail); !s.empty();) {
        size_t c = s.find(',');
        std::string n = s.substr(0, c);
        bool found = false;
        for (unsigned i = 0; i < report.n; i++)
            found = found || (n == report.rec[i].name && report.rec[i].where != BSXE_ST_DEVICE_ONLY);
        if (!found) {
            missing += missing.empty() ? n : "," + n;
            fail++;
        }
        s = c == std::string::npos ? "" : s.substr(c + 1);
    }
    // Console output per printf format, and how much of it ran with interrupts off on NullMoth (run_host.py
    // checks the E-NMX-RCUPR formats).
    std::string console;
    const char *fmt;
    unsigned total, irqoff;
    for (unsigned i = 0; hostkpi_console_stat(i, &fmt, &total, &irqoff) == 0; i++) {
        if (!console.empty())
            console += ",";
        console += "{\"fmt\":" + jsonStr(fmt) + ",\"n\":" + std::to_string(total) +
                   ",\"irqoff\":" + std::to_string(irqoff) + "}";
    }
    bool inventoryOk = ninv == report.n;
    if (!inventoryOk)
        fail++;

    std::printf("{\"suite\":%s,\"PASS\":%u,\"FAIL\":%u,\"expect_fail\":%s,\"stage_rc\":%d,"
                "\"passed\":%u,\"failed\":%u,\"skipped\":%u,\"inventory_ok\":%s,\"missing_controls\":%s,"
                "\"console\":[%s],\"records\":[%s]}\n",
                jsonStr(BSXE_ST_SUITE).c_str(), pass, fail, jsonStr(expectFail).c_str(), stageRc, report.passed,
                report.failed, report.skipped, inventoryOk ? "true" : "false", jsonStr(missing).c_str(),
                console.c_str(), records.c_str());
    std::fflush(stdout);
    // Threads a failed control left stuck (a grace period that never ends) must not keep the process alive.
    std::_Exit(fail == 0 ? 0 : 1);
}
