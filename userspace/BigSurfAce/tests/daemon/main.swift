// SPDX-License-Identifier: BSD-3-Clause
// Usage: ace-daemon-tests ABSOLUTE_FRESH_DIRECTORY
import Foundation

let arguments = CommandLine.arguments
guard arguments.count == 2, arguments[1].hasPrefix("/") else {
    FileHandle.standardError.write(Data("usage: ace-daemon-tests ABSOLUTE_FRESH_DIRECTORY\n".utf8))
    exit(2)
}
runDaemonTests(root: arguments[1])
print("PASS AceDaemonTests checks=\(checks)")
