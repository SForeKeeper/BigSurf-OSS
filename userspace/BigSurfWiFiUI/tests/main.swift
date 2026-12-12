// SPDX-License-Identifier: BSD-3-Clause
// Host tests for the BigSurf WiFi menu-bar app (no AppKit, root or radio).
// Usage: wifi-ui-tests ABSOLUTE_PRIVATE_FIXTURE_DIRECTORY
import Foundation

let arguments = CommandLine.arguments
guard arguments.count == 2, arguments[1].hasPrefix("/") else {
    FileHandle.standardError.write("usage: wifi-ui-tests ABSOLUTE_FIXTURE_DIRECTORY\n".data(using: .utf8)!)
    exit(2)
}
runControllerTests()
let controllerChecks = checks
runAdapterTests(root: arguments[1])
print("PASS WiFiUITests controller=\(controllerChecks) adapter=\(checks - controllerChecks)")
