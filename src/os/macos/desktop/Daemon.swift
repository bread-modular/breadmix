import Foundation

@MainActor
final class Daemon {
    enum State: Equatable { case stopped, starting, running, stopping }

    private(set) var state = State.stopped {
        didSet { onChange?() }
    }
    private(set) var error: String?
    var onChange: (() -> Void)?
    private(set) var webURL: URL?
    let logURL: URL

    private let bundle: Bundle
    private let dataDirectory: URL
    private var child: Process?
    private var startupDeadline: DispatchWorkItem?

    init(bundle: Bundle, dataDirectory: URL) {
        self.bundle = bundle
        self.dataDirectory = dataDirectory
        logURL = dataDirectory.appendingPathComponent("breadmixd.log")
    }

    func start(backend: String = "coreaudio", port: UInt16 = 8686) {
        guard state == .stopped else { return }
        error = nil
        do {
            let fm = FileManager.default
            guard let daemonURL = bundle.url(forAuxiliaryExecutable: "breadmixd"),
                  let web = bundle.resourceURL?.appendingPathComponent("web"),
                  fm.isReadableFile(atPath: web.appendingPathComponent("index.html").path) else {
                throw CocoaError(.fileNoSuchFile, userInfo: [NSLocalizedDescriptionKey:
                    "The bundled engine or web files are missing. Reinstall BreadMix."])
            }
            try fm.createDirectory(at: dataDirectory, withIntermediateDirectories: true)
            try Data().write(to: logURL, options: .atomic)
            let log = try FileHandle(forWritingTo: logURL)
            defer { try? log.close() }
            let ready = Pipe()
            let process = Process()
            process.executableURL = daemonURL
            process.currentDirectoryURL = dataDirectory
            process.arguments = ["--backend", backend, "--bind", "127.0.0.1", "--port", String(port),
                                 "--web", web.path, "--print-ready"]
            var environment = ProcessInfo.processInfo.environment
            environment["XDG_CONFIG_HOME"] = dataDirectory.path
            process.environment = environment
            process.standardInput = FileHandle.nullDevice
            process.standardOutput = ready
            process.standardError = log
            process.terminationHandler = { [weak self] process in
                DispatchQueue.main.async { self?.didExit(process, port: port) }
            }
            try process.run()
            child = process
            state = .starting

            DispatchQueue.global(qos: .utility).async { [weak self] in
                defer { try? ready.fileHandleForReading.close() }
                var line = Data()
                while line.count < 32 {
                    let chunk = ready.fileHandleForReading.availableData
                    if chunk.isEmpty { return }
                    line.append(chunk)
                    if line.contains(0x0a) { break }
                }
                guard let reply = String(data: line, encoding: .utf8),
                      reply.hasPrefix("ready "), reply.hasSuffix("\n"),
                      let actualPort = UInt16(reply.dropFirst(6).dropLast()), actualPort != 0,
                      port == 0 || actualPort == port else { return }
                DispatchQueue.main.async { self?.didStart(process, port: actualPort) }
            }
            // CoreAudio can spend up to 30 seconds waiting for microphone consent.
            let timeout = DispatchWorkItem { [weak self, weak process] in
                guard let self, let process, self.child === process, self.state == .starting else { return }
                self.error = "BreadMix did not start in time. See breadmixd.log for details."
                self.stop()
            }
            startupDeadline = timeout
            DispatchQueue.main.asyncAfter(deadline: .now() + 45, execute: timeout)
        } catch {
            self.error = "Could not start BreadMix: \(error.localizedDescription)"
            onChange?()
        }
    }

    func stop() {
        guard let child, state != .stopping else { return }
        cancelDeadline()
        webURL = nil
        state = .stopping
        // Let the daemon flush and close sessions. Do not use a forced kill.
        if child.isRunning { child.terminate() }
    }

    private func didStart(_ process: Process, port: UInt16) {
        guard child === process, state == .starting, process.isRunning else { return }
        cancelDeadline()
        webURL = URL(string: "http://127.0.0.1:\(port)/")
        state = .running
    }

    private func didExit(_ process: Process, port: UInt16) {
        guard child === process else { return }
        cancelDeadline()
        if state == .starting {
            error = "BreadMix could not start. If port \(port) is already in use, stop the other server. See breadmixd.log."
        } else if state == .running {
            error = "BreadMix stopped unexpectedly (\(process.terminationStatus)). See breadmixd.log."
        } else if error == nil, process.terminationReason == .exit, process.terminationStatus != 0 {
            error = "BreadMix reported an error while stopping. See breadmixd.log."
        }
        child = nil
        webURL = nil
        state = .stopped
    }

    private func cancelDeadline() {
        startupDeadline?.cancel()
        startupDeadline = nil
    }
}
