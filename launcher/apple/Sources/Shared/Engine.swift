import Foundation
#if os(iOS)
import UIKit
#endif

enum Engine {
    static var version: String {
        String(cString: obgi_version())
    }

    static func detect(at dir: URL) -> DetectedGame? {
        var info = obgi_game_info()
        let ok = dir.path.withCString { obgi_detect($0, &info) }
        guard ok != 0 else { return nil }
        let id = withUnsafePointer(to: &info.id) { $0.withMemoryRebound(to: CChar.self, capacity: 64) { String(cString: $0) } }
        let name = withUnsafePointer(to: &info.name) { $0.withMemoryRebound(to: CChar.self, capacity: 128) { String(cString: $0) } }
        return DetectedGame(id: id, name: name)
    }

    // Inspect only archive headers; games need not include any Windows executable.
    private static func archiveFormats(at dir: URL) -> [String] {
        guard let files = try? FileManager.default.contentsOfDirectory(at: dir, includingPropertiesForKeys: [.isRegularFileKey]) else { return [] }
        var formats = Set<String>()
        for file in files where file.pathExtension.lowercased() == "arc" {
            guard (try? file.resourceValues(forKeys: [.isRegularFileKey]).isRegularFile) == true,
                  let handle = try? FileHandle(forReadingFrom: file) else { continue }
            let header = try? handle.read(upToCount: 12)
            try? handle.close()
            guard let header, header.count == 12 else { formats.insert("Unknown"); continue }
            switch String(data: header, encoding: .ascii) {
            case "PackFile    ": formats.insert("PackFile")
            case "BURIKO ARC20": formats.insert("BURIKO ARC20")
            default: formats.insert("Unknown")
            }
        }
        return formats.sorted()
    }

    static func probe(at dir: URL) -> ProbeInfo {
        var r = obgi_probe_result()
        _ = dir.path.withCString { obgi_probe($0, &r) }
        let gameID = withUnsafePointer(to: &r.game_id) { $0.withMemoryRebound(to: CChar.self, capacity: 64) { String(cString: $0) } }
        let gameName = withUnsafePointer(to: &r.game_name) { $0.withMemoryRebound(to: CChar.self, capacity: 128) { String(cString: $0) } }
        let missing = withUnsafePointer(to: &r.missing) { $0.withMemoryRebound(to: CChar.self, capacity: 512) { String(cString: $0) } }
        let message = withUnsafePointer(to: &r.message) { $0.withMemoryRebound(to: CChar.self, capacity: 512) { String(cString: $0) } }
        return ProbeInfo(
            ok: r.ok != 0,
            complete: r.complete != 0,
            arcsFound: Int(r.arcs_found),
            archiveFormats: archiveFormats(at: dir),
            hasScPatch: r.has_sc_patch != 0,
            gameID: gameID,
            gameName: gameName,
            missing: missing,
            message: message
        )
    }

    #if os(iOS)
    @MainActor
    static func run(arguments: [String], log: URL) async -> String? {
        guard let scene = UIApplication.shared.connectedScenes
            .compactMap({ $0 as? UIWindowScene })
            .first(where: { $0.activationState == .foregroundActive && $0.windows.contains(where: \.isKeyWindow) }),
              let launcherWindow = scene.windows.first(where: \.isKeyWindow) else {
            return String(localized: "The game could not find the active launcher window.")
        }
        let launchOrientation = scene.interfaceOrientation.rawValue
        let launchBounds = launcherWindow.bounds.size
        let launcherMask = AppDelegate.orientationLock
        AppDelegate.setOrientation(.landscape, in: scene)
        defer {
            launcherWindow.makeKeyAndVisible()
            AppDelegate.setOrientation(launcherMask, in: scene)
        }
        guard await waitForLandscape(in: scene, window: launcherWindow) else {
            return String(localized: "Rotate the device to landscape and try starting the game again.")
        }
        let gameBounds = launcherWindow.bounds.size
        if let file = try? FileHandle(forWritingTo: log) {
            let line = "[input] launcher orientation=\(launchOrientation) size=\(launchBounds.width)x\(launchBounds.height) " +
                "game orientation=\(scene.interfaceOrientation.rawValue) size=\(gameBounds.width)x\(gameBounds.height)\n"
            _ = try? file.seekToEnd()
            try? file.write(contentsOf: Data(line.utf8))
            try? file.close()
        }

        // Exclude the SwiftUI window from hit testing during the synchronous SDL session.
        launcherWindow.isHidden = true
        return runSession(arguments: arguments, log: log, scene: scene)
    }

    @MainActor
    private static func runSession(arguments: [String], log: URL, scene: UIWindowScene) -> String? {
        var argv = ["obgi_run"] + arguments
        if let resPath = Bundle.main.resourcePath {
            argv += ["--resources-dir", resPath]
        }
        argv += ["--log-file", log.path]
        let cStrings = argv.map { strdup($0) }
        defer { cStrings.forEach { free($0) } }
        var ptrs: [UnsafeMutablePointer<CChar>?] = cStrings
        var errBuf = [CChar](repeating: 0, count: 1024)
        let rc = ptrs.withUnsafeMutableBufferPointer { buf in
            withExtendedLifetime(scene) {
                obgi_run_in_window_scene(Int32(buf.count), buf.baseAddress, &errBuf, errBuf.count,
                                         Unmanaged.passUnretained(scene).toOpaque())
            }
        }
        if rc != 0 {
            let msg = String(cString: errBuf)
            return msg.isEmpty ? "Engine exited with code \(rc)" : msg
        }
        return nil
    }

    @MainActor
    private static func waitForLandscape(in scene: UIWindowScene, window: UIWindow) async -> Bool {
        let clock = ContinuousClock()
        let deadline = clock.now + .seconds(3)
        var settled = false
        while clock.now < deadline && !Task.isCancelled {
            let bounds = window.bounds
            let ready = scene.activationState == .foregroundActive &&
                scene.interfaceOrientation.isLandscape && bounds.width > bounds.height &&
                window.rootViewController?.transitionCoordinator == nil
            if ready && settled { return true }
            settled = ready
            try? await Task.sleep(for: .milliseconds(50))
        }
        return false
    }
    #endif
}
