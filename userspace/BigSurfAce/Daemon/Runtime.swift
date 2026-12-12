// SPDX-License-Identifier: BSD-3-Clause
// aced's process entry points: the daemon (run by launchd as root) and the
// small client `aced get [ID] | set ID VALUE | watch | status | watch-status`,
// which talks to the daemon like the app does.
import Foundation
import XPC

public func aceLog(_ line: String) {
    let stamp = ISO8601DateFormatter().string(from: Date())
    FileHandle.standardError.write(Data((stamp + " aced: " + line + "\n").utf8))
}

/// Starts the engine and the listener; never returns.
public func runDaemon(bus: DriverBus, storePath: String, listener: xpc_connection_t, console: ConsoleLookup,
                      system: SystemReader = LiveSystem(), recordPath: String = StatusCollector.recordPath,
                      processes: ProcessTable = LiveProcessTable(), field: FieldRecorder = LiveFieldRecorder(),
                      power: SystemPowerWriter? = PmsetPowerWriter(),
                      lockTime: LockTimeWriter? = LiveLockTimeWriter(), loginCookie: Bool = true) -> Never {
    let engine = Engine(storePath: storePath, bus: bus, powerSignal: NotifyPowerSourceSignal(),
                        lowPowerSignal: ProcessInfoLowPowerSignal(), log: aceLog)
    engine.start()
    let status = StatusCollector(bus: bus, system: system, queue: engine.queue, recordPath: recordPath, log: aceLog)
    status.start()
    let server = AceServer(engine: engine, status: status, actions: ActionRunner(table: processes, field: field, power: power,
                                                                                lockTime: lockTime, log: aceLog),
                           authorizer: Authorizer(console: console), listener: listener, log: aceLog)
    server.start()
    let cookie = LoginLockCookie(log: aceLog)
    if loginCookie { cookie.start() }
    aceLog("listening, protocol \(AceWire.protocolVersion), \(engine.descriptors.filter { $0.available }.count) "
           + "of \(engine.descriptors.count) settings available")
    withExtendedLifetime((server, cookie)) { dispatchMain() }
}

/// Parses a command-line value for `descriptor`'s kind.
public func parseValue(_ text: String, for descriptor: SettingDescriptor) -> SettingValue? {
    switch descriptor.kind.form {
    case .toggle:
        switch text.lowercased() { case "on", "true", "1", "yes": return .bool(true)
        case "off", "false", "0", "no": return .bool(false)
        default: return nil }
    case .integer: return Int(text).map { .integer($0) }
    case .choice: return .choice(text)
    case .usageMap: return WireCoding.decode([UsagePair].self, Data(text.utf8)).map { .usageMap($0) }
    case .textList:
        // Comma-separated; "" or "none" is the empty list.
        let t = text.trimmingCharacters(in: .whitespaces)
        if t.isEmpty || t == "none" { return .textList([]) }
        return .textList(t.split(separator: ",", omittingEmptySubsequences: false)
            .map { $0.trimmingCharacters(in: .whitespaces) })
    case .postureRules:
        // posture:setting=value;...; "" or "none" is the empty set. Each value
        // is parsed for its own setting's kind.
        let t = text.trimmingCharacters(in: .whitespaces)
        if t.isEmpty || t == "none" { return .postureRules([]) }
        var rules: [PostureRule] = []
        for part in t.split(separator: ";", omittingEmptySubsequences: false) {
            let item = part.trimmingCharacters(in: .whitespaces)
            guard let colon = item.firstIndex(of: ":"), let equals = item.firstIndex(of: "="), colon < equals else { return nil }
            let setting = String(item[item.index(after: colon)..<equals])
            guard let target = Catalog.descriptor(setting), target.id != descriptor.id,
                  let value = parseValue(String(item[item.index(after: equals)...]), for: target) else { return nil }
            rules.append(PostureRule(posture: String(item[..<colon]), setting: setting, value: value))
        }
        return .postureRules(rules)
    case .gestureBindings:
        // A JSON list of {trigger, action} (GestureBindings.swift); "" or "none" is the
        // kernel's built-in table; a preset name (system, trackpad, windows, ipad) is its list.
        // {"overlap":["top"],"bindings":[...]} is a list whose zones may overlap on the edges named.
        let t = text.trimmingCharacters(in: .whitespaces)
        if t.isEmpty || t == "none" { return .gestureBindings([]) }
        if let list = GestureBindings.preset(named: t) { return .gestureBindings(list) }
        if let list = WireCoding.decode([GestureBinding].self, Data(t.utf8)) { return .gestureBindings(list) }
        struct Table: Decodable { var overlap: [String], bindings: [GestureBinding] }
        return WireCoding.decode(Table.self, Data(t.utf8)).map { .gestureBindings($0.bindings, overlap: $0.overlap) }
    case .action:
        // an action type with no fields (mission-control), or one action as JSON
        // ({"type":"shortcut","usage":44,"modifiers":["command"]}, GestureBindings.swift).
        let t = text.trimmingCharacters(in: .whitespaces)
        if t.hasPrefix("{") { return WireCoding.decode(GestureAction.self, Data(t.utf8)).map { .action($0) } }
        return t.isEmpty ? nil : .action(GestureAction(t))
    case .curve:
        // "x1,y1,x2,y2" in 0..1, or a preset name (soft, linear, firm).
        return PressureCurve(text: text).map { .curve($0) }
    case .readout: return nil
    }
}

func describe(_ s: SettingState) -> String {
    let value = s.value?.description ?? "-"
    var line = s.descriptor.id + " = " + value
        + (s.stored ? " (stored)" : s.apply.state == .engineDefault ? " (not stored)" : "") + " [" + s.apply.state.rawValue
    if s.apply.instances > 0 { line += ", \(s.apply.instances) instance(s)" }
    if let d = s.apply.detail { line += ": " + d }
    line += "]"
    if let reason = s.descriptor.unavailableReason { line += " unavailable: " + reason }
    return line
}

func describe(_ i: StatusItem) -> String {
    let stamp = ISO8601DateFormatter().string(from: Date(timeIntervalSince1970: i.sampled))
    return i.id + " = " + i.display + (i.unavailable.map { " (" + $0 + ")" } ?? "") + " [" + i.source + "] @" + stamp
}

/// `aced [--service NAME] get [ID] | set ID VALUE | layout [JSON] | watch | status | watch-status`. With --service the
/// daemon is looked up in the caller's own launchd domain and must run as the
/// caller (a development daemon); otherwise it is the root system daemon.
public func runControl(_ arguments: [String]) -> Int32 {
    var args = arguments
    let client: AceClient
    if args.first == "--service", args.count >= 2 {
        client = AceClient(machService: args[1], privileged: false, expectedServerUid: getuid())
        args.removeFirst(2)
    } else {
        client = AceClient()
    }
    func fail(_ text: String) -> Int32 { FileHandle.standardError.write(Data((text + "\n").utf8)); return 1 }
    switch args.first {
    case "get":
        switch client.sendSync(Request(op: .snapshot)) {
        case .failure(let e): return fail(e.description)
        case .success(let reply):
            guard let snapshot = reply.snapshot else { return fail("no snapshot") }
            if args.count == 1 { print("file: " + snapshot.file) }
            for s in snapshot.settings where args.count == 1 || s.descriptor.id == args[1] { print(describe(s)) }
            for a in snapshot.actions ?? [] where args.count == 1 || a.id == args[1] {
                print(a.id + " (action): " + (a.unavailableReason.map { "unavailable: " + $0 } ?? "available"))
            }
            return 0
        }
    case "set" where args.count == 3:
        guard case .success(let reply) = client.sendSync(Request(op: .snapshot)),
              let d = reply.snapshot?.settings.first(where: { $0.descriptor.id == args[1] })?.descriptor
        else { return fail("unknown setting or aced unreachable: " + args[1]) }
        guard let value = parseValue(args[2], for: d) else { return fail("not a \(d.kind.form.rawValue) value: " + args[2]) }
        switch client.sendSync(Request(op: .set, id: args[1], value: value)) {
        case .failure(let e): return fail(e.description)
        case .success(let r): print(r.state.map(describe) ?? "ok"); return 0
        }
    case "layout" where args.count == 1:
        // The layout touch.gesture-bindings follows now, as JSON.
        switch client.sendSync(Request(op: .snapshot)) {
        case .failure(let e): return fail(e.description)
        case .success(let reply):
            guard let layout = reply.snapshot?.layout else { return fail("this aced reports no layout") }
            print(String(decoding: WireCoding.encode(layout), as: UTF8.self))
            return 0
        }
    case "layout" where args.count == 2:
        // A layout report as the touch agent sends it; only the console user may send one.
        guard let layout = WireCoding.decode(SystemLayout.self, Data(args[1].utf8)) else { return fail("not a layout: " + args[1]) }
        switch client.sendSync(Request(op: .layout, layout: layout)) {
        case .failure(let e): return fail(e.description)
        case .success: print("layout: " + layout.title); return 0
        }
    case "perform" where args.count >= 2:
        // `aced perform field.mark via=cli`: arguments as KEY=VALUE words.
        var arguments: [String: String] = [:]
        for word in args.dropFirst(2) {
            guard let eq = word.firstIndex(of: "=") else { return fail("not KEY=VALUE: " + word) }
            arguments[String(word[..<eq])] = String(word[word.index(after: eq)...])
        }
        if args[1] == ActionCatalog.fieldMark && arguments["via"] == nil { arguments["via"] = "cli" }
        switch client.sendSync(Request(op: .perform, id: args[1], arguments: arguments.isEmpty ? nil : arguments)) {
        case .failure(let e): return fail(e.description)
        case .success(let reply):
            let result = (reply.result ?? [:]).sorted { $0.key < $1.key }.map { $0.key + "=" + $0.value }
            print(args[1] + ": done" + (result.isEmpty ? "" : " " + result.joined(separator: " "))); return 0
        }
    case "status":
        switch client.sendSync(Request(op: .status)) {
        case .failure(let e): return fail(e.description)
        case .success(let reply):
            guard let report = reply.status else { return fail("no status") }
            report.items.forEach { print(describe($0)) }
            return 0
        }
    case "watch-status" where args.count <= 2:
        let requested: Double?
        if args.count == 2 {
            guard let seconds = Double(args[1]), seconds.isFinite, seconds > 0 else {
                return fail("not a positive interval in seconds: " + args[1])
            }
            requested = seconds
        } else {
            requested = nil
        }
        client.start(onEvent: { event in
            if let r = event.status { print("--"); r.items.forEach { print(describe($0)) }; fflush(stdout) }
        }, onClose: { e in FileHandle.standardError.write(Data((e.description + "\n").utf8)); exit(1) })
        guard case .success = client.sendSync(Request(op: .watchStatus, interval: requested)) else { return fail("watch-status failed") }
        dispatchMain()
    case "watch":
        client.start(onEvent: { event in event.changed.forEach { print(describe($0)) }; fflush(stdout) },
                     onClose: { e in FileHandle.standardError.write(Data((e.description + "\n").utf8)); exit(1) })
        guard case .success = client.sendSync(Request(op: .subscribe)) else { return fail("subscribe failed") }
        dispatchMain()
    default:
        return fail("usage: aced [--service NAME] get [ID] | set ID VALUE | perform ID [KEY=VALUE...] | layout [JSON] | watch | status | watch-status")
    }
}
