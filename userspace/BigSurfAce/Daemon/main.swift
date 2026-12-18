// SPDX-License-Identifier: BSD-3-Clause
// org.bigsurf.aced: with no arguments the root daemon, otherwise its client.
import Foundation

let arguments = Array(CommandLine.arguments.dropFirst())
if arguments == [LiveLockTimeWriter.helperCommand] { exit(requirePasswordInSession()) }
if !arguments.isEmpty { exit(runControl(arguments)) }
guard geteuid() == 0 else {
    FileHandle.standardError.write(Data("aced: the daemon runs as root (launchd org.bigsurf.aced)\n".utf8))
    exit(1)
}
runDaemon(bus: PerformanceBus(inner: Switch2Bus(inner: BridgeBus(inner: AgentBus(drivers: TouchBus(inner: KeyboardBus(inner: IOKitBus())))))), storePath: SettingsStore.defaultPath, listener: AceServer.machListener(),
          console: SCConsoleLookup())
