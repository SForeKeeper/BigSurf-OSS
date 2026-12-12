// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <IOKit/IOService.h>
#include "TouchBindings.hpp"
namespace BigSurfTouch {
// A5 TouchBindings in the registry: an array of dictionaries of numbers, one per
// row, with these keys (as KeyRemap in BigSurfaceHIDDriver's KeyRemapRegistry.hpp).
// Kind, Where and Output are the numbers in TouchBindings.hpp. A11 the eleventh key,
// Hold, is optional: a row without it has no hold stage.
static const char *const bindingKeys[] = {"Id", "Kind", "Where", "FingersLo", "FingersHi", "Output", "From", "To", "Depth", "Travel", "Hold"};
constexpr unsigned bindingKeyCount = sizeof(bindingKeys) / sizeof(bindingKeys[0]), requiredBindingKeys = 10;
// The structure only; validateBindings checks the limits.
inline bool parseBindings(OSObject *object, BindingRow *rows, unsigned &count) {
    OSArray *list = OSDynamicCast(OSArray, object);
    if (!list || list->getCount() > maxBindingRows) return false;
    for (unsigned i = 0; i < list->getCount(); ++i) {
        OSDictionary *d = OSDynamicCast(OSDictionary, list->getObject(i));
        if (!d || (d->getCount() != requiredBindingKeys && d->getCount() != bindingKeyCount)) return false;
        uint64_t v[bindingKeyCount] = {};
        for (unsigned k = 0; k < bindingKeyCount; ++k) {
            OSNumber *n = OSDynamicCast(OSNumber, d->getObject(bindingKeys[k]));
            if (!n && k >= requiredBindingKeys && d->getCount() == requiredBindingKeys) continue;
            // From, To and Travel are 16 bits, the rest 8.
            const uint64_t max = k == 6 || k == 7 || k == 9 ? 0xffff : 0xff;
            if (!n || n->unsigned64BitValue() > max) return false;
            v[k] = n->unsigned64BitValue();
        }
        rows[i] = BindingRow{uint8_t(v[0]), uint8_t(v[1]), uint8_t(v[2]), uint8_t(v[3]), uint8_t(v[4]), uint8_t(v[5]),
                             uint16_t(v[6]), uint16_t(v[7]), uint8_t(v[8]), uint16_t(v[9]), uint8_t(v[10])};
    }
    count = list->getCount();
    return true;
}
// The custom table as written (an empty array while the preset's is in use).
inline void publishBindings(IOService *service, const BindingTable &table) {
    OSArray *list = OSArray::withCapacity(table.count ? table.count : 1);
    if (!list) return;
    for (unsigned i = 0; i < table.count; ++i) {
        const BindingRow &r = table.rows[i];
        const uint64_t v[bindingKeyCount] = {r.id, r.kind, r.where, r.fingersLo, r.fingersHi, r.output, r.from, r.to, r.depth, r.travel, r.hold};
        // Hold only on a hold stage, so a table without one reads back as written.
        const unsigned keys = r.hold ? bindingKeyCount : requiredBindingKeys;
        OSDictionary *d = OSDictionary::withCapacity(keys);
        if (!d) continue;
        for (unsigned k = 0; k < keys; ++k) {
            OSNumber *n = OSNumber::withNumber(v[k], 32);
            if (n) { d->setObject(bindingKeys[k], n); n->release(); }
        }
        list->setObject(d); d->release();
    }
    service->setProperty("TouchBindings", list);
    list->release();
}
} // namespace BigSurfTouch
