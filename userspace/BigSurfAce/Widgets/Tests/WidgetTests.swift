// SPDX-License-Identifier: BSD-3-Clause
// Native host AddressSanitizer tests for BigSurfAceWidgets:
//   - SurfaceWidgetProvider calm 300 s fallback timeline policy (standby guard, never .atEnd)
//   - Interactive AppIntent execution (CyclePowerModeIntent, ToggleTouchscreenIntent,
//     ToggleFnLockIntent, ToggleChargeLimitIntent, ToggleHecateExtendIntent, MarkProblemIntent),
//     atomic widget-intent.json persistence, notify_post("org.bigsurf.ace.widget-intent") delivery,
//     and optimistic widget-snapshot.json updates
//   - Telemetry formatting, 95 °C thermal headroom dark-standby summary, and NaN/empty resilience
import AppIntents
import Foundation
import WidgetKit
import notify

private var passedChecks = 0

private func check(_ condition: @autoclosure () -> Bool, _ message: String, file: StaticString = #fileID, line: UInt = #line) {
    if !condition() {
        FileHandle.standardError.write(Data("FAIL \(file):\(line): \(message)\n".utf8))
        exit(1)
    }
    passedChecks += 1
}

private func waitNotification(_ token: Int32) -> Bool {
    let deadline = Date().addingTimeInterval(1.0)
    var pending: Int32 = 0
    repeat {
        _ = notify_check(token, &pending)
        if pending != 0 { return true }
        usleep(2000)
    } while Date() < deadline
    return false
}

private func testTimelineStandbyGuard(in dir: URL) {
    SurfaceWidgetStore.overrideContainerDirectory = dir
    defer { SurfaceWidgetStore.overrideContainerDirectory = nil }

    let now = Date(timeIntervalSince1970: 1_732_850_000)
    // Missing snapshot: calm 300 s fallback, hasLiveSnapshot == false, nil values stay nil.
    let emptyTimeline = SurfaceWidgetProvider.buildTimeline(at: now)
    check(emptyTimeline.entries.count == 1, "empty timeline produces single entry")
    check(emptyTimeline.entries[0].hasLiveSnapshot == false, "missing file marks hasLiveSnapshot false")
    check(emptyTimeline.entries[0].snapshot.boardWatts == nil, "missing boardWatts stays nil")
    check(SurfaceWidgetFormatting.watts(emptyTimeline.entries[0].snapshot.boardWatts) == "—", "nil watts renders dash, not 0")

    let expectedReload = now.addingTimeInterval(300)
    check(emptyTimeline.policy == .after(expectedReload), "timeline reload policy must be .after(now + 300s), never .atEnd")

    // Live snapshot present in App Group container.
    var live = WidgetSnapshot.galleryPreview
    live.capturedAt = now.timeIntervalSince1970
    let snapURL = dir.appendingPathComponent(WidgetSnapshot.fileName)
    check(live.write(to: snapURL), "write live WidgetSnapshot to container")

    let liveTimeline = SurfaceWidgetProvider.buildTimeline(at: now)
    check(liveTimeline.entries.count == 1, "live timeline produces single entry")
    check(liveTimeline.entries[0].hasLiveSnapshot == true, "live timeline marks hasLiveSnapshot true")
    check(liveTimeline.entries[0].snapshot == live, "live timeline decodes exact WidgetSnapshot")
    check(liveTimeline.policy == .after(expectedReload), "live timeline keeps calm 300s .after policy")
}

private func testInteractiveAppIntents(in dir: URL) async throws {
    SurfaceWidgetStore.overrideContainerDirectory = dir
    defer { SurfaceWidgetStore.overrideContainerDirectory = nil }

    var token: Int32 = NOTIFY_TOKEN_INVALID
    check(notify_register_check(WidgetIntentCommand.notificationName, &token) == UInt32(NOTIFY_STATUS_OK),
          "register notify_check for widget-intent")
    defer { notify_cancel(token) }
    var discard: Int32 = 0
    _ = notify_check(token, &discard)

    let snapURL = dir.appendingPathComponent(WidgetSnapshot.fileName)
    let intentURL = dir.appendingPathComponent(WidgetIntentCommand.fileName)

    let initial = WidgetSnapshot(
        capturedAt: 1_732_850_100,
        adapterMode: "performance",
        touchOn: true,
        fnLock: false,
        chargeLimit: 80,
        hecateRunning: true,
        hecateStreaming: false
    )
    check(initial.write(to: snapURL), "seed initial WidgetSnapshot")

    // 1. Cycle Power Mode: performance -> balanced -> saver -> performance
    _ = try await CyclePowerModeIntent().perform()
    check(waitNotification(token), "CyclePowerModeIntent posts Darwin notification")
    let cmd1 = WidgetIntentCommand.read(from: intentURL)
    check(cmd1?.command == .cyclePowerMode && cmd1?.targetValue == "balanced", "CyclePowerModeIntent writes balanced")
    check(WidgetSnapshot.read(from: snapURL)?.adapterMode == "balanced", "optimistic snapshot adapterMode == balanced")

    _ = try await CyclePowerModeIntent().perform()
    check(waitNotification(token), "second CyclePowerModeIntent posts Darwin notification")
    check(WidgetIntentCommand.read(from: intentURL)?.targetValue == "saver", "CyclePowerModeIntent cycles balanced -> saver")
    check(WidgetSnapshot.read(from: snapURL)?.adapterMode == "saver", "optimistic snapshot adapterMode == saver")

    _ = try await CyclePowerModeIntent().perform()
    check(waitNotification(token), "third CyclePowerModeIntent posts Darwin notification")
    check(WidgetIntentCommand.read(from: intentURL)?.targetValue == "performance", "CyclePowerModeIntent cycles saver -> performance")
    check(WidgetSnapshot.read(from: snapURL)?.adapterMode == "performance", "optimistic snapshot adapterMode == performance")

    // 2. Toggle Touchscreen: true -> false
    _ = try await ToggleTouchscreenIntent().perform()
    check(waitNotification(token), "ToggleTouchscreenIntent posts Darwin notification")
    let touchCmd = WidgetIntentCommand.read(from: intentURL)
    check(touchCmd?.command == .toggleTouch && touchCmd?.targetValue == "off", "ToggleTouchscreenIntent writes off")
    check(WidgetSnapshot.read(from: snapURL)?.touchOn == false, "optimistic snapshot touchOn == false")

    // 3. Toggle Fn-Lock: false -> true
    _ = try await ToggleFnLockIntent().perform()
    check(waitNotification(token), "ToggleFnLockIntent posts Darwin notification")
    let fnCmd = WidgetIntentCommand.read(from: intentURL)
    check(fnCmd?.command == .toggleFnLock && fnCmd?.targetValue == "on", "ToggleFnLockIntent writes on")
    check(WidgetSnapshot.read(from: snapURL)?.fnLock == true, "optimistic snapshot fnLock == true")

    // 4. Toggle 80% Charge Limit: 80 -> 100 -> 80
    _ = try await ToggleChargeLimitIntent().perform()
    check(waitNotification(token), "ToggleChargeLimitIntent posts Darwin notification")
    check(WidgetIntentCommand.read(from: intentURL)?.targetValue == "100", "ToggleChargeLimitIntent toggles 80 -> 100")
    check(WidgetSnapshot.read(from: snapURL)?.chargeLimit == 100, "optimistic snapshot chargeLimit == 100")

    _ = try await ToggleChargeLimitIntent().perform()
    check(waitNotification(token), "second ToggleChargeLimitIntent posts Darwin notification")
    check(WidgetIntentCommand.read(from: intentURL)?.targetValue == "80", "ToggleChargeLimitIntent toggles 100 -> 80")
    check(WidgetSnapshot.read(from: snapURL)?.chargeLimit == 80, "optimistic snapshot chargeLimit == 80")

    // 5. Toggle Hecate iPad Extend: false -> true
    _ = try await ToggleHecateExtendIntent().perform()
    check(waitNotification(token), "ToggleHecateExtendIntent posts Darwin notification")
    let hecateCmd = WidgetIntentCommand.read(from: intentURL)
    check(hecateCmd?.command == .toggleHecate && hecateCmd?.targetValue == "start", "ToggleHecateExtendIntent writes start")
    check(WidgetSnapshot.read(from: snapURL)?.hecateStreaming == true, "optimistic snapshot hecateStreaming == true")

    // 6. Mark Problem: writes mark-problem + confirmation timestamp without clobbering snapshot toggles
    _ = try await MarkProblemIntent().perform()
    check(waitNotification(token), "MarkProblemIntent posts Darwin notification")
    let markCmd = WidgetIntentCommand.read(from: intentURL)
    check(markCmd?.command == .markProblem && markCmd?.targetValue == "widget", "MarkProblemIntent writes mark-problem")
    let timelineAfterMark = SurfaceWidgetProvider.buildTimeline(at: Date())
    check(timelineAfterMark.entries[0].isRecentlyMarked == true, "MarkProblemIntent sets recent mark confirmation window")

    // Reject unknown future schemaVersion cleanly.
    var future = markCmd!
    future.schemaVersion = 99
    check(WidgetIntentCommand.decode(future.encoded()) == nil, "WidgetIntentCommand rejects unknown schemaVersion")
}

private func testFormattingAndNormalization() {
    let preview = WidgetSnapshot.galleryPreview
    check(SurfaceWidgetFormatting.standbyHeadline(preview) == "0.93 W · 53% PC10 · 65 s",
          "standby headline matches exact canonical format")

    var derivedHeadroom = WidgetSnapshot(capturedAt: 100, pkgTempC: 52.0)
    check(SurfaceWidgetFormatting.headroomC(derivedHeadroom) == 43.0, "derives 95°C headroom when thermalHeadroomC nil")
    derivedHeadroom.thermalHeadroomC = 41.5
    check(SurfaceWidgetFormatting.headroomC(derivedHeadroom) == 41.5, "uses explicit thermalHeadroomC when present")

    check(SurfaceWidgetFormatting.normalizedPoints([]).isEmpty, "empty series normalizes to empty")
    check(SurfaceWidgetFormatting.normalizedPoints([42.0]).isEmpty, "single point normalizes to empty")
    let flat = SurfaceWidgetFormatting.normalizedPoints([5.0, 5.0, 5.0])
    check(flat.count == 3 && flat.allSatisfy { $0.isFinite && $0 >= 0 && $0 <= 1 }, "constant series normalizes without NaN")
    let withNaN = SurfaceWidgetFormatting.normalizedPoints([0.0, .nan, 50.0, .infinity, 100.0], fixedRange: 0...100)
    check(withNaN == [0.0, 0.5, 1.0], "non-finite samples filtered cleanly")
}

@main
struct WidgetTestRunner {
    static func main() async {
        let tempDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("ace-widgets-tests-\(UUID().uuidString)", isDirectory: true)
        do {
            try FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
            defer { try? FileManager.default.removeItem(at: tempDir) }

            testTimelineStandbyGuard(in: tempDir.appendingPathComponent("timeline", isDirectory: true))
            try await testInteractiveAppIntents(in: tempDir.appendingPathComponent("intents", isDirectory: true))
            testFormattingAndNormalization()
        } catch {
            FileHandle.standardError.write(Data("FAIL unexpected error: \(error)\n".utf8))
            exit(1)
        }
        print("PASS ace-widget-tests (\(passedChecks) checks)")
    }
}
