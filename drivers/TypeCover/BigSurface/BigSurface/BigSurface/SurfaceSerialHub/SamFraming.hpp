// Portable, bounded SSH wire decoding shared by the driver and host tests.
#ifndef BIGSURF_SAM_FRAMING_HPP
#define BIGSURF_SAM_FRAMING_HPP
#include <stddef.h>
#include <stdint.h>

namespace BigSurfSAM {
// Linux ssh_packet_layer.c SSH_PTL_RX_BUF_LEN: the largest message the
// parser accepts (sshp_parse_frame maxlen), header and both CRCs included.
static const size_t FrameCapacity = 4096;
static inline bool responseFits(size_t capacity, size_t actual, bool exact) {
    return actual <= capacity && (!exact || actual == capacity);
}
static inline uint16_t read16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
static inline uint16_t crc16(const uint8_t *bytes, size_t length) {
    uint16_t crc = 0xffff;
    while (length--) {
        crc ^= static_cast<uint16_t>(*bytes++) << 8;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc & 0x8000) ? static_cast<uint16_t>((crc << 1) ^ 0x1021) : static_cast<uint16_t>(crc << 1);
    }
    return crc;
}
// Why a decode was rejected (SAMInvalidFrameLog).
enum class InvalidReason : uint8_t { None, HeaderCRC, PayloadCRC, TypeLength, OverCapacity };
static inline const char *invalidReasonName(InvalidReason reason) {
    switch (reason) {
    case InvalidReason::None: return "none";
    case InvalidReason::HeaderCRC: return "header-crc";
    case InvalidReason::PayloadCRC: return "payload-crc";
    case InvalidReason::TypeLength: return "type-length";
    case InvalidReason::OverCapacity: return "over-capacity";
    }
    return "unknown";
}
// Linux ssh_packet_layer.c ssh_ptl_rx_threadfn/ssh_ptl_rx_eval over ssh_parser.c
// sshp_parse_frame: bytes are appended to one buffer and the whole buffer is
// evaluated again until a frame needs more bytes. Bytes before a SYN are
// skipped (the caller NAKs them, as Linux does); an invalid frame drops only
// its SYN, so a frame that started inside it is still found. Consumers ACK
// only Valid frames. A valid header fixes the frame boundary; AA55 inside its
// payload is data, never an early delimiter.
struct Decoder {
    // SSH_MESSAGE_LENGTH(0): SYN, frame header, header CRC, payload CRC.
    static const size_t MinimumFrame = 10;
    static const size_t NoSyn = ~size_t(0);
    uint64_t crcErrors {0};
    uint64_t malformedFrames {0};
    uint8_t bytes[FrameCapacity];
    size_t used {0};
    size_t expected {0}; // length of the frame at bytes[0] once its header is valid
    enum Result { More, Invalid, Valid };
    struct Outcome {
        size_t skipped {0};  // bytes dropped before a SYN in this evaluation
        size_t length {0};   // Valid: the frame is bytes[0, length); consume(length) after use
        InvalidReason reason {InvalidReason::None};
        uint8_t header[8] {};       // Invalid: SYN and frame header only, never payload
        size_t used {0};            // Invalid: bytes buffered at the rejection
        size_t expected {0};        // Invalid: frame length from the header, 0 if unknown
        size_t embeddedSyn {NoSyn}; // Invalid: first AA55 after the rejected SYN
    };
    void reset() { used = expected = 0; }
    // Returns how many bytes fit. Evaluate until More before appending again:
    // More always leaves room, so every byte is eventually taken.
    size_t append(const uint8_t *p, size_t n) {
        size_t take = FrameCapacity - used < n ? FrameCapacity - used : n;
        for (size_t i = 0; i < take; ++i) bytes[used + i] = p[i];
        used += take;
        return take;
    }
    void consume(size_t n) {
        if (n > used) n = used;
        for (size_t i = n; i < used; ++i) bytes[i - n] = bytes[i];
        used -= n;
        expected = 0;
    }
    Result evaluate(Outcome &out) {
        out = Outcome();
        // sshp_find_syn: a trailing AA may start the next SYN.
        size_t start = 0;
        while (start + 1 < used && !(bytes[start] == 0xaa && bytes[start + 1] == 0x55)) ++start;
        if (start + 1 >= used) start = used && bytes[used - 1] == 0xaa ? used - 1 : used;
        if (start) { out.skipped = start; consume(start); }
        if (used < MinimumFrame) return More;
        size_t payload = read16(bytes + 3);
        if (read16(bytes + 6) != crc16(bytes + 2, 4)) return reject(out, InvalidReason::HeaderCRC, 0);
        size_t total = payload + MinimumFrame;
        if (total > FrameCapacity) return reject(out, InvalidReason::OverCapacity, total);
        uint8_t type = bytes[2];
        bool data = type == 0x80 || type == 0x00;
        bool control = type == 0x40 || type == 0x04;
        if ((!data && !control) || (control && payload) || (data && payload < 8))
            return reject(out, InvalidReason::TypeLength, total);
        expected = total;
        if (used < total) return More;
        if (read16(bytes + total - 2) != crc16(bytes + 8, payload))
            return reject(out, InvalidReason::PayloadCRC, total);
        out.length = total;
        return Valid;
    }
private:
    Result reject(Outcome &out, InvalidReason reason, size_t total) {
        if (reason == InvalidReason::HeaderCRC || reason == InvalidReason::PayloadCRC) ++crcErrors;
        else ++malformedFrames;
        out.reason = reason;
        for (size_t i = 0; i < 8; ++i) out.header[i] = bytes[i];
        out.used = used;
        out.expected = total;
        size_t limit = total && total < used ? total : used;
        for (size_t i = 2; i + 1 < limit; ++i)
            if (bytes[i] == 0xaa && bytes[i + 1] == 0x55) { out.embeddedSyn = i; break; }
        consume(2); // ssh_ptl_rx_eval: an invalid frame skips its SYN only
        return Invalid;
    }
};
// The last invalid decodes, oldest first when read (SAMInvalidFrameLog).
// Header bytes only: payloads carry keystrokes.
struct InvalidFrameLog {
    static const size_t Entries = 8;
    struct Entry {
        uint64_t timeNs {0};
        InvalidReason reason {InvalidReason::None};
        uint8_t header[8] {};
        uint32_t used {0};
        uint32_t expected {0};
        uint32_t embeddedSyn {0};
        bool hasEmbeddedSyn {false};
        uint8_t inFlight {0}; // host frames waiting for their ACK
    };
    Entry ring[Entries];
    uint64_t total {0};
    void record(const Decoder::Outcome &o, uint64_t now, unsigned inFlight) {
        Entry &e = ring[total % Entries];
        e.timeNs = now;
        e.reason = o.reason;
        for (size_t i = 0; i < 8; ++i) e.header[i] = o.header[i];
        e.used = static_cast<uint32_t>(o.used);
        e.expected = static_cast<uint32_t>(o.expected);
        e.hasEmbeddedSyn = o.embeddedSyn != Decoder::NoSyn;
        e.embeddedSyn = e.hasEmbeddedSyn ? static_cast<uint32_t>(o.embeddedSyn) : 0;
        e.inFlight = static_cast<uint8_t>(inFlight > 255 ? 255 : inFlight);
        ++total;
    }
    size_t size() const { return total < Entries ? static_cast<size_t>(total) : Entries; }
    // i = 0 is the oldest kept entry.
    const Entry &at(size_t i) const { return ring[(total - size() + i) % Entries]; }
};
template <typename Status>
static inline Status responseStatus(Status transport, Status success, Status lengthError,
                                    size_t capacity, size_t actual, bool exact) {
    return transport != success ? transport :
        (responseFits(capacity, actual, exact) ? success : lengthError);
}
struct RetryBudget {
    unsigned attempts {0};
    bool take() { if (attempts >= 3) return false; ++attempts; return true; }
    bool left() const { return attempts < 3; }
};
// A response, cancellation and a duplicate response may race while a waiter
// sleeps. The first terminal transition owns the result and response storage.
struct ReplyState {
    enum State { Pending, Received, Cancelled };
    State state {Pending};
    uint64_t generation {0};
    void begin(uint64_t epoch) { state = Pending; generation = epoch; }
    bool complete(uint64_t epoch) { return epoch == generation && complete(); }
    bool complete() { if (state != Pending) return false; state = Received; return true; }
    bool cancel() { if (state != Pending) return false; state = Cancelled; return true; }
    bool terminal() const { return state != Pending; }
};
// Linux ssh_packet_layer.c:ssh_ptl_rx_retransmit_check tracks the last 8
// sequenced frame IDs in a ring buffer initialized to 0xffff so interleaved
// retransmissions are suppressed without blocking unsequenced (SEQ=0) frames.
struct Sequence {
    static const size_t Window = 8;
    uint16_t seqs[Window] {0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff};
    size_t offset {0};
    bool duplicate(uint8_t sequence) {
        for (size_t i = 0; i < Window; ++i) {
            if (seqs[i] == sequence) return true;
        }
        seqs[offset] = sequence;
        offset = (offset + 1) % Window;
        return false;
    }
    void reset() {
        for (size_t i = 0; i < Window; ++i) seqs[i] = 0xffff;
        offset = 0;
    }
};
// Linux ssam_hid_get_descriptor: each request asks for a full slice; the EC's
// reply names the offset and length it returned, and the reply length is not
// fixed (2026-11-13 kit 37: the touchpad's 9-byte descriptor read failed every
// start on an exact-length check). Follow the returned offset, reject a length
// above the slice or an offset past the destination (Linux -EPROTO), and clamp
// to the destination. Two checks Linux lacks: never copy bytes the reply did
// not carry (Linux copies its stale buffer), and a slice that makes no
// progress fails instead of being asked again forever.
// Which check refused a slice; published with the reply on a descriptor failure.
enum class SliceCheck : uint8_t { Accepted, LengthAboveSlice, OffsetPastEnd, NotCarried, NoProgress };
static inline const char *sliceCheckName(SliceCheck check) {
    switch (check) {
    case SliceCheck::Accepted: return "accepted";
    case SliceCheck::LengthAboveSlice: return "length-above-slice";
    case SliceCheck::OffsetPastEnd: return "offset-past-end";
    case SliceCheck::NotCarried: return "not-carried";
    case SliceCheck::NoProgress: return "no-progress";
    }
    return "unknown";
}
struct DescriptorSlice { bool ok; uint32_t offset; uint32_t copy; SliceCheck check; };
static inline DescriptorSlice descriptorSlice(size_t asked, uint32_t offset, uint32_t length, size_t total,
                                              size_t sliceMax, size_t received) {
    if (length > sliceMax) return {false, 0, 0, SliceCheck::LengthAboveSlice};
    if (offset > total) return {false, 0, 0, SliceCheck::OffsetPastEnd};
    uint32_t copy = offset + static_cast<size_t>(length) > total ? static_cast<uint32_t>(total - offset) : length;
    if (copy > received) return {false, 0, 0, SliceCheck::NotCarried};
    if (offset + static_cast<size_t>(copy) <= asked) return {false, 0, 0, SliceCheck::NoProgress};
    return {true, offset, copy, SliceCheck::Accepted};
}
// #635: the reply a Flex attached through a host boot gives the touchpad's
// descriptor read: the request completed, the reply is the slice header alone
// with length 0, and the slice made no progress. A detach/attach clears it.
static inline bool emptySliceReply(bool transportOk, size_t received, size_t headerSize, uint32_t length,
                                   SliceCheck check) {
    return transportOk && received == headerSize && length == 0 && check == SliceCheck::NoProgress;
}
}
#endif
