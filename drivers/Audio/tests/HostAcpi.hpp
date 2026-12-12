// SPDX-License-Identifier: BSD-3-Clause
// Host stand-in for evaluated ACPI objects (what IOACPIPlatformDevice::evaluateObject
// returns), seen by the decoder through AcpiNode/AcpiScope.
#pragma once
#include "../AcpiProperties.hpp"
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace HostAcpi {
using BigSurfAudio::AcpiKind;
using BigSurfAudio::AcpiNode;
using BigSurfAudio::AcpiOps;
using BigSurfAudio::AcpiScope;

struct Value {
    AcpiKind kind = AcpiKind::None;
    uint64_t integer = 0;
    std::string bytes;                  // String or Buffer
    std::vector<Value> elements;        // Package
};

inline Value I(uint64_t v) { Value x; x.kind = AcpiKind::Integer; x.integer = v; return x; }
inline Value S(const std::string &s) { Value x; x.kind = AcpiKind::String; x.bytes = s; return x; }
inline Value B(const std::string &b) { Value x; x.kind = AcpiKind::Buffer; x.bytes = b; return x; }
inline Value B(const uint8_t *p, size_t n) { return B(std::string(reinterpret_cast<const char *>(p), n)); }
inline Value P(std::vector<Value> e) { Value x; x.kind = AcpiKind::Package; x.elements = std::move(e); return x; }
inline Value Pair(const std::string &key, Value v) { return P({S(key), std::move(v)}); }
inline Value Uuid(const uint8_t *u) { return B(u, 16); }

inline const AcpiOps *ops() {
    static const AcpiOps o = {
        [](const void *h) { return static_cast<const Value *>(h)->kind; },
        [](const void *h) { return static_cast<const Value *>(h)->integer; },
        [](const void *h, size_t *n) { auto v = static_cast<const Value *>(h); *n = v->bytes.size(); return v->bytes.data(); },
        [](const void *h, size_t *n) {
            auto v = static_cast<const Value *>(h); *n = v->bytes.size();
            return reinterpret_cast<const uint8_t *>(v->bytes.data());
        },
        [](const void *h) { return static_cast<const Value *>(h)->elements.size(); },
        [](const void *h, size_t i) -> const void * { return &static_cast<const Value *>(h)->elements[i]; },
    };
    return &o;
}

inline AcpiNode node(const Value &v) { AcpiNode n; n.handle = &v; n.ops = ops(); return n; }

// One device's named objects; resolve() counts evaluations.
struct Device {
    std::map<std::string, Value> names;
    unsigned evaluations = 0;
    AcpiScope scope() {
        AcpiScope s;
        s.context = this;
        s.resolve = [](void *c, const char *name) {
            auto d = static_cast<Device *>(c);
            ++d->evaluations;
            auto it = d->names.find(name);
            return it == d->names.end() ? AcpiNode() : node(it->second);
        };
        return s;
    }
    AcpiNode dsd() { return node(names.at("_DSD")); }
};

// Reader for the stream tests/dsl_objects.py writes.
struct Stream {
    const std::string &data;
    size_t at = 0;
    bool ok = true;
    explicit Stream(const std::string &d) : data(d) {}
    uint64_t le(unsigned n) {
        if (at + n > data.size()) { ok = false; return 0; }
        uint64_t v = 0;
        for (unsigned i = 0; i < n; ++i) v |= uint64_t(uint8_t(data[at + i])) << (8 * i);
        at += n;
        return v;
    }
    std::string raw(size_t n) {
        if (at + n > data.size()) { ok = false; return {}; }
        std::string s = data.substr(at, n); at += n; return s;
    }
    char tag() { return at < data.size() ? data[at++] : (ok = false, 0); }
    Value value() {
        switch (tag()) {
        case 'I': return I(le(8));
        case 'S': { auto n = le(4); return S(raw(n)); }
        case 'B': { auto n = le(4); return B(raw(n)); }
        case 'P': {
            auto n = le(4); std::vector<Value> e;
            for (uint64_t i = 0; i < n && ok; ++i) e.push_back(value());
            return P(std::move(e));
        }
        }
        ok = false;
        return Value();
    }
    std::map<std::string, Device> devices() {
        std::map<std::string, Device> out;
        while (ok && at < data.size()) {
            if (tag() != 'D') { ok = false; break; }
            auto n = le(2); std::string path = raw(n); Device &d = out[path];
            for (char t = tag(); ok && t == 'N'; t = tag()) {
                std::string name = raw(4);
                d.names[name] = value();
            }
        }
        return out;
    }
};

}  // namespace HostAcpi
