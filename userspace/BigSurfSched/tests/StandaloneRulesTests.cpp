// SPDX-License-Identifier: GPL-2.0-or-later
// Pass synthetic power changes and app identities through Rules.hpp to snapshot validation.
#include "../Rules.hpp"
#include <cassert>
#include <cstdio>

using namespace bss;

int main() {
    const auto ac = autoMode({true, false, 10}, 20);
    const auto battery = autoMode({false, false, 21}, 20);
    const auto low = autoMode({false, false, 20}, 20);
    assert(ac == PolicyMode::Performance);
    assert(battery == PolicyMode::Balanced);
    assert(low == PolicyMode::Saver && autoMode({true, true, 75}, 20) == low);

    ModeSelector mode(100);
    assert(mode.update(ac, 0));
    assert(!mode.update(low, 20) && !mode.update(ac, 110));
    assert(!mode.update(battery, 150));
    assert(!mode.update(battery, 249) && mode.effective() == ac);
    assert(mode.update(battery, 250) && mode.effective() == battery);
    assert(mode.setOwner(true, ac));
    assert(!mode.update(low, 300) && !mode.update(low, 400));
    assert(mode.effective() == ac && mode.automatic() == low);
    assert(mode.setOwner(false, ac) && mode.effective() == low);

    Rules rules, parsed;
    setAppRule(rules, {MatchKind::Bundle, "org.example.Reader", Override::Eco});
    setAppRule(rules, {MatchKind::Path, "/Demo/Reader.app", Override::Perf});
    std::string error;
    assert(!parseRules(R"({"version":2})", parsed, error));
    assert(!parseRules(R"({"unknown":true})", parsed, error));
    assert(parseRules(serializeRules(rules), parsed, error));
    assert(parsed.apps.size() == 2);
    ProcessIdentity process {"/Demo/Reader.app/Contents/Helper", "", "org.example.Reader", ""};
    process.app = outermostApp(process.path);
    assert(process.app == "/Demo/Reader.app");
    assert(matchProcess(parsed.apps, process, nullptr) == Override::Eco);
    process.bundle.clear();
    assert(matchProcess(parsed.apps, process, nullptr) == Override::Perf);
    assert(matchProcess(parsed.apps, {}, nullptr) == Override::Auto);

    std::vector<LiveOverride> live;
    for (unsigned i = 0; i < MaxOverrides + 1; ++i)
        live.push_back({int32_t(400 + i), 9000 + i, 2, Override::Eco});
    for (unsigned i = 0; i < ModeCount; ++i) {
        unsigned excess = 0;
        auto input = makeInput(parsed, PolicyMode(i), 42, live, &excess);
        assert(excess == 1 && input.overrideCount == MaxOverrides);
        assert(input.generation == 42 && input.mode == PolicyMode(i));
        assert(validateInput(input, sizeof(input), DefaultTopology) == InputError::None);
    }
    std::puts("StandaloneRulesTests passed");
}
