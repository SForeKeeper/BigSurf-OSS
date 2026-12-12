// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "TouchFrames.hpp"

namespace BigSurfTouch {

struct PointerUpdate {
    bool emit = false;
    bool down = false;
    int32_t x = 0, y = 0;
};

// Maps a complete accepted touch frame to one stable primary pointer contact.
// Input assembly and confidence/pen filtering remain the responsibility of Frames.
struct DirectTouch {
    bool active = false;
    bool blockedUntilAllUp = false;
    uint32_t primaryId = 0;
    int32_t lastX = 0, lastY = 0;

    PointerUpdate accept(const Frame &frame) {
        if (!valid(frame)) return release(true);

        if (!frame.count) {
            if (frame.hasSuppressedContact) return release(true);
            blockedUntilAllUp = false;
            return release(false);
        }

        if (blockedUntilAllUp) return {};

        if (active) {
            for (unsigned i = 0; i < frame.count; ++i) {
                const Contact &contact = frame.contacts[i];
                if (contact.id != primaryId) continue;
                const bool moved = contact.x != lastX || contact.y != lastY;
                lastX = contact.x;
                lastY = contact.y;
                if (moved) return {true, true, lastX, lastY};
                return {};
            }

            // The selected contact was lost while other contacts remain. Release
            // here and wait for a complete neutral frame before selecting again.
            blockedUntilAllUp = true;
            return release(false);
        }

        const Contact *primary = &frame.contacts[0];
        for (unsigned i = 1; i < frame.count; ++i)
            if (frame.contacts[i].id < primary->id) primary = &frame.contacts[i];
        active = true;
        primaryId = primary->id;
        lastX = primary->x;
        lastY = primary->y;
        return {true, true, lastX, lastY};
    }

    PointerUpdate release(bool waitForAllUp = true) {
        if (waitForAllUp) blockedUntilAllUp = true;
        if (!active) return {};
        active = false;
        return {true, false, lastX, lastY};
    }

private:
    static bool valid(const Frame &frame) {
        if (frame.count > maxContacts) return false;
        for (unsigned i = 0; i < frame.count; ++i) {
            const Contact &contact = frame.contacts[i];
            if (contact.x < 0 || contact.x > 32767 ||
                contact.y < 0 || contact.y > 32767) return false;
            for (unsigned j = 0; j < i; ++j)
                if (frame.contacts[j].id == contact.id) return false;
        }
        return true;
    }
};

} // namespace BigSurfTouch
