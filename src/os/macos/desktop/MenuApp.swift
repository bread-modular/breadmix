import AppKit

@main
@MainActor
final class MenuApp: NSObject, NSApplicationDelegate {
    private let statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
    private let menu = NSMenu()
    private let status = NSMenuItem(title: "Stopped", action: nil, keyEquivalent: "")
    private let startStop = NSMenuItem(title: "Start", action: #selector(toggleDaemon), keyEquivalent: "")
    private let openUI = NSMenuItem(title: "Open UI", action: #selector(openBrowser), keyEquivalent: "")
    private let openLog = NSMenuItem(title: "Show Engine Log", action: #selector(revealLog), keyEquivalent: "")
    private let daemon = Daemon(bundle: .main, dataDirectory: FileManager.default
        .urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        .appendingPathComponent("BreadMix", isDirectory: true))
    private var quitting = false
    private var shownError: String?

    static func main() {
        let app = NSApplication.shared
        let delegate = MenuApp()
        app.delegate = delegate
        app.run()
        withExtendedLifetime(delegate) {}
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        let icon = Bundle.main.url(forResource: "StatusIcon", withExtension: "png")
            .flatMap { NSImage(contentsOf: $0) }
        icon?.size = NSSize(width: 18, height: 18)
        icon?.isTemplate = true
        statusItem.button?.image = icon
        if icon == nil { statusItem.button?.title = "BM" }
        statusItem.button?.setAccessibilityLabel("BreadMix")
        menu.autoenablesItems = false
        status.isEnabled = false
        let quit = NSMenuItem(title: "Quit BreadMix", action: #selector(quitApp), keyEquivalent: "q")
        for item in [startStop, openUI, openLog, quit] { item.target = self }
        for item in [status, .separator(), startStop, openUI, .separator(), openLog, quit] {
            menu.addItem(item)
        }
        statusItem.menu = menu
        daemon.onChange = { [weak self] in self?.refresh() }
        refresh()
        daemon.start()
    }

    private func refresh() {
        switch daemon.state {
        case .stopped: status.title = daemon.error == nil ? "Stopped" : "Stopped with an error"
        case .starting: status.title = "Starting…"
        case .running: status.title = "Running"
        case .stopping: status.title = "Stopping…"
        }
        statusItem.button?.toolTip = "BreadMix — \(status.title)"
        startStop.title = daemon.state == .stopped ? "Start" : "Stop"
        startStop.isEnabled = daemon.state != .stopping && !quitting
        openUI.isEnabled = daemon.webURL != nil && !quitting
        openLog.isEnabled = FileManager.default.fileExists(atPath: daemon.logURL.path)
        if quitting {
            if daemon.state == .stopped { NSApp.reply(toApplicationShouldTerminate: true) }
        } else if let error = daemon.error, error != shownError {
            shownError = error
            showAlert(error)
        }
    }

    @objc private func toggleDaemon() {
        if daemon.state == .stopped {
            shownError = nil
            daemon.start()
        } else {
            daemon.stop()
        }
    }

    @objc private func openBrowser() {
        if let url = daemon.webURL, !NSWorkspace.shared.open(url) {
            showAlert("Could not open the default browser. Open \(url.absoluteString) in your browser.")
        }
    }

    @objc private func revealLog() {
        NSWorkspace.shared.activateFileViewerSelecting([daemon.logURL])
    }

    @objc private func quitApp() { NSApp.terminate(nil) }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        guard daemon.state != .stopped else { return .terminateNow }
        quitting = true
        daemon.stop()
        return .terminateLater
    }

    private func showAlert(_ message: String) {
        let alert = NSAlert()
        alert.messageText = "BreadMix"
        alert.informativeText = message
        alert.alertStyle = .warning
        if #available(macOS 14.0, *) { NSApp.activate() } else { NSApp.activate(ignoringOtherApps: true) }
        alert.runModal()
    }
}
