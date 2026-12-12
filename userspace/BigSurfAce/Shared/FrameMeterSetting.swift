// SPDX-License-Identifier: BSD-3-Clause
// Ace S10: the on-screen frame meter, the touch agent's FrameMeter (Bool; absent = off).
// aced writes it to the agent's preferences (org.bigsurf.touch-keyboard, AgentPreferences)
// and posts its settings notification; the agent (userspace/BigSurfTouch/FrameMeter.swift)
// shows or removes the meter. Off, the meter has no window, no timer and names no app,
// so it costs nothing; on, it reads the display driver's flip readout and the front app's
// Metal numbers twice a second.
import Foundation

public enum FrameMeterSetting {
    public static let settingID = "display.frame-meter"
    public static let key = "FrameMeter"
    public static let descriptor = SettingDescriptor(
        id: settingID, area: .field, title: "Frame meter",
        detail: "A small readout in the top-right corner, over every app and space: the built-in panel's frames per "
            + "second, the median and worst time between frames in the last second, how many frames took 1, 2, 3 or 4+ "
            + "refresh periods, the refresh rate, and the front app's own Metal frames (frames and commits per second, "
            + "encode and GPU time per frame, late frames and why). It measures Stage Manager, Mission Control and window "
            + "dragging too, which Apple's Metal HUD cannot. Clicks pass through it. Updated twice a second, only when "
            + "a number changes.",
        kind: .toggle, issue: 939, quick: false,
        unavailableReason: "This aced has no handler for the touch agent's FrameMeter.")
}
