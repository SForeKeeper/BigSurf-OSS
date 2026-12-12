// SPDX-License-Identifier: BSD-3-Clause
#include "MccPolicy.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok, const char *why) { ++checks; if (!ok) { std::fprintf(stderr, "FAIL %s\n", why); std::exit(1); } }

static std::vector<uint8_t> response(uint32_t status, uint16_t mcc, uint8_t source,
                                     const std::vector<uint32_t> &flags) {
    std::vector<uint8_t> b(24 + flags.size() * 4, 0);
    put32(b.data(), status); put16(b.data() + 4, mcc); put32(b.data() + 8, 0x12345678);
    put16(b.data() + 12, 0x1234); put16(b.data() + 14, 1); b[16] = source;
    put32(b.data() + 20, static_cast<uint32_t>(flags.size()));
    for (size_t i = 0; i < flags.size(); ++i) put32(b.data() + 24 + i * 4, flags[i]);
    return b;
}

int main() {
    // Literal v8-compatible response prefix followed by two LE DWORD channel flags.
    const uint8_t literal[] = {
        0,0,0,0, 0x53,0x55, 0,0, 0x78,0x56,0x34,0x12, 0x34,0x12, 1,0,
        2,0,0,0, 2,0,0,0, 9,0,0,0, 0x19,0,0,0
    };
    MccResponse parsed;
    check(parsed.parse({literal, sizeof(literal)}), "literal v8 response parsed");
    check(parsed.status == 0 && parsed.mcc == 0x5553 && parsed.capabilities == 0x12345678 &&
          parsed.elapsed == 0x1234 && parsed.geographicInfo == 1 && parsed.source == 2 &&
          parsed.channelCount == 2 && parsed.channelFlags[0] == 9 && parsed.channelFlags[1] == 0x19 &&
          parsed.meaning == MccResponse::Meaning::Changed, "all fixed-prefix metadata retained");
    MccResponse snapshot = parsed;
    for (size_t n = 0; n < sizeof(literal); ++n)
        check(!parsed.parse({literal, n}) && parsed.status == snapshot.status &&
              parsed.channelFlags[0] == snapshot.channelFlags[0], "every truncated response is transactional");
    auto bad = response(0, 0x5553, 2, {9}); bad.push_back(0);
    check(!parsed.parse({bad.data(), bad.size()}), "trailing response bytes rejected");
    bad = response(0, 0x5553, 2, {}); put32(bad.data() + 20, 116);
    check(!parsed.parse({bad.data(), bad.size()}), "firmware channel count above 115 rejected");
    auto max = response(0, 0x5553, 2, std::vector<uint32_t>(115, 9));
    check(parsed.parse({max.data(), max.size()}) && parsed.channelCount == 115, "firmware maximum channel count accepted");
    auto shortCount = response(0, 0x5553, 2, {9, 9}); put32(shortCount.data() + 20, 1);
    check(!parsed.parse({shortCount.data(), shortCount.size()}), "count/payload mismatch rejected");
    for (uint32_t status : {0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U}) {
        auto wire = response(status, 0x5553, 2, {9});
        check(parsed.parse({wire.data(), wire.size()}), "defined firmware status parsed");
        const auto expected = status == 0 || status == 4 ? MccResponse::Meaning::Changed :
                              status == 1 ? MccResponse::Meaning::Current : MccResponse::Meaning::Fallback;
        check(parsed.meaning == expected && parsed.usableProfile(),
              "all known statuses retain exact meaning and usable returned map");
    }
    auto unknown = response(9, 0x5553, 2, {9});
    check(!parsed.parse({unknown.data(), unknown.size()}), "unknown status cannot publish policy");

    // NVM and MCC intersection; a second refresh is rebuilt from NVM, not stale output.
    const MccChannel base[] = {{1,9},{6,25},{36,9},{149,1},{11,0}};
    auto profileA = response(0, 0x5553, 2, {1,0,9,9,9});
    MccResponse a; check(a.parse({profileA.data(), profileA.size()}), "first profile parsed");
    MccEffectivePolicy effective;
    check(effective.refresh(base, 5, a), "first policy composed");
    check(effective.count2G == 3 && effective.count5G == 2 && effective.band2G[0].enabled &&
          effective.band2G[0].passive && !effective.band2G[1].enabled && effective.band2G[1].passive &&
          !effective.band2G[2].enabled && effective.band2G[2].passive &&
          effective.band5G[0].enabled && !effective.band5G[0].passive &&
          effective.band5G[1].enabled && effective.band5G[1].passive,
          "NVM availability and passive restrictions intersect MCC flags");
    auto profileB = response(0, 0x4341, 4, {9,9,9,9,9}); MccResponse b;
    check(b.parse({profileB.data(), profileB.size()}) && effective.refresh(base, 5, b), "second profile refresh accepted");
    check(effective.band2G[0].enabled && !effective.band2G[0].passive &&
          effective.band2G[1].enabled && effective.band2G[1].passive &&
          !effective.band2G[2].enabled && effective.band5G[1].enabled && effective.band5G[1].passive,
          "new MCC policy refreshes stale restrictions but never enables NVM-disabled channel");
    auto fallback = response(5, 0x4341, 2, {9,9}); MccResponse f;
    check(f.parse({fallback.data(), fallback.size()}) && f.meaning == MccResponse::Meaning::Fallback &&
          effective.refresh(base, 5, f) && effective.band2G[0].enabled &&
          effective.band2G[1].enabled && !effective.band5G[0].enabled &&
          !effective.band5G[1].enabled,
          "known fallback status applies its shorter map and disables omitted channels");
    check(effective.refresh(base, 5, b) && effective.band5G[0].enabled &&
          effective.band5G[0].passive == false && effective.band5G[1].enabled && effective.band5G[1].passive,
          "later full refresh restores policy from NVM base, not stale masks");
    MccChannel tooMany[52] = {};
    for (unsigned i = 0; i < 52; ++i) tooMany[i] = {static_cast<uint8_t>(i % 14 + 1), 9};
    auto many = response(0, 0x5553, 2, std::vector<uint32_t>(52, 9)); MccResponse m;
    check(m.parse({many.data(), many.size()}) && !effective.refresh(tooMany, 52, m) &&
          effective.band5G[0].enabled && effective.band5G[0].passive == false,
          "legacy per-band 51-channel capacity failure does not partially publish policy");

    // CHUB v1/v2 share the 4-byte {MCC, source, reserved} payload.
    const uint8_t chubWifi[] = {'S','U',5,0}; ChubUpdate update;
    check(update.parse({chubWifi, sizeof(chubWifi)}, 1, false) && update.mcc == 0x5553 &&
          update.action == ChubAction::RequestUpdate, "unassociated Wi-Fi CHUB update requests supplied MCC/source");
    check(update.parse({chubWifi, sizeof(chubWifi)}, 2, true) &&
          update.action == ChubAction::IgnoreAssociatedWifi, "associated Wi-Fi-source CHUB update ignored");
    const uint8_t cellular[] = {'A','C',4,0,0xaa};
    check(update.parse({cellular, sizeof(cellular)}, 2, true) && update.action == ChubAction::RequestUpdate,
          "associated non-Wi-Fi CHUB update accepted with supported extension bytes");
    const uint8_t world[] = {'0','0',16,0};
    check(update.parse({world, sizeof(world)}, 1, false) && update.action == ChubAction::RequestUpdate,
          "world MCC and get-current source accepted");
    const uint8_t defaultMcc[] = {'Z','Z',7,0};
    check(update.parse({defaultMcc, sizeof(defaultMcc)}, 2, false), "NVM-default MCC accepted");
    ChubUpdate stable = update;
    const uint8_t badCountry[] = {'u','s',2,0};
    check(!update.parse({badCountry, sizeof(badCountry)}, 1, false) && update.mcc == stable.mcc,
          "lowercase country rejected transactionally");
    const uint8_t badSource[] = {'U','S',6,0};
    check(!update.parse({badSource, sizeof(badSource)}, 1, false), "reserved source rejected");
    check(!update.parse({chubWifi, 3}, 1, false) && !update.parse({chubWifi, 4}, 3, false),
          "truncated and unsupported CHUB versions rejected");
    uint8_t contracts[]={0xc8,1,1,10,0xc9,0,99,2};
    check(mccVersions({contracts,2}), "c107 MCC command v1 response v10 CHUB v2 audited");
    contracts[3]=8;contracts[7]=1;
    check(mccVersions({contracts,2}), "audited v8 response and CHUB v1 accepted");
    for(auto version : {0,3,4,9,11,99}) {
        contracts[3]=static_cast<uint8_t>(version);
        check(!mccVersions({contracts,2}), "unimplemented response layout fails closed");
    }
    contracts[3]=10;contracts[2]=2;
    check(!mccVersions({contracts,2}), "unimplemented MCC command version rejected");
    check(!mccVersions({nullptr,0}), "missing contracts never guessed");
    MccDeferred mailbox;mailbox.reset(true);
    check(mailbox.blocked() && mailbox.bind(42) && !mailbox.bind(41), "mailbox binds only fresh startup epoch");
    mailbox.pending=true;mailbox.invalid=true;mailbox.querying=true;mailbox.valid=true;mailbox.stateDeferred=true;
    mailbox.reset();
    check(!mailbox.accepting && !mailbox.pending && !mailbox.querying && !mailbox.invalid &&
          !mailbox.stateDeferred && mailbox.blocked() && !mailbox.bind(42), "teardown atomically discards all old epoch work");
    // Linux semantics: a pending refresh keeps the applied map in force. Only a
    // missing/invalid policy or the synchronous query itself blocks host work.
    mailbox.reset(true); mailbox.valid = true;
    check(!mailbox.blocked(), "applied policy is not blocked");
    mailbox.pending = true;
    check(!mailbox.blocked(), "pending CHUB refresh does not gate the applied map");
    mailbox.querying = true; check(mailbox.blocked(), "running query gates briefly");
    mailbox.querying = false; mailbox.invalid = true; check(mailbox.blocked(), "invalid CHUB/response blocks");
    mailbox.invalid = false; mailbox.valid = false; check(mailbox.blocked(), "no applied policy blocks");
    struct Slot { uint16_t ic_flags = 0; } slots[256];
    slots[1].ic_flags = 1; slots[36].ic_flags = 1; slots[0].ic_flags = 1; slots[197].ic_flags = 1;
    check(scanChannelEnabled(slots, 1) && scanChannelEnabled(slots, 36) && !scanChannelEnabled(slots, 2),
          "scan results only from channels enabled by the applied map");
    check(!scanChannelEnabled(slots, 0) && !scanChannelEnabled(slots, 197) && !scanChannelEnabled<Slot>(nullptr, 1),
          "channel 0, out-of-plan numbers and a missing table never pass");
    std::printf("PASS MccPolicyTests checks=%u\n", checks);
}
