#ifndef TYPECOVER_TYPING_QUIET_HPP
#define TYPECOVER_TYPING_QUIET_HPP
#include <stdint.h>
namespace TypeCover {
// #642: the touchpad ignores touches for QuietTimeAfterTyping after a
// non-modifier key press on the same cover (VoodooI2CHID's kKeyboardKeyPressTime
// rule; here the cover keyboard's report path supplies the time). Only a touch
// that starts inside the window is ignored: a touch already down keeps
// reporting, so no contact is left pressed by a dropped lift.
struct TypingQuiet {
    static const uint64_t kMaxMS = 2000;
    static bool validMS(uint64_t ms) { return ms <= kMaxMS; }
    static bool drop(uint64_t nowNS, uint64_t lastKeyNS, uint64_t windowNS, bool touchActive) {
        return windowNS && lastKeyNS && !touchActive && nowNS >= lastKeyNS && nowNS - lastKeyNS < windowNS;
    }
};
}
#endif
