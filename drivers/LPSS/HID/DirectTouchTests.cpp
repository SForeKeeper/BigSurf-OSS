// SPDX-License-Identifier: BSD-3-Clause
#include "DirectTouch.hpp"
#include <cassert>
#include <cstdio>
using namespace BigSurfTouch;

static Contact contact(uint32_t id, int32_t x, int32_t y, bool confidence = true) {
    Contact result{};
    result.id = id;
    result.x = x;
    result.y = y;
    result.tip = true;
    result.confidence = confidence;
    return result;
}

static Frame frame(Contact a) {
    Frame result{};
    result.contacts[0] = a;
    result.count = 1;
    return result;
}

static Packet neutralPacket() {
    Packet packet{};
    packet.hasTouch = true;
    packet.hasCount = true;
    return packet;
}

// Model the production boundary: only complete Ready frames reach DirectTouch;
// Pending and Ignored input produces no pointer update.
static PointerUpdate acceptPacket(Frames &frames, DirectTouch &touch,
                                  const Packet &packet, Result &result) {
    Frame accepted{};
    result = frames.accept(packet, accepted);
    if (result != Result::Ready) return {};
    return touch.accept(accepted);
}

static void acceptedFramePipeline() {
    Frames frames;
    DirectTouch touch;
    Result result = Result::Ignored;
    Packet packet{};
    packet.hasTouch = true;
    packet.hasCount = true;
    packet.count = 2;
    packet.records = 1;
    packet.contacts[0] = contact(9, 100, 200);
    assert(!acceptPacket(frames, touch, packet, result).emit);
    assert(result == Result::Pending);

    packet = Packet{};
    packet.hasTouch = true;
    packet.records = 1;
    packet.contacts[0] = contact(4, 300, 400);
    PointerUpdate update = acceptPacket(frames, touch, packet, result);
    assert(result == Result::Ready);
    assert(update.emit && update.down && update.x == 300 && update.y == 400);
    assert(touch.primaryId == 4); // Lowest accepted ID wins, independent of order.

    // Start a separate primary after a complete neutral frame.
    update = acceptPacket(frames, touch, neutralPacket(), result);
    assert(result == Result::Ready && update.emit && !update.down);

    // Confidence loss filters the primary out while another confident contact
    // remains. It releases the held pointer and blocks that remaining contact;
    // confidence recovery cannot silently select it as a new primary.
    packet = Packet{};
    packet.hasTouch = true;
    packet.hasCount = true;
    packet.count = 1;
    packet.records = 1;
    packet.contacts[0] = contact(7, 500, 600);
    update = acceptPacket(frames, touch, packet, result);
    assert(result == Result::Ready && update.emit && update.down);
    assert(touch.primaryId == 7);

    packet = Packet{};
    packet.hasTouch = true;
    packet.hasCount = true;
    packet.count = 2;
    packet.records = 2;
    packet.contacts[0] = contact(7, 500, 600);
    packet.contacts[1] = contact(8, 700, 800);
    assert(!acceptPacket(frames, touch, packet, result).emit);
    assert(result == Result::Ready);

    packet.contacts[0].confidence = false;
    update = acceptPacket(frames, touch, packet, result);
    assert(result == Result::Ready && update.emit && !update.down);
    assert(update.x == 500 && update.y == 600);
    packet.contacts[0].confidence = true;
    assert(!acceptPacket(frames, touch, packet, result).emit);
    assert(result == Result::Ready);
    assert(!acceptPacket(frames, touch, neutralPacket(), result).emit);
    assert(result == Result::Ready); // Complete empty frame rearms.
    update = acceptPacket(frames, touch, packet, result);
    assert(result == Result::Ready && update.emit && update.down);
    assert(touch.primaryId == 7);

    // Pen entry forces an up before the pen path proceeds and blocks touch
    // selection until a complete neutral frame arrives after pen exit.
    update = touch.release(true);
    assert(update.emit && !update.down && update.x == 500 && update.y == 600);
    assert(frames.pen(true));
    packet.contacts[0] = contact(7, 500, 600);
    assert(!acceptPacket(frames, touch, packet, result).emit);
    assert(result == Result::Ignored);
    assert(!frames.pen(false));
    assert(!acceptPacket(frames, touch, packet, result).emit);
    assert(result == Result::Ready);
    assert(!acceptPacket(frames, touch, neutralPacket(), result).emit);
    assert(result == Result::Ready);
    update = acceptPacket(frames, touch, packet, result);
    assert(result == Result::Ready && update.emit && update.down);
}

static void suppressedContactRearm() {
    Frames frames;
    DirectTouch touch;
    Result result = Result::Ignored;
    Packet packet{};
    packet.hasTouch = true;
    packet.hasCount = true;
    packet.count = 1;
    packet.records = 1;
    packet.contacts[0] = contact(5, 1200, 1300);
    PointerUpdate update = acceptPacket(frames, touch, packet, result);
    assert(result == Result::Ready && update.emit && update.down);

    // A tipped but unconfident sole contact is not an all-up frame.
    packet.contacts[0].confidence = false;
    update = acceptPacket(frames, touch, packet, result);
    assert(result == Result::Ready && update.emit && !update.down);
    assert(update.x == 1200 && update.y == 1300);

    // Confidence recovery while the finger remains down cannot synthesize a
    // second down. Only a completed physical all-up frame rearms the policy.
    packet.contacts[0].confidence = true;
    assert(!acceptPacket(frames, touch, packet, result).emit);
    assert(result == Result::Ready);
    packet.contacts[0].tip = false;
    assert(!acceptPacket(frames, touch, packet, result).emit);
    assert(result == Result::Ready);
    packet.contacts[0] = contact(5, 1200, 1300);
    update = acceptPacket(frames, touch, packet, result);
    assert(result == Result::Ready && update.emit && update.down);

    // Suppressed-contact metadata survives all packets of a hybrid frame,
    // while incomplete frames remain unpublished.
    Frames hybrid;
    Frame assembled{};
    packet = Packet{};
    packet.hasTouch = true;
    packet.hasCount = true;
    packet.count = 2;
    packet.records = 1;
    packet.contacts[0] = contact(10, 200, 300, false);
    assert(hybrid.accept(packet, assembled) == Result::Pending);
    packet = Packet{};
    packet.hasTouch = true;
    packet.records = 1;
    packet.contacts[0] = contact(11, 400, 500);
    assert(hybrid.accept(packet, assembled) == Result::Ready);
    assert(assembled.count == 1 && assembled.contacts[0].id == 11);
    assert(assembled.hasSuppressedContact);
}

int main() {
    DirectTouch touch;
    PointerUpdate update = touch.accept(frame(contact(8, 100, 200)));
    assert(update.emit && update.down && update.x == 100 && update.y == 200);

    // Stationary repeats and additional contacts do not duplicate events or
    // change the latched pointer; reordered contacts still update its position.
    Frame multiple{};
    multiple.count = 2;
    multiple.contacts[0] = contact(3, 900, 901);
    multiple.contacts[1] = contact(8, 100, 200);
    assert(!touch.accept(multiple).emit);
    multiple.contacts[0] = contact(8, 110, 210);
    multiple.contacts[1] = contact(3, 900, 901);
    update = touch.accept(multiple);
    assert(update.emit && update.down && update.x == 110 && update.y == 210);

    // Primary loss releases at its last position and blocks remaining fingers.
    Frame extra = frame(contact(3, 900, 901));
    update = touch.accept(extra);
    assert(update.emit && !update.down && update.x == 110 && update.y == 210);
    assert(!touch.accept(extra).emit);
    assert(!touch.accept(Frame{}).emit); // Neutral frame rearms.
    update = touch.accept(extra);
    assert(update.emit && update.down && update.x == 900 && update.y == 901);

    // Ordinary zero-contact release, explicit force release, and idempotence.
    update = touch.accept(Frame{});
    assert(update.emit && !update.down && update.x == 900 && update.y == 901);
    assert(!touch.accept(Frame{}).emit); // Repeated up does not duplicate release.
    assert(!touch.release().emit);
    assert(!touch.accept(extra).emit);
    assert(!touch.release().emit);
    assert(!touch.accept(Frame{}).emit);
    update = touch.accept(extra);
    assert(update.emit && update.down);
    update = touch.release(false);
    assert(update.emit && !update.down && update.x == 900 && update.y == 901);
    update = touch.accept(extra);
    assert(update.emit && update.down); // Nonblocking forced release.

    // Invalid coordinates, count overflow, and duplicate IDs all fail closed,
    // releasing any held button and requiring a neutral frame before rearming.
    const Contact invalidCoordinates[] = {
        contact(3, -1, 0), contact(3, 32768, 0),
        contact(3, 0, -1), contact(3, 0, 32768)
    };
    for (const Contact &invalid : invalidCoordinates) {
        update = touch.accept(frame(invalid));
        assert(update.emit && !update.down && update.x == 900 && update.y == 901);
        assert(!touch.accept(extra).emit);
        assert(!touch.accept(Frame{}).emit);
        update = touch.accept(extra);
        assert(update.emit && update.down);
    }

    Frame bad = Frame{};
    bad.count = maxContacts + 1;
    update = touch.accept(bad);
    assert(update.emit && !update.down);
    assert(!touch.accept(extra).emit);
    assert(!touch.accept(Frame{}).emit);
    update = touch.accept(extra);
    assert(update.emit && update.down);

    Frame duplicate{};
    duplicate.count = 2;
    duplicate.contacts[0] = contact(3, 900, 901);
    duplicate.contacts[1] = contact(3, 901, 902);
    update = touch.accept(duplicate);
    assert(update.emit && !update.down);
    assert(!touch.accept(extra).emit);
    assert(!touch.accept(Frame{}).emit);
    update = touch.accept(frame(contact(1, 0, 32767)));
    assert(update.emit && update.down && update.x == 0 && update.y == 32767);
    update = touch.accept(Frame{});
    assert(update.emit && !update.down && update.x == 0 && update.y == 32767);

    acceptedFramePipeline();
    suppressedContactRearm();
    puts("Direct touch primary-contact policy and accepted-frame pipeline tests passed");
}
