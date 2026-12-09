import Foundation

@main
@MainActor
struct Smoke {
    static func require(_ condition: Bool, _ message: String) throws {
        if !condition { throw CocoaError(.fileReadUnknown, userInfo: [NSLocalizedDescriptionKey: message]) }
    }

    static func waitFor(_ state: Daemon.State, in daemon: Daemon) async throws {
        for _ in 0..<180 {
            if daemon.state == state { return }
            if state == .running && daemon.state == .stopped { break }
            try await Task.sleep(nanoseconds: 50_000_000)
        }
        try require(false, "Expected \(state), got \(daemon.state): \(daemon.error ?? "no error")")
    }

    static func checkPage(_ url: URL) async throws {
        let (page, response) = try await URLSession.shared.data(from: url)
        try require((response as? HTTPURLResponse)?.statusCode == 200 &&
                    String(decoding: page, as: UTF8.self).contains("<title>BreadMix"), "Missing packaged page")
        let (script, jsResponse) = try await URLSession.shared.data(from: url.appendingPathComponent("js/main.js"))
        try require(!script.isEmpty && (jsResponse as? HTTPURLResponse)?.statusCode == 200, "Missing packaged JavaScript")
    }

    static func main() async throws {
        let folder = URL(fileURLWithPath: CommandLine.arguments[1], isDirectory: true)
        let bundle = Bundle(url: folder.appendingPathComponent("Moved BreadMix.app"))!
        let daemon = Daemon(bundle: bundle, dataDirectory: folder.appendingPathComponent("App Data"))
        let competing = Daemon(bundle: bundle, dataDirectory: folder.appendingPathComponent("Other App Data"))
        defer { daemon.stop(); competing.stop() }
        try require(daemon.state == .stopped && daemon.webURL == nil, "UI available before Start")
        daemon.start(backend: "dummy", port: 0)
        try await waitFor(.running, in: daemon)
        guard let url = daemon.webURL, let port = url.port else {
            throw CocoaError(.fileReadUnknown, userInfo: [NSLocalizedDescriptionKey: "No URL after readiness"])
        }
        try await checkPage(url)

        competing.start(backend: "dummy", port: UInt16(port))
        try await waitFor(.stopped, in: competing)
        try require(competing.error != nil && competing.webURL == nil, "Opened UI for an already occupied port")
        try await checkPage(url) // The failed launch must not affect the existing server.

        daemon.stop()
        try require(daemon.webURL == nil, "UI available during Stop")
        try await waitFor(.stopped, in: daemon)
        let log = try String(contentsOf: daemon.logURL, encoding: .utf8)
        try require(log.contains("ran ") && daemon.error == nil, "No graceful shutdown report")

        daemon.start(backend: "dummy", port: UInt16(port))
        try await waitFor(.running, in: daemon)
        try require(daemon.webURL == url, "Restart did not reuse the same port")
        try await checkPage(url)
        daemon.stop()
        try await waitFor(.stopped, in: daemon)
        print("macOS app smoke: relocated bundle, UI assets, port conflict, graceful Stop and restart passed")
    }
}
