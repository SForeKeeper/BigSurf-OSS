// SPDX-License-Identifier: BSD-3-Clause
// #641 pen settings that bigsurf-pen-session applies to each decoded sample
// before BigSurfPen::Events turns it into Quartz tablet events: pressure
// curve (a preset or, #957, the owner's own control points), barrel-button
// action, eraser-end action, tilt and hover cursor.
// User-space only (the kernel pen pointer never includes it).
//
// The values arrive as preferences of org.bigsurf.pen-session, written by
// aced (userspace/BigSurfAce AgentPreferences); the strings here are the Ace
// catalog's choice ids (Shared/Settings.swift pen.*).
#pragma once
#include "PenEvents.hpp"
#include <cmath>
#include <cstring>
#include <initializer_list>
namespace BigSurfPen {
enum class Curve : uint8_t { Soft, Linear, Firm, Custom };
enum class Barrel : uint8_t { RightClick, MiddleClick, Eraser, None };
enum class EraserEnd : uint8_t { Erase, Undo, None };
// The pressure curve's two inner control points x1, y1, x2, y2 of the cubic
// Bezier from (0,0) to (1,1), each in 0..1 (xf86-input-wacom PressCurve).
struct CurvePoints {
    double x1 = 0, y1 = 0, x2 = 1, y2 = 1;
    bool operator==(const CurvePoints &o) const { return x1 == o.x1 && y1 == o.y1 && x2 == o.x2 && y2 == o.y2; }
    // Inside the unit square both x(t) and y(t) are non-decreasing (their
    // derivatives are linear in the points and >= 0 at the square's corners),
    // so the curve is a monotonic function of the input force.
    bool valid() const {
        for (double v : {x1, y1, x2, y2}) if (!std::isfinite(v) || v < 0 || v > 1) return false;
        return true;
    }
};
// The presets GNOME's tablet panel offers either side of linear.
inline CurvePoints preset(Curve c) {
    if (c == Curve::Soft) return {0, .5, .5, 1};
    if (c == Curve::Firm) return {.5, 0, 1, .5};
    return {};
}
struct Settings {
    Curve curve = Curve::Linear;
    CurvePoints points;            // used when curve is Custom
    Barrel barrel = Barrel::RightClick;
    EraserEnd eraser = EraserEnd::Erase;
    bool tilt = true, hover = true;
    bool operator==(const Settings &o) const {
        return curve == o.curve && (curve != Curve::Custom || points == o.points) && barrel == o.barrel &&
               eraser == o.eraser && tilt == o.tilt && hover == o.hover;
    }
};
// Preference keys (aced Daemon/DriverBus.swift AgentPreferences.pen*Key).
// pointsKey (#957) is an array of the four numbers x1, y1, x2, y2.
constexpr const char *curveKey = "PenPressureCurve", *pointsKey = "PenPressureCurvePoints", *barrelKey = "PenBarrelButton",
                     *eraserKey = "PenEraser", *tiltKey = "PenTilt", *hoverKey = "PenHoverCursor";
// Posted by aced after it writes the domain; the helper reloads on it.
constexpr const char *settingsNotification = "org.bigsurf.pen-session.settings";

inline const char *name(Curve c) {
    return c == Curve::Soft ? "soft" : c == Curve::Firm ? "firm" : c == Curve::Custom ? "custom" : "linear";
}
inline const char *name(Barrel b) {
    switch (b) {
    case Barrel::MiddleClick: return "middle-click";
    case Barrel::Eraser: return "eraser";
    case Barrel::None: return "none";
    default: return "right-click";
    }
}
inline const char *name(EraserEnd e) { return e == EraserEnd::Undo ? "undo" : e == EraserEnd::None ? "none" : "erase"; }
// Unknown strings leave `out` unchanged (the default) and return false.
inline bool parse(const char *s, Curve &out) {
    for (Curve c : {Curve::Soft, Curve::Linear, Curve::Firm, Curve::Custom}) if (!std::strcmp(s, name(c))) { out = c; return true; }
    return false;
}
inline bool parse(const char *s, Barrel &out) {
    for (Barrel b : {Barrel::RightClick, Barrel::MiddleClick, Barrel::Eraser, Barrel::None})
        if (!std::strcmp(s, name(b))) { out = b; return true; }
    return false;
}
inline bool parse(const char *s, EraserEnd &out) {
    for (EraserEnd e : {EraserEnd::Erase, EraserEnd::Undo, EraserEnd::None})
        if (!std::strcmp(s, name(e))) { out = e; return true; }
    return false;
}

struct Mapper {
    Settings settings;
    // The curve in effect: the preset's points, the custom points, or linear
    // when the custom points are invalid.
    CurvePoints points;
    bool identity = true;
    // Output pressure at inputs 0, 256, ..., 65536 (0..65535 wire scale).
    int32_t table[257]{};
    bool eraserContact = false;
    uint32_t undoKeys = 0;
    Mapper() { configure(Settings{}); }

    // The curve is the cubic Bezier from (0,0) to (1,1) that xf86-input-wacom's
    // PressCurve takes (control points x1,y1,x2,y2), with the presets GNOME's
    // tablet panel offers either side of linear: soft (0,.5)(.5,1) and firm
    // (.5,0)(1,.5). Half the force then gives 0.84 (soft) or 0.16 (firm).
    // Custom (#957) takes the owner's points; invalid points fall back to linear.
    void configure(const Settings &s) {
        settings = s;
        points = s.curve == Curve::Custom ? (s.points.valid() ? s.points : CurvePoints{}) : preset(s.curve);
        // Control points on the diagonal make x(t) == y(t): the identity.
        identity = points.x1 == points.y1 && points.x2 == points.y2;
        const double x1 = points.x1, y1 = points.y1, x2 = points.x2, y2 = points.y2;
        // x(t) is non-decreasing for points in the unit square: walk t and fill
        // each table slot with y at the first t whose x reaches it.
        unsigned slot = 0;
        const unsigned steps = 1 << 14;
        for (unsigned i = 0; i <= steps && slot <= 256; i++) {
            double t = double(i) / steps, u = 1 - t;
            double x = 3 * u * u * t * x1 + 3 * u * t * t * x2 + t * t * t;
            double y = 3 * u * u * t * y1 + 3 * u * t * t * y2 + t * t * t;
            while (slot <= 256 && x * 256 >= slot) table[slot++] = int32_t(y * 65535 + .5);
        }
        while (slot <= 256) table[slot++] = 65535;
        table[0] = 0; table[256] = 65535;
        for (unsigned i = 1; i <= 256; i++) if (table[i] < table[i - 1]) table[i] = table[i - 1];
    }
    int32_t pressure(int32_t v) const {
        if (identity) return v < 0 ? 0 : v > 65535 ? 65535 : v;
        if (v <= 0) return 0;
        if (v >= 65535) return 65535;
        int32_t i = v >> 8, f = v & 255;
        return table[i] + ((table[i + 1] - table[i]) * f + 128) / 256;
    }
    // Rewrites one decoded sample. Returns true when it starts an eraser-end
    // contact that the Undo action turns into Command-Z.
    bool apply(BigSurfTouch::Pen &p) {
        // HID Invert is the eraser end in range; Eraser (or the tip switch
        // while inverted) is its contact.
        const bool eraserEnd = p.range && (p.invert || p.eraser);
        const bool contact = eraserEnd && (p.tip || p.eraser);
        bool undo = false;
        if (eraserEnd && settings.eraser != EraserEnd::Erase) {
            // The eraser end still hovers as the eraser tool; its contact
            // clicks nothing.
            undo = settings.eraser == EraserEnd::Undo && contact && !eraserContact;
            p.tip = p.eraser = false; p.pressure = 0;
        }
        eraserContact = contact;
        if (p.barrel) {
            // Windows' "use the pen button to erase": while the button is
            // held the pen is the eraser and the tip erases.
            if (settings.barrel == Barrel::Eraser) { p.barrel = false; if (p.range) p.invert = true; }
            else if (settings.barrel == Barrel::None) p.barrel = false;
        }
        if (p.hasPressure) p.pressure = pressure(p.pressure);
        if (!settings.tilt) { p.tiltX = p.tiltY = 0; p.hasTiltX = p.hasTiltY = false; }
        if (undo) ++undoKeys;
        return undo;
    }
};
}
