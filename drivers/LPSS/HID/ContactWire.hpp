// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace BigSurfContact {

// Version 1 is a byte protocol, never a C++ object layout. All integers are LE.
// Header (40 bytes): magic:u32, version:u16, kind:u16, length:u32,
// capabilities:u32, sequence:u64, timestampNs:u64, transportGeneration:u64.
// Length is exact, including header; reserved bytes/bits MUST be zero.
constexpr uint32_t magic = 0x43545342; // "BSTC"
constexpr uint16_t version = 1;
constexpr unsigned maxContacts = 10, historyDepth = 8;
constexpr unsigned headerBytes = 40, contactBytes = 28, frameBaseBytes = 48;
constexpr unsigned maxFrameBytes = frameBaseBytes + contactBytes * maxContacts;
constexpr unsigned capabilitiesBytes = 56, commandBytes = 80;
constexpr int32_t coordinateMax = 32767;

enum class Kind : uint16_t { Capabilities = 1, Frame = 2, Command = 3 };
enum Capability : uint32_t {
    CompleteFrames = 1u << 0, Confidence = 1u << 1,
    ContactSuppression = 1u << 2, Pressure = 1u << 3,
    Area = 1u << 4, Orientation = 1u << 5, VerifiedHardwareMaximum = 1u << 6
};
constexpr uint32_t knownCapabilities = (1u << 7) - 1;
enum ContactFlag : uint16_t {
    Tip = 1u << 0, Confident = 1u << 1, ConfidenceValid = 1u << 2,
    Suppressed = 1u << 3, SuppressionValid = 1u << 4, ContactCancelled = 1u << 5,
    PressureValid = 1u << 6, AreaValid = 1u << 7, OrientationValid = 1u << 8
};
constexpr uint16_t knownContactFlags = (1u << 9) - 1;
enum FrameFlag : uint16_t {
    TrueAllUp = 1u << 0, SuppressedPresent = 1u << 1, FrameCancelled = 1u << 2
};
enum class Reason : uint16_t {
    None, OwnerDeath, SessionLoss, PenTakeover, TransportChange, Overflow,
    Malformed, SequenceGap, Release, ContactReplacement, DeviceRemoval, Suppression, NeutralUnknown
};
inline bool validReason(Reason r) { return unsigned(r) <= unsigned(Reason::NeutralUnknown); }

struct Header {
    uint32_t capabilities = CompleteFrames;
    // Nonzero sequence/generation; no wrap within a generation. Timestamp is host
    // monotonic nanoseconds (zero is a valid clock origin), NOT raw HID Scan Time.
    uint64_t sequence = 1, timestampNs = 0, transportGeneration = 1;
};
struct Contact {
    uint32_t id = 0;
    int32_t x = 0, y = 0; // normalized device axes, [0,32767], NOT display pixels
    uint16_t flags = 0;
    Reason reason = Reason::None;
    uint16_t pressure = 0; // optional normalized [0,65535], not pen pressure
    uint16_t width = 0, height = 0; // optional extents in normalized device axes
    int32_t orientation = 0; // optional signed 16.16 degrees, [-180,180]
};
struct Frame {
    Header header{};
    unsigned count = 0;
    uint16_t flags = 0;
    Reason reason = Reason::None;
    Contact contacts[maxContacts]{};
};
struct Capabilities {
    Header header{};
    // Software capacity is always 10, not evidence of the digitizer's maximum.
    // Zero means unknown. A verified maximum may exceed the software capacity.
    uint16_t hardwareMaximum = 0;
};
struct SessionToken {
    uint64_t low = 0, high = 0;
};
inline bool operator==(SessionToken a, SessionToken b) { return a.low == b.low && a.high == b.high; }
inline bool operator!=(SessionToken a, SessionToken b) { return !(a == b); }
inline bool nonzero(SessionToken t) { return t.low || t.high; }
enum class Operation : uint8_t { Claim = 1, Release = 2, ValidateOutput = 3 };
struct Command {
    Header header{};
    Operation operation = Operation::Claim;
    SessionToken token{};
    // Optimistic concurrency on EVERY command, including Claim. Claim's response
    // carries a NEW generation; ValidateOutput is not itself an output event.
    uint64_t outputGeneration = 0;
    // Latest complete frame observed by the requester. Header.sequence instead
    // counts commands within this ownership epoch; multiple commands per frame
    // are possible. Both cursors are checked atomically by the controlled sink.
    uint64_t observedFrameSequence = 0;
};

inline void put16(uint8_t *p, uint16_t v) {
    p[0] = uint8_t(v); p[1] = uint8_t(v >> 8);
}
inline void put32(uint8_t *p, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}
inline void put64(uint8_t *p, uint64_t v) {
    for (unsigned i = 0; i < 8; ++i) p[i] = uint8_t(v >> (8 * i));
}
inline uint16_t get16(const uint8_t *p) { return uint16_t(p[0] | uint16_t(p[1]) << 8); }
inline uint32_t get32(const uint8_t *p) {
    uint32_t v = 0; for (unsigned i = 0; i < 4; ++i) v |= uint32_t(p[i]) << (8 * i); return v;
}
inline uint64_t get64(const uint8_t *p) {
    uint64_t v = 0; for (unsigned i = 0; i < 8; ++i) v |= uint64_t(p[i]) << (8 * i); return v;
}
inline int32_t getSigned32(const uint8_t *p) {
    const uint32_t v = get32(p);
    return v <= 0x7fffffffU ? int32_t(v) : int32_t(int64_t(v) - 0x100000000LL);
}
inline bool valid(const Header &h) {
    return h.sequence && h.transportGeneration && (h.capabilities & CompleteFrames) &&
        !(h.capabilities & ~knownCapabilities);
}
inline bool valid(const Contact &c, uint32_t capabilities) {
    const unsigned f = c.flags;
    if ((f & ~unsigned(knownContactFlags)) || c.x < 0 || c.x > coordinateMax ||
        c.y < 0 || c.y > coordinateMax || !validReason(c.reason)) return false;
    if (bool(f & ContactCancelled) != (c.reason != Reason::None)) return false;
    if ((f & Confident) && !(f & ConfidenceValid)) return false;
    if ((f & Suppressed) && !(f & SuppressionValid)) return false;
    if ((f & ConfidenceValid) && !(capabilities & Confidence)) return false;
    if ((f & SuppressionValid) && !(capabilities & ContactSuppression)) return false;
    if ((f & PressureValid) ? !(capabilities & Pressure) : c.pressure != 0) return false;
    if ((f & AreaValid) ? (!(capabilities & Area) || c.width > coordinateMax || c.height > coordinateMax)
                        : (c.width != 0 || c.height != 0)) return false;
    if ((f & OrientationValid) ? (!(capabilities & Orientation) ||
        c.orientation < -180 * 65536 || c.orientation > 180 * 65536) : c.orientation != 0) return false;
    return true;
}
inline bool valid(const Frame &f) {
    if (!valid(f.header) || f.count > maxContacts || (f.flags & ~7u) || !validReason(f.reason) ||
        bool(f.flags & FrameCancelled) != (f.reason != Reason::None)) return false;
    if ((f.flags & TrueAllUp) && (f.flags & (SuppressedPresent | FrameCancelled))) return false;
    if ((f.flags & SuppressedPresent) && !(f.header.capabilities & ContactSuppression)) return false;
    for (unsigned i = 0; i < f.count; ++i) {
        const Contact &c = f.contacts[i];
        if (!valid(c, f.header.capabilities)) return false;
        if ((f.flags & TrueAllUp) && (c.flags & (Tip | Suppressed | ContactCancelled))) return false;
        // The aggregate can be known even when a filtered adapter cannot recover
        // WHICH contact was suppressed. It must not invent per-contact validity.
        if (((c.flags & Suppressed) || ((c.flags & (Tip | ConfidenceValid)) == (Tip | ConfidenceValid) &&
            !(c.flags & Confident))) && !(f.flags & SuppressedPresent)) return false;
        for (unsigned j = 0; j < i; ++j) if (c.id == f.contacts[j].id) return false;
    }
    return true;
}
inline bool genuineAllUp(const Frame &f) { return valid(f) && (f.flags & TrueAllUp); }
inline bool valid(const Capabilities &c) {
    return valid(c.header) && bool(c.header.capabilities & VerifiedHardwareMaximum) == (c.hardwareMaximum != 0);
}
inline bool valid(const Command &c) {
    return valid(c.header) && nonzero(c.token) && c.outputGeneration && c.observedFrameSequence &&
        unsigned(c.operation) >= unsigned(Operation::Claim) &&
        unsigned(c.operation) <= unsigned(Operation::ValidateOutput);
}

inline void encodeHeader(uint8_t *p, const Header &h, Kind kind, unsigned length) {
    put32(p, magic); put16(p + 4, version); put16(p + 6, uint16_t(kind)); put32(p + 8, length);
    put32(p + 12, h.capabilities); put64(p + 16, h.sequence); put64(p + 24, h.timestampNs);
    put64(p + 32, h.transportGeneration);
}
inline bool decodeHeader(const uint8_t *p, size_t length, Kind kind, Header &out) {
    if (!p || length < headerBytes || get32(p) != magic || get16(p + 4) != version ||
        get16(p + 6) != uint16_t(kind) || get32(p + 8) != length) return false;
    Header h{}; h.capabilities = get32(p + 12); h.sequence = get64(p + 16);
    h.timestampNs = get64(p + 24); h.transportGeneration = get64(p + 32);
    if (!valid(h)) return false;
    out = h; return true;
}
// Encoders return zero on invalid input/insufficient capacity, without writing.
// Decoders leave their output unchanged on ANY failure. There is no allocation.
inline size_t encodeFrame(uint8_t *p, size_t capacity, const Frame &f) {
    if (!p || !valid(f)) return 0;
    const unsigned length = frameBaseBytes + contactBytes * f.count;
    if (capacity < length) return 0;
    encodeHeader(p, f.header, Kind::Frame, length);
    put16(p + 40, uint16_t(f.count)); put16(p + 42, f.flags);
    put16(p + 44, uint16_t(f.reason)); put16(p + 46, 0);
    for (unsigned i = 0; i < f.count; ++i) {
        const Contact &c = f.contacts[i]; uint8_t *q = p + frameBaseBytes + i * contactBytes;
        put32(q, c.id); put32(q + 4, uint32_t(c.x)); put32(q + 8, uint32_t(c.y));
        put16(q + 12, c.flags); put16(q + 14, uint16_t(c.reason)); put16(q + 16, c.pressure);
        put16(q + 18, c.width); put16(q + 20, c.height); put16(q + 22, 0);
        put32(q + 24, uint32_t(c.orientation));
    }
    return length;
}
inline bool decodeFrame(const uint8_t *p, size_t length, Frame &out) {
    Frame f{};
    if (length < frameBaseBytes || length > maxFrameBytes ||
        !decodeHeader(p, length, Kind::Frame, f.header)) return false;
    f.count = get16(p + 40); f.flags = get16(p + 42); f.reason = Reason(get16(p + 44));
    if (f.count > maxContacts || length != frameBaseBytes + contactBytes * f.count || get16(p + 46)) return false;
    for (unsigned i = 0; i < f.count; ++i) {
        const uint8_t *q = p + frameBaseBytes + i * contactBytes; Contact &c = f.contacts[i];
        c.id = get32(q); c.x = getSigned32(q + 4); c.y = getSigned32(q + 8);
        c.flags = get16(q + 12); c.reason = Reason(get16(q + 14)); c.pressure = get16(q + 16);
        c.width = get16(q + 18); c.height = get16(q + 20); c.orientation = getSigned32(q + 24);
        if (get16(q + 22)) return false;
    }
    if (!valid(f)) return false;
    out = f; return true;
}
inline size_t encodeCapabilities(uint8_t *p, size_t capacity, const Capabilities &c) {
    if (!p || capacity < capabilitiesBytes || !valid(c)) return 0;
    encodeHeader(p, c.header, Kind::Capabilities, capabilitiesBytes);
    put16(p + 40, maxContacts); put16(p + 42, c.hardwareMaximum); put32(p + 44, coordinateMax);
    put16(p + 48, historyDepth); for (unsigned i = 50; i < capabilitiesBytes; ++i) p[i] = 0;
    return capabilitiesBytes;
}
inline bool decodeCapabilities(const uint8_t *p, size_t length, Capabilities &out) {
    Capabilities c{};
    if (length != capabilitiesBytes || !decodeHeader(p, length, Kind::Capabilities, c.header) ||
        get16(p + 40) != maxContacts || get32(p + 44) != coordinateMax || get16(p + 48) != historyDepth) return false;
    for (unsigned i = 50; i < capabilitiesBytes; ++i) if (p[i]) return false;
    c.hardwareMaximum = get16(p + 42);
    if (!valid(c)) return false;
    out = c; return true;
}
inline size_t encodeCommand(uint8_t *p, size_t capacity, const Command &c) {
    if (!p || capacity < commandBytes || !valid(c)) return 0;
    encodeHeader(p, c.header, Kind::Command, commandBytes); p[40] = uint8_t(c.operation);
    for (unsigned i = 41; i < 48; ++i) p[i] = 0;
    put64(p + 48, c.token.low); put64(p + 56, c.token.high); put64(p + 64, c.outputGeneration);
    put64(p + 72, c.observedFrameSequence);
    return commandBytes;
}
inline bool decodeCommand(const uint8_t *p, size_t length, Command &out) {
    Command c{};
    if (length != commandBytes || !decodeHeader(p, length, Kind::Command, c.header)) return false;
    for (unsigned i = 41; i < 48; ++i) if (p[i]) return false;
    c.operation = Operation(p[40]); c.token.low = get64(p + 48); c.token.high = get64(p + 56);
    c.outputGeneration = get64(p + 64); c.observedFrameSequence = get64(p + 72);
    if (!valid(c)) return false;
    out = c; return true;
}

enum class HistoryResult { First, Next, Gap, NewTransport, StaleTransport, StaleSequence, Invalid };
// Complete snapshots, oldest first. Missing IDs mean lift; ContactCancelled means
// cancellation, never a successful up/click. Gaps/new transport clear usable
// history; consumers must cancel rather than interpolate across them. No timestamp
// regression across this host clock's lifetime is accepted, including transport
// resets. Equality is allowed (coarse clocks). Recreate on a new host clock origin.
class FrameHistory {
public:
    HistoryResult accept(const Frame &f) {
        if (!valid(f)) return HistoryResult::Invalid;
        if (generation_ && f.header.transportGeneration < generation_) return HistoryResult::StaleTransport;
        const bool newTransport = generation_ && f.header.transportGeneration > generation_;
        const bool same = generation_ == f.header.transportGeneration;
        if (same && f.header.sequence <= sequence_) return HistoryResult::StaleSequence;
        if (generation_ && f.header.timestampNs < timestamp_) return HistoryResult::Invalid;
        const bool gap = same && f.header.sequence - sequence_ != 1;
        const HistoryResult result = !generation_ ? HistoryResult::First : newTransport ?
            HistoryResult::NewTransport : gap ? HistoryResult::Gap : HistoryResult::Next;
        if (newTransport || gap) clear();
        generation_ = f.header.transportGeneration; sequence_ = f.header.sequence; timestamp_ = f.header.timestampNs;
        frames_[next_] = f; next_ = (next_ + 1) % historyDepth;
        if (size_ < historyDepth) ++size_;
        return result;
    }
    // Discard samples without forgetting the anti-replay cursor.
    void clear() { size_ = next_ = 0; }
    // Reset both stored samples and the anti-replay cursor when a newly opened
    // connection starts its own sequence and transport-generation epoch.
    void resetSession() { size_ = next_ = 0; generation_ = sequence_ = timestamp_ = 0; }
    unsigned size() const { return size_; }
    const Frame *oldest(unsigned index) const {
        return index < size_ ? &frames_[(next_ + historyDepth - size_ + index) % historyDepth] : nullptr;
    }
private:
    Frame frames_[historyDepth]{};
    unsigned size_ = 0, next_ = 0;
    uint64_t generation_ = 0, sequence_ = 0, timestamp_ = 0;
};

// ContactFrames.hpp converts complete unfiltered RawFrame snapshots. The older
// TouchFrames::Frame remains a confidence-filtered pointer view, not an IPC source.
// Do NOT manufacture pressure, extents, orientation or hardwareMaximum. Unknown/
// filtered empty is flags=0 or SuppressedPresent, NEVER TrueAllUp. Kernel transport
// and session integration must publish only complete snapshots, not hybrid packets.
} // namespace BigSurfContact
