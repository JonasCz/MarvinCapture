// Pinnacle Studio 500-USB open driver
// Copyright (C) 2026 Jonas Cz.
//
// This program is free software: you can redistribute it and/or modify it
// under the terms of the GNU Affero General Public License as published by
// the Free Software Foundation, either version 3 of the License, or (at your
// option) any later version.
//
// This program is distributed in the hope that it will be useful, but WITHOUT
// ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
// FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License
// for more details.
//
// You should have received a copy of the GNU Affero General Public License
// along with this program. If not, see <https://www.gnu.org/licenses/>.

import AppKit

/// Window-modal alerts (NSAlert sheets), one at a time. Port of ShowDialogAsync: Windows allows one
/// ContentDialog per XamlRoot and brings the window to the front first; a sheet needs the same two
/// rules (a second sheet on a window that already has one would be refused or stacked wrongly).
@MainActor
final class Alerts {
    static let shared = Alerts()

    struct Button {
        var title: String
        /// Red "destructive" look (Overwrite, Delete, ...).
        var destructive = false
    }

    private var busy = false
    private var waiters: [CheckedContinuation<Void, Never>] = []

    /// The window sheets attach to. Set by the window controller; falls back to any visible window.
    weak var window: NSWindow?

    /// Shows the alert as a sheet and returns the index of the clicked button. Buttons are in the
    /// usual order (first = right-most / default unless `defaultIndex` says otherwise). Alerts asked
    /// while one is open wait their turn.
    func ask(title: String, message: String, buttons: [Button], defaultIndex: Int = 0,
             bringForward: Bool = true) async -> Int {
        await askSuppressible(title: title, message: message, buttons: buttons, defaultIndex: defaultIndex,
                              bringForward: bringForward, suppressionTitle: nil).index
    }

    /// Like `ask`, with a "don't ask again" style checkbox when `suppressionTitle` is given;
    /// `suppressed` is its state when the alert closed.
    func askSuppressible(title: String, message: String, buttons: [Button], defaultIndex: Int = 0,
                         bringForward: Bool = true, suppressionTitle: String?) async -> (index: Int, suppressed: Bool) {
        await acquire()
        defer { release() }
        if bringForward { bringToFront() }

        let alert = NSAlert()
        if let t = suppressionTitle {
            alert.showsSuppressionButton = true
            alert.suppressionButton?.title = t
        }
        func result(_ r: NSApplication.ModalResponse) -> (index: Int, suppressed: Bool) {
            (max(0, r.rawValue - NSApplication.ModalResponse.alertFirstButtonReturn.rawValue),
             alert.suppressionButton?.state == .on)
        }
        alert.alertStyle = .warning
        alert.messageText = title
        alert.informativeText = message
        for b in buttons {
            let nb = alert.addButton(withTitle: b.title)
            nb.hasDestructiveAction = b.destructive
        }
        // Return = the default button, Escape = the last one ("Cancel", "Keep capturing", ...).
        for (i, nb) in alert.buttons.enumerated() {
            nb.keyEquivalent = i == defaultIndex ? "\r" : (i == buttons.count - 1 && buttons.count > 1 ? "\u{1b}" : "")
        }
        // Hidden app / no visible window: the sheet waits on the main window and shows when it comes back
        // (a modal panel here could not be answered by a user who sees nothing).
        guard let host = targetWindow ?? window else {
            return result(alert.runModal())
        }
        return result(await alert.beginSheetModal(for: host))
    }

    /// An information alert with a single OK. `bringForward: false` leaves the app in the background
    /// (the Dock bounce calls the user back) instead of taking the focus.
    func notify(title: String, message: String, bringForward: Bool = true) async {
        _ = await ask(title: title, message: message, buttons: [Button(title: "OK")], bringForward: bringForward)
    }

    /// An abnormal capture end: OK, and "Show in Finder" when the capture saved a file.
    func captureStopped(title: String, message: String, savedFile: String, bringForward: Bool = true) async {
        guard !savedFile.isEmpty else {
            await notify(title: title, message: message, bringForward: bringForward)
            return
        }
        let choice = await ask(title: title, message: message,
                               buttons: [Button(title: "Show in Finder"), Button(title: "OK")], bringForward: bringForward)
        if choice == 0 { WindowModel.showInFinder(savedFile) }
    }

    /// An alert with a one-line text field under the message: returns the text when the first
    /// button (the default) is clicked, nil for the other. `maxLength` limits the typed characters;
    /// line breaks are not accepted. `reset` adds an undo button right of the field that puts
    /// `reset.text` into it, with `reset.help` as its tooltip. Used by "Relabel Device…".
    func askText(title: String, message: String, text: String, placeholder: String, maxLength: Int,
                 reset: (text: String, help: String)? = nil, buttons: [Button]) async -> String? {
        await acquire()
        defer { release() }
        bringToFront()

        let alert = NSAlert()
        alert.alertStyle = .informational
        alert.messageText = title
        alert.informativeText = message
        for b in buttons { alert.addButton(withTitle: b.title) }
        for (i, nb) in alert.buttons.enumerated() {
            nb.keyEquivalent = i == 0 ? "\r" : (i == buttons.count - 1 && buttons.count > 1 ? "\u{1b}" : "")
        }
        let field = NSTextField(frame: NSRect(x: 0, y: 0, width: 300, height: 24))
        field.stringValue = text
        field.placeholderString = placeholder
        field.formatter = SingleLineLimitFormatter(maxLength: maxLength)
        field.usesSingleLineMode = true
        field.lineBreakMode = .byTruncatingTail
        field.cell?.isScrollable = true
        field.setAccessibilityLabel("Device label")
        var resetTarget: ClosureTarget?
        if let reset {
            let target = ClosureTarget {
                field.stringValue = reset.text
                field.window?.makeFirstResponder(field)
                field.selectText(nil)
            }
            resetTarget = target
            let image = NSImage(systemSymbolName: "arrow.uturn.backward", accessibilityDescription: reset.help)
                ?? NSImage(size: NSSize(width: 16, height: 16))
            let button = NSButton(image: image, target: target, action: #selector(ClosureTarget.fire(_:)))
            button.bezelStyle = .rounded
            button.toolTip = reset.help
            button.setAccessibilityLabel(reset.help)
            let row = NSStackView(views: [field, button])
            row.orientation = .horizontal
            row.spacing = 6
            row.alignment = .centerY
            field.translatesAutoresizingMaskIntoConstraints = false
            field.widthAnchor.constraint(equalToConstant: 300).isActive = true
            row.frame = NSRect(x: 0, y: 0, width: 300 + 6 + button.fittingSize.width,
                               height: max(24, button.fittingSize.height))
            alert.accessoryView = row
        } else {
            alert.accessoryView = field
        }
        alert.layout()
        alert.window.initialFirstResponder = field

        let r: NSApplication.ModalResponse
        if let host = targetWindow ?? window {
            // Select the text once the sheet is up, so typing replaces it.
            DispatchQueue.main.async { field.selectText(nil) }
            r = await alert.beginSheetModal(for: host)
        } else {
            r = alert.runModal()
        }
        withExtendedLifetime(resetTarget) {}   // NSButton holds its target weakly
        return r == .alertFirstButtonReturn ? field.stringValue : nil
    }

    // MARK: serialisation

    private func acquire() async {
        if !busy { busy = true; return }
        await withCheckedContinuation { waiters.append($0) }   // busy stays true: ownership is handed over
    }

    private func release() {
        if waiters.isEmpty { busy = false } else { waiters.removeFirst().resume() }
    }

    // MARK: window

    private var targetWindow: NSWindow? {
        if let w = window, w.isVisible || w.isMiniaturized { return w }
        return NSApp.windows.first { $0.isVisible && $0.canBecomeMain }
    }

    /// A capture started from the Dock menu can reach a dialog while the window is behind others or
    /// minimised: show the window before the sheet.
    private func bringToFront() {
        if NSApp.isHidden { NSApp.unhide(nil) }   // Dock "Quit" on a hidden app: the question must be seen
        guard let w = targetWindow else { return }
        if w.isMiniaturized { w.deminiaturize(nil) }
        if !NSApp.isActive { NSApp.activate() }
        if !w.isKeyWindow { w.makeKeyAndOrderFront(nil) }
    }
}

/// Keeps a text field to one line of at most `maxLength` characters (the core cleans the text
/// again before storing it).
private final class SingleLineLimitFormatter: Formatter {
    let maxLength: Int
    init(maxLength: Int) { self.maxLength = maxLength; super.init() }
    required init?(coder: NSCoder) { maxLength = 0; super.init(coder: coder) }

    override func string(for obj: Any?) -> String? { obj as? String }
    override func getObjectValue(_ obj: AutoreleasingUnsafeMutablePointer<AnyObject?>?, for string: String,
                                 errorDescription error: AutoreleasingUnsafeMutablePointer<NSString?>?) -> Bool {
        obj?.pointee = string as NSString
        return true
    }
    override func isPartialStringValid(_ partial: String, newEditingString: AutoreleasingUnsafeMutablePointer<NSString?>?,
                                       errorDescription error: AutoreleasingUnsafeMutablePointer<NSString?>?) -> Bool {
        partial.count <= maxLength && !partial.contains(where: \.isNewline)
    }
}

/// A target / action pair for a button that runs a closure.
private final class ClosureTarget: NSObject {
    let action: () -> Void
    init(_ action: @escaping () -> Void) { self.action = action }
    @objc func fire(_ sender: Any?) { action() }
}
