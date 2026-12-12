// SPDX-License-Identifier: BSD-3-Clause
// Field F2b: the owner's mark from the app (hotkey or menu-bar row) and
// the one pending mark afterwards. A mark sends `field.mark` at once and draws
// nothing for 2 s, so the recorder's flip ring sees the session as it was; then
// the menu-bar item shows the pending mark, and for 10 minutes the owner may pick
// a category and type a note, which go to the run's incident.json through
// `field.annotate`. One mark is pending at a time: a newer mark replaces it, a
// mark the recorder coalesced into the same run keeps its window. The window is
// counted from before the request was sent, so it closes here before it closes
// in the recorder. No SwiftUI here, so it is host-tested.
import Foundation
import Observation

@Observable
public final class FieldMarkModel {
    public struct Pending: Equatable {
        public var run: String
        /// Uptime (s) when the mark was sent.
        public var markedAt: Double
        public var category = ""
        public var note = ""
    }

    /// Nothing is drawn for this long after a mark.
    public static let quiet: Double = 2

    /// The pending mark, once the quiet period is over; nil otherwise.
    public private(set) var shown: Pending?
    /// The last outcome, shown under the menu-bar row ("Marked field-…", a refusal).
    public private(set) var line: String?

    public typealias Perform = (_ id: String, _ arguments: [String: String],
                                _ done: @escaping (Result<[String: String], WireError>) -> Void) -> Void
    @ObservationIgnored private let perform: Perform
    @ObservationIgnored private let now: () -> Double
    @ObservationIgnored private let after: (Double, @escaping () -> Void) -> Void
    @ObservationIgnored private(set) var pending: Pending?
    @ObservationIgnored private(set) var marking = false
    /// True during the 2 s post-mark quiet window (`[sent, sent + quiet]`) so `AppModel` and
    /// `QuickPanelView` pause `aced` status watches, control polling, and UI updates, preventing
    /// WindowServer composition bursts.
    public private(set) var inQuietWindow = false {
        didSet {
            guard inQuietWindow != oldValue else { return }
            onQuietWindowChanged?(inQuietWindow)
        }
    }
    @ObservationIgnored public var onQuietWindowChanged: ((Bool) -> Void)?
    @ObservationIgnored private var generation = 0

    public init(perform: @escaping Perform, now: @escaping () -> Double,
                after: @escaping (Double, @escaping () -> Void) -> Void) {
        self.perform = perform; self.now = now; self.after = after
    }

    /// Seconds of the note window left, or nil when nothing is pending.
    public var remaining: Double? {
        guard let p = pending else { return nil }
        let left = p.markedAt + FieldMark.noteWindow - now()
        return left > 0 ? left : nil
    }

    /// One mark. Ignored while a mark is in flight (a held hotkey repeats).
    public func mark(via: String) {
        guard !marking else { return }
        marking = true
        inQuietWindow = true
        let sent = now()
        perform(ActionCatalog.fieldMark, ["via": via]) { [weak self] result in
            guard let self else { return }
            self.marking = false
            let reveal: Double
            switch result {
            case .failure(let e):
                reveal = max(0, sent + Self.quiet - self.now())
                self.generation += 1
                let g = self.generation
                self.after(reveal) { [weak self] in
                    guard let self, self.generation == g else { return }
                    self.inQuietWindow = false
                    self.line = "Not marked: " + e.message
                }
                return
            case .success(let r):
                guard let run = r["run"] else {
                    self.inQuietWindow = false
                    return
                }
                if self.pending?.run != run || self.remaining == nil {
                    self.pending = Pending(run: run, markedAt: sent)
                }
                reveal = max(0, sent + Self.quiet - self.now())
            }
            self.generation += 1
            let g = self.generation
            self.after(reveal) { [weak self] in
                guard let self, self.generation == g, let p = self.pending else { return }
                self.inQuietWindow = false
                self.shown = p
                self.line = "Marked " + p.run
                let left = p.markedAt + FieldMark.noteWindow - self.now()
                self.after(max(0, left)) { [weak self] in
                    guard let self, self.generation == g else { return }
                    self.expire()
                }
            }
        }
    }

    /// The owner's category (one of FieldMark.categories, or "" for none) and note for the pending mark.
    public func annotate(category: String, note: String, done: ((WireError?) -> Void)? = nil) {
        guard let p = pending else { done?(WireError(.badRequest, "no pending mark")); return }
        guard remaining != nil else {
            expire(); done?(WireError(.refused, "the 10-minute note window has closed")); return
        }
        guard category.isEmpty || FieldMark.categories.contains(category) else {
            done?(WireError(.badRequest, "not a category: " + category)); return
        }
        let text = FieldMark.clean(note)
        guard !category.isEmpty || !text.isEmpty else { done?(WireError(.badRequest, "nothing to add")); return }
        perform(ActionCatalog.fieldAnnotate, ["run": p.run, "category": category, "note": text]) { [weak self] result in
            guard let self else { return }
            switch result {
            case .success:
                if self.pending?.run == p.run { self.clear() }
                self.line = "Described " + p.run
                done?(nil)
            case .failure(let e):
                self.line = "Not saved: " + e.message
                done?(e)
            }
        }
    }

    /// The owner closes the pending mark without a note; the run stays as marked.
    public func dismiss() { clear() }

    private func expire() {
        guard pending != nil else { return }
        clear()
        line = nil
    }

    private func clear() {
        generation += 1
        inQuietWindow = false
        pending = nil
        shown = nil
    }
}
