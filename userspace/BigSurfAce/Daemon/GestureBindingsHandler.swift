// SPDX-License-Identifier: BSD-3-Clause
// Ace S3a: touch.gesture-bindings on BigSurfTouchAdapter and the touch agent.
//
// BigSurfTouchAdapter::setBindings (drivers/LPSS/HID/TouchAdapter.cpp) takes
// TouchBindings (an array of ten-number row dictionaries, eleven with Touch A11 Hold, empty for the preset)
// with TouchBindingsGeneration (0..65535), the two alone in the dictionary, from
// an administrator or the console user; it validates the whole table under its
// gate (TouchBindings.hpp validateBindings), keeps the previous one and counts
// TouchBindingsRejected on a refusal (BadArgument), and publishes the rows back.
// The touch agent (BindingPolicy.swift) reads TouchBindingActions {Generation,
// Actions} from org.bigsurf.touch-keyboard when a fired row's generation differs
// from its cached one. So the agent's table is written first, then the rows with
// the same generation; when the adapter refuses, the agent gets its previous
// table back, and the engine stores nothing.
//
// Ace S3c: the list is compiled against the session's layout (Dock and Stage
// Manager, SystemLayout), so the driver holds the value when its rows and the
// agent's table read back as compile(value, layout).
import Foundation

extension Handlers {
    static let gestureBindingsAbsent = "The touch driver (BigSurfTouchAdapter) is not running on this Mac, or it is a build "
        + "without TouchBindings."

    /// The touch agent's preferences while its LaunchAgent is installed (as AgentBus decides).
    static func liveTouchAgent() -> DriverService? {
        FileManager.default.fileExists(atPath: AgentPreferences.touchKeyboardLaunchAgent)
            ? AgentPreferences(domain: AgentPreferences.touchKeyboardDomain) : nil
    }

    public static let touchGestureBindings = gestureBindings(agent: liveTouchAgent)

    /// The layout aced last took and the live touch services on the engine queue.
    final class LayoutCell {
        var layout = SystemLayout.fallback
        var peers: [DriverService] = []
    }

    /// `agent` is the touch agent's preference domain, or nil where the agent is not installed:
    /// a table with rows the agent performs is then refused as unsupported. The list is
    /// compiled against `layout` when given, else against the layout the engine reports
    /// (Ace S3d); a table that needs an action type of Touch A9 is refused as
    /// unsupported unless that layout's vocabulary has it. Nothing stored: the system preset.
    public static func gestureBindings(agent: @escaping () -> DriverService?,
                                       layout fixed: (() -> SystemLayout)? = nil) -> SettingHandler {
        let cell = LayoutCell()
        let layout = fixed ?? { cell.layout }
        func live(_ adapter: DriverService) -> [GestureBinding]? {
            guard let rows = adapter.property(GestureBindings.rowsKey) else { return nil }
            let generation = GestureBindings.int(adapter.property(GestureBindings.generationKey)) ?? 0
            return GestureBindings.decompile(rows: rows, generation: generation, actions: agent()?.property(GestureBindings.actionsKey))
        }
        /// the edges the live table lets zones overlap on (none on a driver before it).
        func liveOverlap(_ adapter: DriverService) -> [String] {
            GestureBindings.overlapEdges(GestureBindings.int(adapter.property(GestureBindings.overlapKey)) ?? 0)
        }
        return SettingHandler(
        settingID: GestureBindings.settingID, className: "BigSurfTouchAdapter",
        apply: { value, adapter in
            guard case .gestureBindings(let list, let overlap) = value, GestureBindings.problem(list, overlap: overlap) == nil
            else { return IOReturnCode.badArgument }
            let now = layout()
            let compiled = GestureBindings.compile(list, now)
            let agentService = agent()
            if agentService == nil && !compiled.actions.isEmpty { return IOReturnCode.unsupported }
            let types = Set(compiled.actions.compactMap { $0["Type"] as? String })
            if !types.intersection(GestureBindings.vocabularyTypes).isSubset(of: now.vocabulary ?? []) { return IOReturnCode.unsupported }
            let kernelGeneration = GestureBindings.int(adapter.property(GestureBindings.generationKey)) ?? 0
            let previous = agentService?.property(GestureBindings.actionsKey)
            let expected = GestureBindings.expected(list, now)
            // When another live touch service (BigSurfTouchAdapter beside BigSurfVirtualTouch)
            // already holds this compiled table and overlap mask at the agent's active generation,
            // reuse that generation so both kernel services and the session agent agree on one number.
            let sharedGeneration = cell.peers.first { other in
                guard other.registryID != adapter.registryID else { return false }
                let g = GestureBindings.int(other.property(GestureBindings.generationKey)) ?? 0
                guard g > 0, agentService == nil || GestureBindings.generation(ofActions: previous) == g else { return false }
                return live(other) == expected && liveOverlap(other) == overlap
            }.flatMap { GestureBindings.int($0.property(GestureBindings.generationKey)) }
            let generation: Int
            if let sharedGeneration {
                generation = sharedGeneration
            } else {
                // Above every live instance's and the agent's last generation, so the agent never
                // keeps an older table under the new number.
                let peerMax = cell.peers.compactMap { GestureBindings.int($0.property(GestureBindings.generationKey)) }.max() ?? 0
                generation = max(max(kernelGeneration, peerMax), GestureBindings.generation(ofActions: previous) ?? 0) % 0xffff + 1
                if let a = agentService {
                    let code = a.setProperties([GestureBindings.actionsKey: ["Generation": generation, "Actions": compiled.actions]])
                    guard code == IOReturnCode.success else { return code }
                }
            }
            // The overlap key only with an edge set: a table without overlap is written as before ,
            // and a driver before it refuses one with overlap (three keys) as a bad argument.
            var write: [String: Any] = [GestureBindings.rowsKey: compiled.rows, GestureBindings.generationKey: generation]
            if !overlap.isEmpty { write[GestureBindings.overlapKey] = GestureBindings.overlapMask(overlap) }
            let code = adapter.setProperties(write)
            if code != IOReturnCode.success, sharedGeneration == nil, let a = agentService {
                // The kernel kept its table: give the agent the one that matches it.
                let restore: Any = previous ?? ["Generation": kernelGeneration, "Actions": [[String: Any]]()]
                _ = a.setProperties([GestureBindings.actionsKey: restore])
            }
            return code
        },
        readback: { adapter in live(adapter).map { .gestureBindings($0, overlap: liveOverlap(adapter)) } },
        retryable: [IOReturnCode.notReady],
        absentReason: gestureBindingsAbsent,
        serves: { $0.property(GestureBindings.generationKey) != nil },
        matches: { value, adapter in
            // No readable table (no rows published, or the halves disagree) counts as held, as a nil readback does.
            guard case .gestureBindings(let list, let overlap) = value, let now = live(adapter) else { return true }
            return now == GestureBindings.expected(list, layout()) && liveOverlap(adapter) == overlap
        },
        fallback: (.gestureBindings(GestureBindings.preset(named: "system")!), "the system preset"),
        followLayout: { cell.layout = $0 },
        followInstances: { cell.peers = $0 },
        // a table with vocabulary types (the system preset's screenshot and quick-note
        // corners) waits for the agent's first report rather than being refused at boot.
        needsLayout: fixed != nil ? nil : { value in
            guard case .gestureBindings(let list, _) = value, agent() != nil else { return false }
            let types = Set(GestureBindings.compile(list, layout()).actions.compactMap { $0["Type"] as? String })
            return !types.isDisjoint(with: GestureBindings.vocabularyTypes)
        })
    }
}
