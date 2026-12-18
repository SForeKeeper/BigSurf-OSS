#!/usr/bin/env python3
"""surface-gui's input target guard: key and type post only to a named frontmost application or with --any.

The helper's decision (splitTarget, inputRefusal, appMatches in tools/surface-gui/SurfaceGUI.swift, everything
above its // MARK: entry line) is compiled next to a small main.swift; the host side's request() is imported."""
import importlib.util
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('surface_gui', ROOT / 'tools/surface-gui.py')
G = importlib.util.module_from_spec(spec)
spec.loader.exec_module(G)

# Each line: case name, then 1 for pass.
SWIFT_MAIN = r'''
import Foundation
import CoreMedia
import CoreVideo
import IOSurface
let photos = AppInfo(pid: 2020, bundleID: "com.apple.Photos", name: "Photos")
let qt = AppInfo(pid: 2470, bundleID: "com.apple.QuickTimePlayerX", name: "QuickTime Player")
func line(_ name: String, _ pass: Bool) { print("\(name) \(pass ? 1 : 0)") }
// The photos-695 fault: Cmd-Q for QuickTime Player while Photos is frontmost.
let wrong = inputRefusal(command: "key", target: .app("com.apple.QuickTimePlayerX"), frontmost: photos)
line("wrong_frontmost_refused", wrong?.hasPrefix("frontmost is Photos") == true)
// #866: the Stage Manager phase runs only with the setting on and no instance of the second application running
line("stage_manager_unset_skips", stageManagerSkip(enabled: nil, secondRunning: false)?.contains("unset") == true)
line("stage_manager_off_skips", stageManagerSkip(enabled: false, secondRunning: false)?.contains("GloballyEnabled 0") == true)
line("stage_manager_second_running_skips", stageManagerSkip(enabled: true, secondRunning: true)?.contains("already running") == true)
line("stage_manager_on_runs", stageManagerSkip(enabled: true, secondRunning: false) == nil)
line("bundle_id_match_posts", inputRefusal(command: "key", target: .app("com.apple.QuickTimePlayerX"), frontmost: qt) == nil)
line("name_match_posts", inputRefusal(command: "type", target: .app("quicktime player"), frontmost: qt) == nil)
line("pid_match_posts", inputRefusal(command: "key", target: .app("2470"), frontmost: qt) == nil)
line("pid_mismatch_refused", inputRefusal(command: "key", target: .app("2471"), frontmost: qt) != nil)
line("no_frontmost_refused", inputRefusal(command: "key", target: .app("Photos"), frontmost: nil)?.hasPrefix("frontmost is") == true)
line("click_wrong_frontmost_refused", inputRefusal(command: "click", target: .app("Photos"), frontmost: qt) != nil)
line("key_without_target_refused", inputRefusal(command: "key", target: nil, frontmost: qt)?.contains("--app") == true)
line("type_without_target_refused", inputRefusal(command: "type", target: nil, frontmost: qt)?.contains("--any") == true)
line("click_without_target_posts", inputRefusal(command: "click", target: nil, frontmost: photos) == nil)
line("any_posts", inputRefusal(command: "key", target: .any, frontmost: photos) == nil)
let front = try! splitTarget(["--app", "Photos", "key", "12", "cmd"])
line("split_front", front.target == .app("Photos") && front.rest == ["key", "12", "cmd"])
let back = try! splitTarget(["key", "12", "cmd", "--any"])
line("split_back", back.target == .any && back.rest == ["key", "12", "cmd"])
line("split_none", (try! splitTarget(["key", "12"])).target == nil)
line("split_two_targets_refused", (try? splitTarget(["--any", "--app", "Photos", "key", "12"])) == nil)
line("split_app_without_value_refused", (try? splitTarget(["key", "12", "--app"])) == nil)
// The workload's drag start (R2): front-to-back on-screen lists with the run's window (id 96) at the
// workload frame and TextEdit's launch Open panel or an earlier workload window over it.
import CoreGraphics
func win(_ id: Int, _ x: CGFloat, _ y: CGFloat, _ w: CGFloat, _ h: CGFloat, layer: Int = 0, alpha: Double = 1) -> [String: Any] {
    [kCGWindowNumber as String: id, kCGWindowLayer as String: layer, kCGWindowAlpha as String: alpha,
     kCGWindowBounds as String: CGRect(x: x, y: y, width: w, height: h).dictionaryRepresentation]
}
let run = win(96, 160, 200, 656, 422), runFrame = CGRect(x: 160, y: 200, width: 656, height: 422)
let cursor = win(4, 480, 205, 28, 40, layer: 2147483630), overlay = win(5, 0, 0, 1440, 960, alpha: 0)
line("drag_start_uncovered_mid", dragStart([cursor, overlay, run], id: 96, frame: runFrame) == CGPoint(x: 488, y: 212))
let panel = win(90, 278, 151, 884, 448)
let p = dragStart([panel, run], id: 96, frame: runFrame)
line("drag_start_beside_open_panel", p != nil && p!.x >= 250 && p!.x < 278 && p!.y == 212)
line("drag_start_behind_panel_found_when_run_front", dragStart([run, panel], id: 96, frame: runFrame) == CGPoint(x: 488, y: 212))
let earlier = win(75, 160, 200, 656, 422)
line("drag_start_none_under_same_frame_window", dragStart([earlier, run], id: 96, frame: runFrame) == nil)
let dockOverlay = win(7, 0, 0, 1440, 960, layer: 20), ncOverlay = win(18, 0, 0, 1440, 960, layer: 21)
line("drag_start_through_dock_and_nc_overlays", dragStart([ncOverlay, dockOverlay, run], id: 96, frame: runFrame) == CGPoint(x: 488, y: 212))
line("window_at_names_the_cover", windowAt([cursor, earlier, run], CGPoint(x: 488, y: 212))?[kCGWindowNumber as String] as? Int == 75)
// #118: the scene counts visible layer-0 windows per owner; a transparent overlay is not drawn, other layers count apart.
func owned(_ w: [String: Any], _ owner: String) -> [String: Any] { w.merging([kCGWindowOwnerName as String: owner]) { _, b in b } }
let scene = sceneInventory([owned(cursor, "WindowServer"), owned(overlay, "Dock"), owned(run, "TextEdit"),
                            owned(win(11, 0, 0, 900, 700), "Google Chrome"), owned(win(12, 40, 40, 900, 700), "Google Chrome"),
                            owned(dockOverlay, "Dock")])
line("scene_counts_visible_layer0_per_owner", scene["windows"] as? Int == 3 &&
     (scene["owners"] as? [String: Int]) == ["TextEdit": 1, "Google Chrome": 2] && scene["other_layers"] as? Int == 2)
line("away_frame_from_the_same_list", windowFrame([cursor, run], id: 96) == runFrame && windowFrame([cursor], id: 96) == nil)
// R3: the space switch's Ctrl-arrow (ctrl+fn+numpad) is wrapped in Control down/up; the release ends at no flags.
let space = modifierSequence([.maskControl, .maskSecondaryFn, .maskNumericPad])
line("space_switch_presses_control_only", space.down.map { $0.0 } == [59] && space.down[0].1 == .maskControl)
line("space_switch_release_ends_clear", space.up.map { $0.0 } == [59] && space.up.last!.1.isEmpty)
let cmdShift = modifierSequence([.maskCommand, .maskShift])
line("two_modifiers_down_then_up_in_reverse", cmdShift.down.map { $0.0 } == [56, 55] && cmdShift.down[1].1 == [.maskShift, .maskCommand] &&
     cmdShift.up.map { $0.0 } == [55, 56] && cmdShift.up[0].1 == .maskShift && cmdShift.up[1].1.isEmpty)
line("plain_key_has_no_modifier_events", modifierSequence([]).down.isEmpty && modifierSequence([]).up.isEmpty)
// Production #461/#781 allowlist and argument shapes; no capture or live app.
let h = try! captureEncodePlan(["capture-encode", "hevc"])
line("capture_hevc_fixed_shape", h.executable == "/Users/Shared/enc461-iosurface/hevcencode" &&
     h.arguments == ["--display", "drm", "-w", "1920", "-h", "1088", "-n", "300",
                     "-o", "/Users/Shared/enc461-iosurface/captured.hevc", "--rcmode", "CQP", "--initialqp", "26",
                     "--intra_period", "30", "--idr_period", "30", "--ip_period", "1",
                     "--p2b", "0", "--lowpower", "0", "--syncmode"] &&
     h.reference == "/Users/Shared/enc461-iosurface/reference.bgra" && h.timeout == 130)
line("capture_hevc_exact_env", h.environment == ["PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "LIBVA_DRIVER_NAME": "iHD",
     "LIBVA_DRIVERS_PATH": "/opt/bigsurf-va/lib/dri", "BIGSURF_VA_REFERENCE_BGRA": "/Users/Shared/enc461-iosurface/reference.bgra"])
let f40 = try! captureEncodePlan(["capture-encode", "ffmpeg", "40", "/Users/Shared/bigsurf-r18-781/output40.h264"])
let f80 = try! captureEncodePlan(["capture-encode", "ffmpeg", "80", "/Users/Shared/bigsurf-r18-781/evidence-1/output80.h264"])
line("capture_ffmpeg_fixed_shape", f40.executable == "/Users/Shared/bigsurf-r18-781/capture-ffmpeg" &&
     f40.arguments == ["/dev/dri/renderD128", f40.output, "40", "--surface-stream-v1"] &&
     f80.arguments == ["/dev/dri/renderD128", f80.output, "80", "--surface-stream-v1"] && f40.reference == nil && f40.timeout == 30)
line("capture_ffmpeg_exact_env", f80.environment == ["PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "LIBVA_DRIVER_NAME": "iHD",
     "LIBVA_DRIVERS_PATH": "/opt/bigsurf-va/lib/dri", "DYLD_LIBRARY_PATH": "/opt/bigsurf-va/lib",
     "DYLD_INSERT_LIBRARIES": "/Users/Shared/bigsurf-r18-781/libva-sync-time.dylib", "BIGSURF_VA_SYNC_PER_CALL": "1"])
line("capture_log_paths", f40.stdout == f40.output + ".stdout.log" && f40.stderr == f40.output + ".stderr.log")
let root = "/Users/Shared/bigsurf-r18-781/"
let invalidRequests: [[String]] = [[], ["capture-encode"], ["capture-encode", "other"],
    ["capture-encode", "hevc", "/tmp/helper"], ["capture-encode", "hevc", "--lowpower", "1"],
    ["capture-encode", "ffmpeg", "40"], ["capture-encode", "ffmpeg", "80", root + "output80.h264", "DYLD_INSERT_LIBRARIES=/tmp/evil"],
    ["capture-encode", "ffmpeg", "20", root + "output20.h264"], ["capture-encode", "ffmpeg", "40", root + "output80.h264"],
    ["capture-encode", "ffmpeg", "40", "/private/tmp/bigsurf-r18-781/output40.h264"],
    ["capture-encode", "ffmpeg", "40", root + "../output40.h264"],
    ["capture-encode", "ffmpeg", "40", root + "./output40.h264"],
    ["capture-encode", "ffmpeg", "40", root + "/output40.h264"],
    ["capture-encode", "ffmpeg", "40", root + "-x/output40.h264"],
    ["capture-encode", "ffmpeg", "40", root + "a;touch x/output40.h264"],
    ["capture-encode", "ffmpeg", "40", root + "a\n/output40.h264"],
    ["capture-encode", "ffmpeg", "40", root + "%2e%2e/output40.h264"],
    ["capture-encode", "ffmpeg", "40", root + "output40.h264\0"]]
line("capture_invalid_requests_refused", invalidRequests.allSatisfy { (try? captureEncodePlan($0)) == nil })
func refuses(_ action: () throws -> Void) -> Bool { do { try action(); return false } catch { return true } }
line("snapshot_layout_valid", !refuses { try captureSnapshotLayout(complete: true, bgra: true,
     width: 1920, height: 1088, pitch: 7680, allocation: 7680 * 1088) })
line("snapshot_incomplete_refused", refuses { try captureSnapshotLayout(complete: false, bgra: true,
     width: 1920, height: 1088, pitch: 7680, allocation: 7680 * 1088) })
line("snapshot_format_refused", refuses { try captureSnapshotLayout(complete: true, bgra: false,
     width: 1920, height: 1088, pitch: 7680, allocation: 7680 * 1088) })
line("snapshot_dimensions_refused", refuses { try captureSnapshotLayout(complete: true, bgra: true,
     width: 1920, height: 1080, pitch: 7680, allocation: 7680 * 1088) })
line("snapshot_bad_stride_refused", refuses { try captureSnapshotLayout(complete: true, bgra: true,
     width: 1920, height: 1088, pitch: 0, allocation: 7680 * 1088) })
line("snapshot_short_allocation_refused", refuses { try captureSnapshotLayout(complete: true, bgra: true,
     width: 1920, height: 1088, pitch: 7680, allocation: 7680 * 1088 - 1) })
var expectedSnapshotEnv = h.environment
expectedSnapshotEnv["BIGSURF_VA_IOSURFACE_ID"] = "42"
expectedSnapshotEnv["BIGSURF_VA_IOSURFACE_READY_FD"] = "0"
expectedSnapshotEnv["BIGSURF_VA_SURFACE_MACH"] = "1"
line("snapshot_fixed_environment", try! captureSnapshotEnvironment(h.environment, surfaceID: 42) == expectedSnapshotEnv)
line("snapshot_zero_id_refused", refuses { _ = try captureSnapshotEnvironment(h.environment, surfaceID: 0) })
let ready = try! captureReadyPipe()
line("snapshot_producer_ready_then_eof", ready.readDataToEndOfFile() == Data([1]))
ready.closeFile()
let stdinReader = try! captureReadyPipe(), pipeChild = Process(), pipeOutput = Pipe()
let pipeDone = DispatchSemaphore(value: 0)
pipeChild.executableURL = URL(fileURLWithPath: "/bin/cat")
pipeChild.standardInput = stdinReader; pipeChild.standardOutput = pipeOutput
pipeChild.terminationHandler = { _ in pipeDone.signal() }
try! pipeChild.run()
let pipeWait = waitCaptureEncode(pipeChild, finished: pipeDone, timeout: 2)
line("snapshot_completion_inherited_as_stdin", !pipeWait.timedOut && pipeWait.reaped &&
     pipeChild.terminationStatus == 0 && pipeOutput.fileHandleForReading.readDataToEndOfFile() == Data([1]))
stdinReader.closeFile()
let scratch = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString).resolvingSymlinksInPath().path
try! FileManager.default.createDirectory(atPath: scratch, withIntermediateDirectories: false)
defer { try? FileManager.default.removeItem(atPath: scratch) }
try! captureRequireDirectory(scratch)
// Real synthetic IOSurface-backed sample: no display/capture authorization.
var pixel: CVPixelBuffer?
let attributes = [kCVPixelBufferIOSurfacePropertiesKey as String: [:]] as CFDictionary
precondition(CVPixelBufferCreate(kCFAllocatorDefault, 1920, 1088, kCVPixelFormatType_32BGRA,
                               attributes, &pixel) == kCVReturnSuccess)
precondition(CVPixelBufferLockBaseAddress(pixel!, []) == kCVReturnSuccess)
memset(CVPixelBufferGetBaseAddress(pixel!)!, 0x5a, CVPixelBufferGetBytesPerRow(pixel!) * 1088)
precondition(CVPixelBufferUnlockBaseAddress(pixel!, []) == kCVReturnSuccess)
var format: CMVideoFormatDescription?
precondition(CMVideoFormatDescriptionCreateForImageBuffer(allocator: kCFAllocatorDefault,
    imageBuffer: pixel!, formatDescriptionOut: &format) == noErr)
var timing = CMSampleTimingInfo(duration: .invalid, presentationTimeStamp: .zero, decodeTimeStamp: .invalid)
var sample: CMSampleBuffer?
precondition(CMSampleBufferCreateReadyWithImageBuffer(allocator: kCFAllocatorDefault,
    imageBuffer: pixel!, formatDescription: format!, sampleTiming: &timing, sampleBufferOut: &sample) == noErr)
line("snapshot_real_iosurface_accepted", !refuses { _ = try captureSnapshotPixels(sample!) })
let referenceLog = try! captureLog(scratch + "/reference.log")
line("snapshot_reference_deadline_refused", refuses {
    try captureSnapshotReference(sample!, path: scratch + "/expired.bgra", stderr: referenceLog, deadline: 0)
} && !FileManager.default.fileExists(atPath: scratch + "/expired.bgra"))
try! captureSnapshotReference(sample!, path: scratch + "/synthetic.bgra", stderr: referenceLog)
let referenceBytes = try! Data(contentsOf: URL(fileURLWithPath: scratch + "/synthetic.bgra"))
line("snapshot_reference_visible_rows", referenceBytes.count == 1920 * 1088 * 4 && referenceBytes.allSatisfy { $0 == 0x5a })
line("snapshot_reference_no_overwrite", refuses {
    try captureSnapshotReference(sample!, path: scratch + "/synthetic.bgra", stderr: referenceLog)
})
referenceLog.closeFile()
try! FileManager.default.createSymbolicLink(atPath: scratch + "/link", withDestinationPath: scratch)
line("capture_symlink_directory_refused", refuses { try captureRequireDirectory(scratch + "/link") })
try! FileManager.default.createSymbolicLink(atPath: scratch + "/dangling", withDestinationPath: scratch + "/absent")
line("capture_dangling_evidence_refused", refuses { try captureRequireFresh(scratch + "/dangling") })
line("capture_missing_directory_refused", refuses { try captureRequireDirectory(scratch + "/missing") })
let log = try! captureLog(scratch + "/log")
try! log.write(contentsOf: Data("preserve".utf8)); log.closeFile()
line("capture_existing_log_not_truncated", refuses { _ = try captureLog(scratch + "/log") } &&
     (try! String(contentsOfFile: scratch + "/log", encoding: .utf8)) == "preserve")
let testPlan = CaptureEncodePlan(executable: scratch + "/capture-ffmpeg", arguments: [], environment: [:],
                                output: scratch + "/output40.h264", reference: nil, timeout: 1)
try! Data().write(to: URL(fileURLWithPath: testPlan.executable))
try! Data().write(to: URL(fileURLWithPath: scratch + "/libva-sync-time.dylib"))
line("capture_fresh_files_accepted", !refuses { try validateCaptureFiles(testPlan) })
try! Data().write(to: URL(fileURLWithPath: testPlan.output))
line("capture_existing_output_refused", refuses { try validateCaptureFiles(testPlan) })
try! FileManager.default.removeItem(atPath: testPlan.output)
try! Data().write(to: URL(fileURLWithPath: testPlan.stdout))
line("capture_existing_stdout_refused", refuses { try validateCaptureFiles(testPlan) })
try! FileManager.default.removeItem(atPath: testPlan.stdout)
try! Data().write(to: URL(fileURLWithPath: testPlan.stderr))
line("capture_existing_stderr_refused", refuses { try validateCaptureFiles(testPlan) })
try! FileManager.default.removeItem(atPath: testPlan.stderr)
let referencePlan = CaptureEncodePlan(executable: scratch + "/hevcencode", arguments: [], environment: [:],
                                     output: testPlan.output, reference: scratch + "/reference.bgra", timeout: 1)
try! Data().write(to: URL(fileURLWithPath: scratch + "/hevcencode"))
line("snapshot_needs_encoder_not_capture_child", !refuses { try validateCaptureFiles(referencePlan) })
try! Data().write(to: URL(fileURLWithPath: referencePlan.reference!))
line("capture_existing_reference_refused", refuses { try validateCaptureFiles(referencePlan) })
try! FileManager.default.removeItem(atPath: referencePlan.reference!)
try! FileManager.default.removeItem(atPath: scratch + "/hevcencode")
try! FileManager.default.createSymbolicLink(atPath: scratch + "/hevcencode", withDestinationPath: testPlan.executable)
line("capture_symlink_encoder_refused", refuses { try validateCaptureFiles(referencePlan) })
try! FileManager.default.removeItem(atPath: scratch + "/libva-sync-time.dylib")
try! FileManager.default.createSymbolicLink(atPath: scratch + "/libva-sync-time.dylib", withDestinationPath: testPlan.executable)
line("capture_symlink_interposer_refused", refuses { try validateCaptureFiles(testPlan) })
// Exercise the production private-channel spawn/reaper with harmless children.
let privateNull = FileHandle(forUpdatingAtPath: "/dev/null")!
defer { privateNull.closeFile() }
let shortPlan = CaptureEncodePlan(executable: "/bin/sleep", arguments: ["0.01"], environment: [:],
    output: scratch + "/unused", reference: nil, timeout: 2)
let privateShort = try! CaptureChild(shortPlan, input: privateNull, output: privateNull, error: privateNull, onExit: {})
let privateNormal = privateShort.wait(2)
line("private_spawn_actual_exit", !privateNormal.timedOut && privateNormal.reaped &&
    privateShort.exitStatus().code == 0 && !privateShort.exitStatus().signaled)
let longPlan = CaptureEncodePlan(executable: "/bin/sleep", arguments: ["10"], environment: [:],
    output: scratch + "/unused", reference: nil, timeout: 2)
let privateLong = try! CaptureChild(longPlan, input: privateNull, output: privateNull, error: privateNull, onExit: {})
let privateKilled = privateLong.wait(0.05)
line("private_spawn_timeout_reaped", privateKilled.timedOut && privateKilled.reaped &&
    privateLong.exitStatus().code == 9 && privateLong.exitStatus().signaled)
// Harmless process tests exercise production deadline/reaping and libproc cleanup,
// never the allowlisted capture programs or any GUI app.
let sleeper = Process(), done = DispatchSemaphore(value: 0)
sleeper.executableURL = URL(fileURLWithPath: "/bin/sleep"); sleeper.arguments = ["10"]
sleeper.terminationHandler = { _ in done.signal() }
try! sleeper.run()
let waited = waitCaptureEncode(sleeper, finished: done, timeout: 0.05)
line("capture_timeout_kills_and_reaps", waited.timedOut && waited.reaped && sleeper.terminationReason == .uncaughtSignal && sleeper.terminationStatus == 9)
let child = Process(), childDone = DispatchSemaphore(value: 0)
child.executableURL = URL(fileURLWithPath: "/bin/sleep"); child.arguments = ["10"]
child.terminationHandler = { _ in childDone.signal() }
try! child.run()
captureKillChildren(getpid())
line("capture_nested_child_cleanup", childDone.wait(timeout: .now() + 2) == .success && child.terminationStatus == 9)
let normal = Process(), normalDone = DispatchSemaphore(value: 0)
normal.executableURL = URL(fileURLWithPath: "/usr/bin/true")
normal.terminationHandler = { _ in normalDone.signal() }
try! normal.run()
let normalWait = waitCaptureEncode(normal, finished: normalDone, timeout: 2)
line("capture_normal_exit_preserved", !normalWait.timedOut && normalWait.reaped && normal.terminationStatus == 0)
// Surface #373: the immediate AX read failed, and the same reference read settled after 1.44 s.
var minimizeNow: UInt64 = 0
let delayedMinimize = waitForMinimized({ minimizeNow >= 1_442_655_859 }, clock: { minimizeNow },
                                      pause: { minimizeNow += 50_000_000 })
line("minimize_wait_accepts_delayed_ax_state", delayedMinimize && minimizeNow == 1_450_000_000)
minimizeNow = 0
let stuckMinimize = waitForMinimized({ false }, clock: { minimizeNow }, pause: { minimizeNow += 50_000_000 })
line("minimize_wait_expires_when_window_stays_visible", !stuckMinimize && minimizeNow == 2_000_000_000)
// An unreadable or stale parked AX reference is not evidence that its WindowServer window is visible.
line("pre_input_disposable_only", workloadWindowProblem([112], disposable: 112, owner: 934, frontmost: 934) == nil)
line("pre_input_restored_draft_refused", workloadWindowProblem([112, 78], disposable: 112, owner: 934, frontmost: 934) != nil)
line("pre_input_disposable_offscreen_refused", workloadWindowProblem([78], disposable: 112, owner: 934, frontmost: 934) != nil)
line("pre_input_other_app_frontmost_refused", workloadWindowProblem([112], disposable: 112, owner: 934, frontmost: 225) != nil)
// Offscreen system windows with CGRectNull / CGRectInfinite / NaN bounds never raise NSInvalidArgumentException.
let nullBoundsWin: [String: Any] = [
    kCGWindowNumber as String: 901, kCGWindowOwnerPID as String: 88,
    kCGWindowOwnerName as String: "WindowServer", kCGWindowName as String: "",
    kCGWindowLayer as String: 0, kCGWindowAlpha as String: Double.nan,
    kCGWindowIsOnscreen as String: false,
    kCGWindowBounds as String: CGRect.null.dictionaryRepresentation,
]
let infBoundsWin: [String: Any] = [
    kCGWindowNumber as String: 902, kCGWindowOwnerPID as String: 89,
    kCGWindowOwnerName as String: "Dock", kCGWindowName as String: "Desktop",
    kCGWindowLayer as String: 0, kCGWindowAlpha as String: Double.infinity,
    kCGWindowIsOnscreen as String: false,
    kCGWindowBounds as String: CGRect.infinite.dictionaryRepresentation,
]
let nullEntry = windowEntry(nullBoundsWin), infEntry = windowEntry(infBoundsWin)
line("window_null_rect_zeroed", (nullEntry["frame"] as? [Double]) == [0, 0, 0, 0] && (nullEntry["alpha"] as? Double) == 0)
line("window_infinite_rect_zeroed", (infEntry["frame"] as? [Double]) == [0, 0, 0, 0] && (infEntry["alpha"] as? Double) == 0)
let rawNonFiniteReply: [String: Any] = [
    "ok": true, "sent": false, "tick_before": UInt64(9_007_199_254_740_993),
    "windows": [nullEntry, infEntry, ["bad_nan": Double.nan, "bad_inf": -Double.infinity, "cg_nan": CGFloat.nan]],
]
let encodedNonFinite = encodeReplyJSON(rawNonFiniteReply)
let decodedNonFinite = (try? JSONSerialization.jsonObject(with: encodedNonFinite)) as? [String: Any] ?? [:]
line("encode_reply_sanitizes_nan_and_preserves_bool_and_u64",
     decodedNonFinite["ok"] as? Bool == true &&
     decodedNonFinite["sent"] as? Bool == false &&
     (decodedNonFinite["tick_before"] as? NSNumber)?.uint64Value == UInt64(9_007_199_254_740_993))
// The server's reply to an untargeted key and type: refused before any event exists.
for (name, args) in [("reply_key_without_target", ["key", "12", "cmd"]), ("reply_type_without_target", ["type", "hello"])] {
    let r = (try? JSONSerialization.jsonObject(with: reply(args))) as? [String: Any] ?? [:]
    line(name, r["ok"] as? Bool == false && r["sent"] as? Bool == false && (r["error"] as? String)?.contains("--app") == true)
}
'''


class HelperDecision(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not shutil.which('xcrun'):
            raise unittest.SkipTest('no xcrun')
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        source = (ROOT / 'tools/surface-gui/SurfaceGUI.swift').read_text()
        declarations, entry, _ = source.partition('// MARK: entry\n')
        assert entry, 'SurfaceGUI.swift lost its // MARK: entry line'
        (tmp / 'SurfaceGUI.swift').write_text(declarations)
        (tmp / 'main.swift').write_text(SWIFT_MAIN)
        binary = tmp / 'decision'
        transport = ROOT / 'userspace/BigSurfVA/input/bva_capture_transport'
        objects = []
        for name in ('bva_capture_transport', 'bva_capture_mach'):
            obj = tmp / (name + '.o')
            subprocess.run(['xcrun', 'clang', '-O2', '-mmacosx-version-min=13.0', '-Wall', '-Wextra', '-Werror', '-c',
                            str(transport.parent / (name + '.c')), '-o', str(obj)], check=True, capture_output=True)
            objects.append(str(obj))
        subprocess.run(['xcrun', 'swiftc', '-import-objc-header', str(transport.with_suffix('.h')),
                        str(tmp / 'SurfaceGUI.swift'), str(tmp / 'main.swift'), *objects, '-lbsm', '-o', str(binary)],
                       check=True, capture_output=True)
        out = subprocess.run([str(binary)], check=True, capture_output=True, text=True).stdout
        cls.results = dict(line.split() for line in out.splitlines())

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_every_case(self):
        self.assertEqual(len(self.results), SWIFT_MAIN.count('line("') + 2)  # + the two reply cases
        for name, passed in self.results.items():
            with self.subTest(name):
                self.assertEqual(passed, '1')


class HostRequest(unittest.TestCase):
    def test_target_moves_to_the_front(self):
        self.assertEqual(G.request(['key', '12', 'cmd', '--app', 'com.apple.QuickTimePlayerX']),
                         ['--app', 'com.apple.QuickTimePlayerX', 'key', '12', 'cmd'])
        self.assertEqual(G.request(['type', 'hi', '--any']), ['--any', 'type', 'hi'])

    def test_key_and_type_without_target_are_refused(self):
        for args in (['key', '12', 'cmd'], ['type', 'hello']):
            with self.subTest(args[0]), self.assertRaises(ValueError):
                G.request(args)

    def test_pointer_and_other_commands_pass_without_target(self):
        self.assertEqual(G.request(['click', '10', '20']), ['click', '10', '20'])
        self.assertEqual(G.request(['quit', 'QuickTime Player']), ['quit', 'QuickTime Player'])

    def test_target_on_a_non_input_command_is_refused(self):
        with self.assertRaises(ValueError):
            G.request(['quit', 'Photos', '--any'])


QT = 'QuickTime Player'
DOC = {'owner': QT, 'layer': 0, 'name': 'hdr10-pq-3840x2160-60fps-5s.mov', 'frame': [100, 80, 960, 580]}
MENU = {'owner': QT, 'layer': 25, 'name': '', 'frame': [0, 0, 1440, 24]}


class FakeSurface:
    """The helper's status / windows / key replies, one state per poll (the last repeats), and a manual clock."""
    def __init__(self, states):
        self.states, self.polls, self.now, self.sent = states, 0, 0.0, []

    def call(self, args):
        state = self.states[min(self.polls, len(self.states) - 1)]
        if args == ['status']:
            return {'ok': True, 'locked': state.get('locked', False), 'frontmost': state['front']}
        if args == ['windows']:
            self.polls += 1
            return {'ok': True, 'windows': state['windows']}
        self.sent.append(args)
        return {'ok': True, 'sent': state['front'] == QT}

    def sleep(self, s):
        self.now += s


class HostPlay(unittest.TestCase):
    def run_play(self, states, *extra):
        f = FakeSurface(states)
        reply, rc = G.play([QT, *extra], call=f.call, clock=lambda: f.now, sleep=f.sleep)
        return f, reply, rc

    def test_waits_for_the_document_window_then_sends_to_that_app(self):
        # Run Z1 try 1: open -a, the window not up yet (only the menu bar), then up and frontmost.
        f, reply, rc = self.run_play([{'front': 'Music', 'windows': [MENU]}, {'front': QT, 'windows': [MENU]},
                                      {'front': QT, 'windows': [MENU, DOC]}])
        self.assertEqual(rc, 0)
        self.assertEqual(f.sent, [['--app', QT, 'key', '49']])
        self.assertEqual(reply['window'], DOC['name'])
        self.assertGreater(reply['waited_s'], 0)

    def test_window_never_ready_sends_nothing(self):
        for states, why in (([{'front': QT, 'windows': [MENU]}], 'no document window'),
                            ([{'front': 'Music', 'windows': [DOC]}], 'frontmost is Music'),
                            ([{'front': QT, 'windows': [DOC], 'locked': True}], 'locked')):
            with self.subTest(why):
                f, reply, rc = self.run_play(states, '--wait', '3')
                self.assertEqual(rc, 1)
                self.assertEqual(f.sent, [])
                self.assertFalse(reply['sent'])
                self.assertIn('window not ready', reply['error'])
                self.assertIn(why, reply['error'])

    def test_a_window_seen_once_is_not_enough(self):
        # Ready on one poll, gone on the next (a launch window replaced), ready again: sent only after two in a row.
        f, reply, rc = self.run_play([{'front': QT, 'windows': [DOC]}, {'front': QT, 'windows': [MENU]},
                                      {'front': QT, 'windows': [DOC]}])
        self.assertEqual(rc, 0)
        self.assertEqual(f.polls, 4)
        self.assertEqual(len(f.sent), 1)

    def test_title_and_hold(self):
        f, reply, rc = self.run_play([{'front': QT, 'windows': [DOC]}], '--title', 'other.mov', '--wait', '2')
        self.assertEqual((rc, f.sent), (1, []))
        f, reply, rc = self.run_play([{'front': QT, 'windows': [DOC]}], '--title', 'hdr10', '--for', '5')
        self.assertEqual((rc, reply['played_s']), (0, 5.0))

    def test_bad_arguments(self):
        for args in ([], ['--for', '5'], [QT, '--for'], [QT, '--wait', '-1'], [QT, '--bogus', '1']):
            with self.subTest(args), self.assertRaises(ValueError):
                G.play(args, call=lambda a: {}, clock=lambda: 0.0, sleep=lambda s: None)


def app(pid, bundle, name, policy='regular', **kw):
    return {'pid': pid, 'bundle_id': bundle, 'name': name, 'policy': policy, 'hidden': False, 'self': False, **kw}


def window(pid, owner, onscreen=True, w=900, h=700, layer=0, alpha=1):
    return {'id': pid * 10, 'pid': pid, 'owner': owner, 'name': '', 'layer': layer, 'alpha': alpha,
            'onscreen': onscreen, 'frame': [0, 0, w, h]}


FINDER = app(300, 'com.apple.finder', 'Finder')
HELPER = app(310, 'org.bigsurf.SurfaceGUI', 'BigSurfGUI', 'accessory', self=True)
DOCK = app(320, 'com.apple.dock', 'Dock', 'accessory')
CHROME = app(400, 'com.google.Chrome', 'Google Chrome')
TEXTEDIT = app(410, 'com.apple.TextEdit', 'TextEdit')
PHOTOS = app(420, 'com.apple.Photos', 'Photos')
MENU = app(430, 'com.example.menu', 'MenuThing', 'accessory')
AGENT = app(440, 'com.example.agent', 'AgentWin', 'accessory')
DAEMON = app(450, 'com.example.bg', 'Daemonish', 'prohibited')


class FakeSession:
    """apps / windows / quit / close-window of the helper over a mutable session. `stuck` apps never exit (a save
    sheet); `sheet` apps' close-window leaves the window up; `late` apps appear after the first settle."""
    def __init__(self, apps, windows, stuck=(), sheet=(), late=(), locked=False, accessibility=True, park_pending=0,
                 park_error=None):
        self.apps, self.windows, self.stuck, self.sheet, self.late = list(apps), list(windows), stuck, sheet, list(late)
        self.locked, self.accessibility, self.calls, self.now = locked, accessibility, [], 0.0
        self.parked, self.park_pending, self.park_error = [], park_pending, park_error

    def call(self, args):
        self.calls.append(args)
        if args == ['status']:
            return {'ok': True, 'locked': self.locked, 'accessibility': self.accessibility}
        if args == ['apps']:
            return {'ok': True, 'apps': list(self.apps)}
        if args == ['windows', 'all']:
            return {'ok': True, 'windows': list(self.windows)}
        if args == ['windows']:
            return {'ok': True, 'windows': [w for w in self.windows if w['onscreen']]}
        pid = int(args[1])
        if args[0] == 'park-windows':
            if self.park_error:
                return {'ok': False, 'error': self.park_error}
            if self.park_pending:
                self.park_pending -= 1
                self.now += 2   # the helper's own AXMinimized wait
                return {'ok': False, 'error': 'a window did not minimize within 2 seconds for %d' % pid}
            mine =[w for w in self.windows if w['pid'] == pid and w['onscreen']]
            self.parked.extend(mine)
            for w in mine:
                w['onscreen'] = False
            return {'ok': True, 'parked': len(mine)}
        if args[0] == 'close-window':
            mine = [w for w in self.windows if w['pid'] == pid and w['onscreen']]
            if not mine:
                return {'ok': False, 'error': 'X has no window', 'running': True}
            if pid in self.sheet:
                return {'ok': False, 'gone': False, 'window': 'Untitled', 'error': 'window "Untitled" still open 3 s after its close button (a sheet may be up)'}
            self.windows.remove(mine[0])
            return {'ok': True, 'gone': True, 'window': 'd'}
        assert args[0] == 'quit' and len(args) == 3, args
        if pid in self.stuck:
            return {'ok': False, 'running': True, 'requested': True, 'exited': False, 'dialog': 'a sheet on "Untitled"',
                    'error': 'Photos still running after 15 s and shows a sheet on "Untitled"; left running'}
        self.apps = [a for a in self.apps if a['pid'] != pid]
        self.windows = [w for w in self.windows if w['pid'] != pid]
        return {'ok': True, 'running': True, 'requested': True, 'exited': True}

    def sleep(self, s):
        self.now += s
        if self.late:
            a, w = self.late.pop(0)
            self.apps.append(a)
            self.windows.append(w)

    def run(self, *args):
        return G.quit_user_apps(list(args), call=self.call, clock=lambda: self.now, sleep=self.sleep)

    def kinds(self):
        return [c[0] for c in self.calls]


class HostQuitUserApps(unittest.TestCase):
    def test_selection(self):
        apps = [FINDER, HELPER, DOCK, CHROME, TEXTEDIT, PHOTOS, MENU, AGENT, DAEMON]
        wins = [window(300, 'Finder'), window(320, 'Dock', w=1440, h=960, layer=20), window(400, 'Google Chrome', onscreen=False),
                window(430, 'MenuThing', w=24, h=22), window(440, 'AgentWin'), window(450, 'Daemonish', onscreen=False)]
        sel = G.select_apps(apps, wins + [window(430, 'MenuThing', onscreen=False)], keep=['photos'])
        self.assertEqual([a['name'] for a in sel['quit']], ['Google Chrome', 'TextEdit', 'AgentWin'])
        self.assertIs(sel['relaunched'], TEXTEDIT)
        self.assertEqual(sel['close_finder'], 300)
        self.assertEqual([a['name'] for a in sel['kept']], ['Photos'])
        self.assertEqual([(a['name'], a['offscreen_windows']) for a in sel['reported']], [('MenuThing', 1)])

    def test_quits_every_app_by_pid_and_closes_textedit_first(self):
        s = FakeSession([FINDER, HELPER, DOCK, CHROME, TEXTEDIT], [window(400, 'Google Chrome'), window(410, 'TextEdit'),
                                                                   window(320, 'Dock', layer=20)])
        reply, rc = s.run('--wait', '15')
        self.assertEqual(rc, 0)
        self.assertEqual(reply['scene'], {'windows': 0, 'owners': {}, 'other_layers': 1})
        self.assertTrue(reply['scene_line'].startswith('Scene: empty desktop (home 0 windows (none), 1 other'))
        quits = [c for c in s.calls if c[0] == 'quit']
        self.assertEqual(quits, [['quit', '400', '15'], ['quit', '410', '15']])
        self.assertLess(s.calls.index(['close-window', '410']), s.calls.index(['quit', '410', '15']))
        self.assertNotIn(['quit', '300', '15'], s.calls)
        self.assertEqual({a['name'] for a in s.apps}, {'Finder', 'BigSurfGUI', 'Dock'})

    def test_refusal_is_reported_and_nothing_is_forced(self):
        s = FakeSession([FINDER, HELPER, PHOTOS, CHROME], [window(420, 'Photos'), window(400, 'Google Chrome')], stuck=(420,))
        reply, rc = s.run()
        self.assertEqual(rc, 2)
        self.assertIn('Photos', reply['error'])
        self.assertTrue(any('Photos' in r and 'sheet' in r for r in reply['refused']))
        self.assertEqual(set(s.kinds()), {'status', 'apps', 'windows', 'quit'})
        self.assertEqual(sum(c == ['quit', '420', '15'] for c in s.calls), 1)   # asked once, never again
        self.assertIn(PHOTOS, s.apps)
        self.assertNotIn(CHROME, s.apps)
        self.assertTrue(reply['scene_line'].startswith('Scene: not empty (home 1 windows (Photos 1)'))

    def test_textedit_sheet_stops_before_its_quit(self):
        s = FakeSession([FINDER, HELPER, TEXTEDIT], [window(410, 'TextEdit')], sheet=(410,))
        reply, rc = s.run()
        self.assertEqual(rc, 2)
        self.assertFalse(any(c[0] == 'quit' for c in s.calls))
        self.assertIn('TextEdit', reply['refused'][0])

    def test_park_preserves_unsaved_textedit_window_and_process(self):
        draft = window(410, 'TextEdit')
        s = FakeSession([FINDER, HELPER, TEXTEDIT], [draft], sheet=(410,))
        reply, rc = s.run('--park-relaunched')
        self.assertEqual(rc, 0)
        self.assertEqual(reply['parked'], [{'pid': 410, 'windows': 1}])
        self.assertEqual(reply['scene']['windows'], 0)
        self.assertIn(draft, s.windows)
        self.assertIn(TEXTEDIT, s.apps)
        self.assertNotIn('close-window', s.kinds())
        self.assertNotIn('quit', s.kinds())

    def test_textedit_window_on_another_space_is_quit_with_it(self):
        # #118 VRR run 2: the login reopened TextEdit with 2 windows off this space; the workload relaunches it fresh.
        s = FakeSession([FINDER, HELPER, TEXTEDIT], [window(410, 'TextEdit'), window(410, 'TextEdit', onscreen=False),
                                                     window(410, 'TextEdit', onscreen=False)])
        reply, rc = s.run()
        self.assertEqual(rc, 0)
        self.assertLess(s.calls.index(['close-window', '410']), s.calls.index(['quit', '410', '15']))
        self.assertIn('2 window(s)', reply['fresh'][0])
        self.assertNotIn(TEXTEDIT, s.apps)
        self.assertEqual(reply['refused'], [])

    def test_park_asks_again_while_a_minimize_is_pending(self):
        s = FakeSession([FINDER, HELPER, TEXTEDIT], [window(410, 'TextEdit')], park_pending=3)
        reply, rc = s.run('--park-relaunched')
        self.assertEqual(rc, 0)
        self.assertEqual(s.kinds().count('park-windows'), 4)
        self.assertIn(TEXTEDIT, s.apps)
        self.assertNotIn('quit', s.kinds())

    def test_park_still_pending_after_its_budget_quits_the_app(self):
        s = FakeSession([FINDER, HELPER, TEXTEDIT], [window(410, 'TextEdit')], park_pending=1000)
        reply, rc = s.run('--park-relaunched')
        self.assertEqual(rc, 0)
        self.assertIn(['quit', '410', '15'], s.calls)
        self.assertNotIn(TEXTEDIT, s.apps)
        self.assertEqual(len(reply['fresh']), 1)

    def test_park_refused_for_another_reason_stops(self):
        s = FakeSession([FINDER, HELPER, TEXTEDIT], [window(410, 'TextEdit')], park_error='session locked')
        reply, rc = s.run('--park-relaunched')
        self.assertEqual(rc, 2)
        self.assertNotIn('quit', s.kinds())

    def test_kept_app_window_leaves_the_scene_not_empty(self):
        s = FakeSession([FINDER, HELPER, PHOTOS], [window(420, 'Photos')])
        reply, rc = s.run('--keep', 'com.apple.Photos')
        self.assertEqual(rc, 3)
        self.assertFalse(any(c[0] == 'quit' for c in s.calls))
        self.assertEqual(reply['kept'], ['Photos (com.apple.Photos, pid 420)'])

    def test_app_reopened_by_the_login_is_quit_in_the_next_round(self):
        s = FakeSession([FINDER, HELPER, CHROME], [window(400, 'Google Chrome')], late=[(PHOTOS, window(420, 'Photos'))])
        reply, rc = s.run()
        self.assertEqual(rc, 0)
        self.assertEqual([c for c in s.calls if c[0] == 'quit'], [['quit', '400', '15'], ['quit', '420', '15']])

    def test_locked_or_no_accessibility_quits_nothing(self):
        for kw in ({'locked': True}, {'accessibility': False}):
            s = FakeSession([FINDER, CHROME], [window(400, 'Google Chrome')], **kw)
            reply, rc = s.run()
            self.assertEqual(rc, 1)
            self.assertEqual(s.kinds(), ['status'])

    def test_bad_arguments(self):
        for args in (['--wait', '0'], ['--wait'], ['--bogus', '1'], ['--wait', '121']):
            with self.subTest(args), self.assertRaises(ValueError):
                G.quit_user_apps(args, call=lambda a: {}, clock=lambda: 0.0, sleep=lambda s: None)


if __name__ == '__main__':
    unittest.main()
