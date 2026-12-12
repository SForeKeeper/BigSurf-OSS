#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SamFraming.hpp"
#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SamResources.hpp"
#include <assert.h>
#include <string.h>
#include <vector>
#include <string>
#include <stdio.h>
using namespace BigSurfSAM;
// Independent bit-by-bit reflected CRC implementation, seed reflected FFFF,
// poly reflected 8408, with bit reversal at the wire boundary.
static uint8_t reverse8(uint8_t v) {
    uint8_t r = 0;
    for (int i = 0; i < 8; ++i) { r = (r << 1) | (v & 1); v >>= 1; }
    return r;
}
static uint16_t oracle(const uint8_t *p, size_t n) {
    uint16_t r = 0xffff;
    while (n--) {
        uint8_t byte = reverse8(*p++);
        for (unsigned i = 0; i < 8; ++i) {
            bool carry = (r ^ byte) & 1;
            r >>= 1;
            if (carry) r ^= 0x8408;
            byte >>= 1;
        }
    }
    return static_cast<uint16_t>((reverse8(r & 0xff) << 8) | reverse8(r >> 8));
}
static void put16(std::vector<uint8_t> &v, size_t at, uint16_t n) {
    v[at] = n & 0xff; v[at + 1] = n >> 8;
}
static std::vector<uint8_t> frame(uint8_t type, size_t payload, uint8_t seq = 1) {
    std::vector<uint8_t> bytes(10 + payload, 0);
    bytes[0] = 0xaa; bytes[1] = 0x55; bytes[2] = type; bytes[5] = seq;
    put16(bytes, 3, payload);
    put16(bytes, 6, oracle(bytes.data() + 2, 4));
    if (payload) bytes[8] = 0x80;
    put16(bytes, bytes.size() - 2, oracle(bytes.data() + 8, payload));
    return bytes;
}
struct Delivery {
    std::vector<std::vector<uint8_t>> frames;
    unsigned naks {0};
};
// The driver's _process loop over the production decoder, fed in UART-sized
// chunks: append, then evaluate until More; Valid frames are consumed.
static unsigned feed(Decoder &d, const uint8_t *p, size_t n, Delivery *out = nullptr, size_t chunk = 64) {
    unsigned frames = 0;
    for (size_t at = 0; at < n;) {
        size_t end = at + chunk < n ? at + chunk : n;
        while (at < end) {
            at += d.append(p + at, end - at);
            for (;;) {
                Decoder::Outcome o;
                Decoder::Result result = d.evaluate(o);
                assert(d.used <= FrameCapacity);
                if (o.skipped && out) ++out->naks;
                if (result == Decoder::More) break;
                if (result == Decoder::Invalid) { assert(o.reason != InvalidReason::None); continue; }
                ++frames;
                if (out) out->frames.push_back(std::vector<uint8_t>(d.bytes, d.bytes + o.length));
                d.consume(o.length);
            }
        }
    }
    return frames;
}
typedef std::vector<uint8_t> Bytes;
static Bytes framed(uint8_t type, size_t payload, uint8_t seq, uint8_t fill) {
    Bytes v = frame(type, payload, seq);
    for (size_t i = 1; i < payload; ++i) v[8 + i] = static_cast<uint8_t>(fill + i * 7);
    put16(v, v.size() - 2, oracle(v.data() + 8, payload));
    return v;
}
static void append(Bytes &s, const Bytes &f) { s.insert(s.end(), f.begin(), f.end()); }
// 30 x (ACK, 19-byte response, 26-byte event), as the EC sends while typing.
static Bytes traffic(std::vector<Bytes> &expected) {
    Bytes s;
    for (unsigned k = 0; k < 30; ++k) {
        Bytes f[3] = {frame(0x40, 0, static_cast<uint8_t>(k)), framed(0x80, 9, static_cast<uint8_t>(100 + k), static_cast<uint8_t>(k)),
                      framed(0x80, 16, static_cast<uint8_t>(200 + (k & 31)), static_cast<uint8_t>(k))};
        for (const Bytes &one : f) { append(s, one); expected.push_back(one); }
    }
    return s;
}
// Frames lost or damaged on the link must not take the frames after them.
static void resynchronizes() {
    std::vector<Bytes> expected;
    const Bytes tail = traffic(expected);
    const Bytes big = framed(0x80, 136, 1, 3);
    unsigned delivered = 0, cases = 0;
    // A: a 146-byte frame cut after N bytes (EC abort), then traffic.
    for (size_t cut = 1; cut < big.size(); ++cut) {
        Bytes s(big.begin(), big.begin() + static_cast<long>(cut));
        append(s, tail);
        Decoder d; Delivery got;
        delivered += feed(d, s.data(), s.size(), &got);
        ++cases;
        assert(got.frames == expected);
        // The rest of the cut frame is skipped with a NAK; a bare SYN directly
        // followed by the next SYN leaves nothing to skip (Linux sends none).
        assert(d.used == 0 && (got.naks >= 1 || cut == 2));
    }
    assert(delivered == 90 * cases);
    // B: one byte missing mid-frame in a 27-byte event; B2: 12 bytes missing
    // from the 146-byte frame.
    for (unsigned variant = 0; variant < 2; ++variant) {
        Bytes f = variant ? big : framed(0x80, 17, 1, 3);
        if (variant) f.erase(f.begin() + 40, f.begin() + 52); else f.erase(f.begin() + 12);
        append(f, tail);
        Decoder d; Delivery got;
        assert(feed(d, f.data(), f.size(), &got) == 90 && got.frames == expected);
        assert(d.crcErrors == 1 && d.used == 0);
    }
    // C: a valid 275-byte frame (265-byte payload: a 256-byte feature report).
    {
        Bytes s = framed(0x80, 265, 1, 3);
        assert(s.size() == 275);
        append(s, tail);
        Decoder d; Delivery got;
        assert(feed(d, s.data(), s.size(), &got) == 91);
        assert(got.frames.front().size() == 275 && got.naks == 0);
        assert(d.crcErrors == 0 && d.malformedFrames == 0);
    }
    // D: clean traffic counts nothing.
    {
        Bytes s = tail;
        Decoder d; Delivery got;
        assert(feed(d, s.data(), s.size(), &got, 7) == 90 && got.naks == 0);
        assert(d.crcErrors == 0 && d.malformedFrames == 0);
    }
    // A complete frame already buffered behind a rejected one is delivered
    // without further input: a header claiming 30 payload bytes, then a whole
    // 40-byte event inside that span, in one append.
    {
        Bytes s(big.begin(), big.begin() + 10);
        put16(s, 3, 30); put16(s, 6, oracle(s.data() + 2, 4));
        Bytes event = framed(0x80, 30, 9, 1);
        append(s, event);
        Decoder d; Delivery got;
        assert(feed(d, s.data(), s.size(), &got, s.size()) == 1 && got.frames.front() == event);
        assert(d.used == 0 && d.crcErrors == 1);
    }
    // Rejection details: the 8 header bytes, the span, and the embedded SYN.
    {
        Bytes s(big.begin(), big.begin() + 20);
        Bytes ack = frame(0x40, 0, 5);
        append(s, ack);
        Decoder d;
        assert(d.append(s.data(), s.size()) == s.size());
        Decoder::Outcome o;
        assert(d.evaluate(o) == Decoder::More && d.expected == big.size());
        Bytes rest(big.size(), 0x11);
        size_t taken = d.append(rest.data(), rest.size());
        assert(d.evaluate(o) == Decoder::Invalid && o.reason == InvalidReason::PayloadCRC);
        assert(memcmp(o.header, big.data(), 8) == 0 && o.used == 20 + ack.size() + taken);
        assert(o.expected == big.size() && o.embeddedSyn == 20);
        assert(d.evaluate(o) == Decoder::Valid && o.skipped == 18 && o.length == ack.size());
    }
    // SAMInvalidFrameLog: the last 8 rejections, oldest first, header bytes only.
    {
        InvalidFrameLog log;
        assert(log.size() == 0);
        Bytes bad = framed(0x80, 20, 7, 9);
        bad[bad.size() - 1] ^= 0xff;                // payload CRC
        for (unsigned i = 0; i < 10; ++i) {
            Decoder d; Decoder::Outcome o;
            if (i % 2) { bad[6] ^= 0xff; }          // alternate a header CRC failure
            d.append(bad.data(), bad.size());
            assert(d.evaluate(o) == Decoder::Invalid);
            log.record(o, 1000 + i, i % 3);
            if (i % 2) bad[6] ^= 0xff;
        }
        assert(log.total == 10 && log.size() == 8);
        assert(log.at(0).timeNs == 1002 && log.at(7).timeNs == 1009);
        assert(log.at(7).reason == InvalidReason::HeaderCRC && log.at(6).reason == InvalidReason::PayloadCRC);
        assert(log.at(6).expected == bad.size() && log.at(7).expected == 0 && log.at(6).used == bad.size());
        assert(memcmp(log.at(6).header, bad.data(), 8) == 0 && !log.at(6).hasEmbeddedSyn);
        assert(log.at(7).inFlight == 0 && log.at(6).inFlight == 2);
        assert(std::string(invalidReasonName(InvalidReason::OverCapacity)) == "over-capacity");
    }
}
int main() {
    const uint8_t check[] = "123456789";
    assert(crc16(check, 9) == 0x29b1);
    assert(oracle(check, 9) == 0x29b1);
    std::vector<uint8_t> data = frame(0x80, 30);
    // Delimiter-shaped bytes inside a valid payload must survive intact.
    data[21] = 0xaa; data[22] = 0x55;
    put16(data, data.size() - 2, oracle(data.data() + 8, data.size() - 10));
    for (size_t split = 0; split <= data.size(); ++split) {
        Decoder d;
        unsigned count = feed(d, data.data(), split);
        count += feed(d, data.data() + split, data.size() - split);
        assert(count == 1);
    }
    for (size_t n = 0; n < data.size(); ++n) {
        Decoder d;
        assert(feed(d, data.data(), n) == 0);
    }
    for (size_t corrupt = 2; corrupt < data.size(); ++corrupt) {
        std::vector<uint8_t> bad = data;
        bad[corrupt] ^= 1;
        Decoder d;
        assert(feed(d, bad.data(), bad.size()) == 0); // no ACK/delivery permitted
        // Whatever the damage claimed, every authentic frame after it is found.
        unsigned recovered = 0;
        for (unsigned i = 0; i < 3; ++i) recovered += feed(d, data.data(), data.size());
        assert(recovered == 3);
    }
    for (uint8_t type : {0x40, 0x04}) {
        Decoder d;
        std::vector<uint8_t> control = frame(type, 0);
        assert(feed(d, control.data(), control.size()) == 1);
        control = frame(type, 1);
        assert(feed(d, control.data(), control.size()) == 0);
    }
    for (size_t n : {size_t(0),size_t(7),FrameCapacity - 9,size_t(65535)}) {
        Decoder d;
        auto bad = frame(0x80, n);
        assert(feed(d, bad.data(), bad.size()) == 0);
    }
    Decoder d;
    auto maximum = frame(0, FrameCapacity - 10);
    assert(feed(d, maximum.data(), maximum.size()) == 1);
    assert(d.crcErrors == 0 && d.malformedFrames == 0);
    resynchronizes();
    RetryBudget retry;
    assert(retry.take()); assert(retry.take()); assert(retry.take());
    for (unsigned nak = 0; nak < 100; ++nak) assert(!retry.take());
    ReplyState cancelled;
    assert(cancelled.cancel()); assert(cancelled.terminal());
    assert(!cancelled.complete()); assert(!cancelled.cancel());
    ReplyState received;
    assert(received.complete()); assert(received.terminal());
    assert(!received.complete()); assert(!received.cancel());
    assert(received.state == ReplyState::Received);
    Sequence seq;
    assert(!seq.duplicate(255)); assert(seq.duplicate(255));
    assert(!seq.duplicate(0)); assert(seq.duplicate(0));
    // Interleaved retransmission within 8-entry ring buffer window is still blocked
    // (ssh_packet_layer.c:ssh_ptl_rx_retransmit_check).
    assert(seq.duplicate(255));
    for (uint8_t s = 1; s <= 6; ++s) assert(!seq.duplicate(s));
    assert(seq.duplicate(255)); // Still in 8-entry window (255, 0, 1, 2, 3, 4, 5, 6).
    assert(!seq.duplicate(7));  // Evicts 255 from the 8-entry ring buffer.
    assert(!seq.duplicate(255));
    seq.reset(); assert(!seq.duplicate(0));
    // Descriptor slices (asked, offset, length, total, sliceMax, received).
    DescriptorSlice ds = descriptorSlice(0, 0, 118, 119, 118, 118);
    assert(ds.ok && ds.offset == 0 && ds.copy == 118);
    ds = descriptorSlice(118, 118, 1, 119, 118, 1); assert(ds.ok && ds.copy == 1);
    // Kit 37 touchpad: a 9-byte read answered with a longer slice is clamped.
    ds = descriptorSlice(0, 0, 118, 9, 118, 118); assert(ds.ok && ds.copy == 9);
    ds = descriptorSlice(0, 0, 9, 9, 118, 9); assert(ds.ok && ds.copy == 9);
    assert(descriptorSlice(0, 0, 119, 200, 118, 119).check == SliceCheck::LengthAboveSlice);
    assert(descriptorSlice(0, 10, 1, 9, 118, 1).check == SliceCheck::OffsetPastEnd);
    assert(descriptorSlice(0, 0, 9, 9, 118, 4).check == SliceCheck::NotCarried);
    // A header-only reply that names data it does not carry, and an empty slice.
    assert(descriptorSlice(0, 0, 9, 9, 118, 0).check == SliceCheck::NotCarried);
    assert(descriptorSlice(0, 0, 0, 9, 118, 0).check == SliceCheck::NoProgress);
    assert(descriptorSlice(5, 0, 5, 9, 118, 5).check == SliceCheck::NoProgress);
    // Synthetic UARTSerialBusV2 resource with a 4 Mbaud port, RTS/CTS and 8-bit data.
    constexpr unsigned baud = 4000000;
    uint8_t resource[] = {0x8e,34,0,2,0,3,2,0x35,0,1,10,0,
        uint8_t(baud),uint8_t(baud >> 8),uint8_t(baud >> 16),uint8_t(baud >> 24),
        16,0,16,0,0,0,
        '\\','_','S','B','.','P','C','0','0','.','U','A','0','0',0,0x79,0};
    UARTResource uart;
    assert(!uartResource(nullptr, sizeof(resource), uart));
    assert(!uartResource(nullptr, 0, uart));
    assert(uartResource(resource, sizeof(resource), uart));
    assert(uart.baudrate == 4000000 && uart.flowControl && uart.dataBits == 3);
    for (size_t n = 0; n < sizeof(resource); ++n)
        assert(!uartResource(resource, n, uart));
    resource[33] = 'X';
    assert(!uartResource(resource, sizeof(resource), uart));
    puts("SAM framing/resource tests passed");
}
