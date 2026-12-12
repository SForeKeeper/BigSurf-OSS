import Foundation

// Host test of the launcher's decision (Decision.swift) on process lists shaped like the Surface's.
var failures = 0
func expect(_ got: LaunchAction, _ want: LaunchAction, _ name: String) {
    if got != want { failures += 1; print("FAIL \(name): got \(got), want \(want)") }
}

let app = "/Applications/Google Chrome.app/Contents"
let helpers = app + "/Frameworks/Google Chrome Framework.framework/Versions/157.0.8103.79/Helpers"
let gpu = "  904 " + helpers + "/Google Chrome Helper (Aperitif).app/Contents/MacOS/Google Chrome Helper (Aperitif) --type=gpu-process --disable-gpu-sandbox --use-gl=disabled"
let renderer = "  912 " + helpers + "/Google Chrome Helper (Renderer).app/Contents/MacOS/Google Chrome Helper (Renderer) --type=renderer"
let other = "  300 /System/Library/CoreServices/Finder.app/Contents/MacOS/Finder\n  301 /bin/zsh -c echo Google Chrome.app/Contents/MacOS/Google Chrome --disable-gpu-sandbox"

expect(decide(psOutput: ""), .start, "empty list")
expect(decide(psOutput: other), .start, "no browser; the name inside another command's arguments")
expect(decide(psOutput: [gpu, renderer].joined(separator: "\n")), .start, "helpers left over without a browser")
expect(decide(psOutput: "  550 " + app + "/MacOS/Google Chrome\n" + renderer), .quitFirst(pid: 550), "plain launch")
expect(decide(psOutput: "  550 " + app + "/MacOS/Google Chrome --restore-last-session\n" + gpu), .quitFirst(pid: 550),
       "other switches only; the GPU helper's switch does not count")
expect(decide(psOutput: "  550 " + app + "/MacOS/Google Chrome --disable-gpu-sandbox-x"), .quitFirst(pid: 550),
       "a longer switch is not the switch")
expect(decide(psOutput: other + "\n  550 " + app + "/MacOS/Google Chrome --disable-gpu-sandbox\n" + gpu),
       .activate(pid: 550), "browser with the switch")
expect(decide(psOutput: "  77 /tmp/test-user/Applications/Google Chrome.app/Contents/MacOS/Google Chrome --foo --disable-gpu-sandbox"),
       .activate(pid: 77), "Chrome outside /Applications")
expect(decide(psOutput: "  550 " + app + "/MacOS/Google Chrome --disable-gpu-sandbox\n  610 " + app + "/MacOS/Google Chrome --user-data-dir=/tmp/p"),
       .quitFirst(pid: 610), "a second instance without the switch")
expect(decide(psOutput: "  550 /Applications/Google Chrome Canary.app/Contents/MacOS/Google Chrome Canary"), .start,
       "Canary is not Chrome")
expect(decide(psOutput: "  550 " + app + "/MacOS/Google Chrome " + chromeLaunchArguments.joined(separator: " ")),
       .activate(pid: 550), "browser launched with sandbox and ProMotion pacing switches")
// Chromium accepts the feature list as one comma-separated argument on the initial browser launch.
let expectedFeatures = "--enable-features=CADisplayLinkInGpu,ThrottleMainFrameTo60Hz,ThrottleOffscreenCanvasTo60Hz"
if chromeLaunchArguments != ["--disable-gpu-sandbox", expectedFeatures] {
    failures += 1
    print("FAIL unexpected browser arguments: \(chromeLaunchArguments)")
}

if failures == 0 { print("PASS 11 cases") } else { print("\(failures) failed"); exit(1) }
