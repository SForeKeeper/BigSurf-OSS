#pragma once
#include <IOKit/IOService.h>
#include "KeyRemap.hpp"
namespace TypeCover {
inline bool parseRemap(OSObject* object, RemapTable& table) {
    OSArray* list = OSDynamicCast(OSArray, object);
    if (!list || list->getCount() > RemapTable::kMaxEntries) return false;
    RemapEntry entries[RemapTable::kMaxEntries];
    static const char* const names[] = {"FromPage", "FromUsage", "ToPage", "ToUsage"};
    for (unsigned i = 0; i < list->getCount(); ++i) {
        OSDictionary* pair = OSDynamicCast(OSDictionary, list->getObject(i));
        if (!pair || pair->getCount() != 4) return false;
        UInt16 v[4];
        for (unsigned k = 0; k < 4; ++k) {
            OSNumber* n = OSDynamicCast(OSNumber, pair->getObject(names[k]));
            if (!n || n->unsigned64BitValue() > 0xffff) return false;
            v[k] = static_cast<UInt16>(n->unsigned64BitValue());
        }
        entries[i] = {{v[0], v[1]}, {v[2], v[3]}};
    }
    return table.assign(entries, list->getCount());
}
// #883 one message per Copilot press under the "action" target, to the
// service's interest clients (the touch agent); the argument is the press's
// number in KeyboardCopilotActionPresses.
static const UInt32 kCopilotActionMessage = static_cast<UInt32>(iokit_vendor_specific_msg(kCopilotActionMessageCode));
// `count` presses, the last of them number `last`; sent outside any lock of
// the caller's (messageClients takes the service's interest lock).
inline void sendCopilotActions(IOService* service, uint32_t count, uint32_t last) {
    for (uint32_t n = count; n; --n)
        service->messageClients(kCopilotActionMessage, reinterpret_cast<void*>(uintptr_t(last - n + 1)));
}
inline void sendCopilotActions(IOService* service, CopilotKeyState& state) {
    uint32_t n = state.takeActions();
    sendCopilotActions(service, n, state.actionPresses);
}
inline void publishKeySettings(IOService* service, const RemapTable& table, const KeyOptions& options) {
    service->setProperty("KeyModifierSwap", options.swapOptionCommand);
    service->setProperty("KeyFunctionRow", options.standardFunctionKeys ? "standard" : "special");
    service->setProperty("KeyCopilotTarget", options.copilotTarget < kCopilotTargetCount
        ? kCopilotTargets[options.copilotTarget].name : kCopilotTargets[0].name);
    OSArray* list = OSArray::withCapacity(table.count ? table.count : 1);
    if (!list) return;
    static const char* const names[] = {"FromPage", "FromUsage", "ToPage", "ToUsage"};
    for (unsigned i = 0; i < table.count; ++i) {
        const RemapEntry& e = table.entries[i];
        const UInt16 v[] = {e.from.page, e.from.usage, e.to.page, e.to.usage};
        OSDictionary* pair = OSDictionary::withCapacity(4);
        for (unsigned k = 0; pair && k < 4; ++k) {
            OSNumber* n = OSNumber::withNumber(v[k], 32);
            if (n) { pair->setObject(names[k], n); n->release(); }
        }
        if (pair) { list->setObject(pair); pair->release(); }
    }
    service->setProperty("KeyRemap", list);
    service->setProperty("KeyRemapCount", table.count, 32);
    list->release();
}
// The Copilot key's form counters and last output (KeyRemap.hpp
// CopilotKeyState); `published` holds what the registry shows, so a
// property is written only when it changes, or all of them with `all`.
inline void publishCopilotReadouts(IOService* service, const CopilotKeyState& now, CopilotKeyState& published, bool all = false) {
    struct { const char* name; uint32_t CopilotKeyState::*field; } const keys[] = {
        {"KeyboardCopilotChordPresses", &CopilotKeyState::chordPresses},
        {"KeyboardCopilotStagedPresses", &CopilotKeyState::stagedPresses},
        {"KeyboardCopilotF23Presses", &CopilotKeyState::f23Presses},
        {"KeyboardCopilotConsumerPresses", &CopilotKeyState::consumerPresses},
        {"KeyboardCopilotOutput", &CopilotKeyState::output},
        {"KeyboardCopilotActionPresses", &CopilotKeyState::actionPresses},
    };
    for (const auto& k : keys) {
        if (!all && now.*(k.field) == published.*(k.field)) continue;
        published.*(k.field) = now.*(k.field);
        service->setProperty(k.name, published.*(k.field), 32);
    }
}
}
