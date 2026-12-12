#pragma once

namespace TypeCover {
// One whole-pad sensor cannot attribute pressure to several fingers.
struct ForceClick {
    bool pressed = false;
    bool armed = false;
    bool blocked = false;
    bool active = false;
    unsigned contactId = 0;
    bool update(bool button, unsigned contacts, unsigned id, bool available, int value, int min, int max, unsigned threshold, bool enabled) {
        if (!button) { pressed = armed = blocked = active = false; return false; }
        if (!pressed) { pressed = true; armed = blocked = active = false; contactId = id; }
        if (contacts != 1 || id != contactId || !available || max <= min || !enabled) {
            blocked = true; active = false; return false;
        }
        if (blocked) return false;
        const long long relative = static_cast<long long>(value) - min;
        const long long range = static_cast<long long>(max) - min;
        if (relative * 100 < range * threshold) armed = true;
        else if (armed) active = true;
        return active;
    }
};
}
