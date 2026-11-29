import Foundation
import UIKit

/// A firmware image the app can send to a jelly: the .bin from a release and its signature
/// (tools/ota/ota_sign.py), for one build variant.
struct FirmwareImage: Identifiable, Equatable {
    let version: FirmwareVersion
    let variant: String          // "default", "ring39-GRB-tRGB", "ring94-GRB-tRGB", ...
    let binURL: URL
    let signature: String        // 128 hex digits
    var id: String { "\(version.text)/\(variant)" }

    /// Release asset names: JellyFloatOS-v1.2.0.bin (default) or JellyFloatOS-v1.2.0-<variant>.bin.
    static func parse(fileName: String) -> (version: String, variant: String)? {
        guard fileName.hasPrefix("JellyFloatOS-"), fileName.hasSuffix(".bin") else { return nil }
        var rest = String(fileName.dropFirst("JellyFloatOS-".count).dropLast(".bin".count))
        if rest.hasPrefix("v") { rest.removeFirst() }
        let parts = rest.split(separator: "-", maxSplits: 1).map(String.init)
        guard let version = parts.first, FirmwareVersion(version).isKnown else { return nil }
        return (version, parts.count > 1 ? parts[1] : "default")
    }
}

/// What a jelly says about updates (GET /api/ota.json, firmware 1.2.0 and later).
struct OTAStatus: Decodable, Equatable {
    var capable: Bool
    var running: Int
    var target: Int
    var state: String            // idle, receiving, verifying, failed, rebooting
    var written: Int
    var size: Int
    var busy: Bool
    var error: String
    var version: String
    var variant: String
    /// The image runs on trial and has not confirmed itself yet; missing before it was added.
    var trial: Bool?
}

/// Progress of one jelly's update, for the Jellies tab.
struct UpdateProgress: Equatable {
    enum Phase: Equatable {
        case checking, sending, verifying, restarting, done, failed(String)
        /// Sent and restarted, but the jelly has not been seen running the new image yet.
        case unconfirmed
    }
    var phase: Phase
    var fraction: Double = 0

    var isActive: Bool {
        switch phase {
        case .checking, .sending, .verifying, .restarting: return true
        default: return false
        }
    }
}

/// Downloads signed firmware from the newest GitHub release (while the phone has internet)
/// and sends it to jellies over the jelly network, 4 KB at a time. A jelly writes it into its
/// spare partition and only boots it once it is complete and the signature matches; a broken
/// connection leaves it on its old firmware, and the next attempt resumes where it stopped.
@MainActor
final class FirmwareUpdates: ObservableObject {
    @Published private(set) var images: [FirmwareImage] = []
    @Published private(set) var downloadStatus: String?
    @Published private(set) var downloading = false
    @Published private(set) var jellyInfo: [String: OTAStatus] = [:]   // by jelly id
    @Published private(set) var notCapable: Set<String> = []          // answered, but cannot update over the air
    @Published private(set) var progress: [String: UpdateProgress] = [:]

    static let releasesAPI = URL(string: "https://api.github.com/repos/MacBachi/Jellyfish/releases/latest")!
    private let chunkSize = 4096

    private var storeDir: URL {
        let base = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        return base.appendingPathComponent("Firmware", isDirectory: true)
    }
    /// Images copied into the app's Documents folder (Finder file sharing) count as well.
    private var documentsDir: URL { FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0] }

    private let session: URLSession = {
        let c = URLSessionConfiguration.ephemeral
        c.timeoutIntervalForRequest = 6
        c.waitsForConnectivity = false
        return URLSession(configuration: c)
    }()

    init() { reload() }

    // MARK: images

    func reload() {
        var found: [FirmwareImage] = []
        let fm = FileManager.default
        for dir in [storeDir, documentsDir] {
            guard let files = try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: nil) else { continue }
            for url in files where url.pathExtension == "bin" {
                guard let (version, variant) = FirmwareImage.parse(fileName: url.lastPathComponent),
                      let sig = try? String(contentsOf: url.appendingPathExtension("sig"), encoding: .utf8)
                        .trimmingCharacters(in: .whitespacesAndNewlines),
                      sig.count == 128, sig.allSatisfy(\.isHexDigit) else { continue }
                found.append(FirmwareImage(version: FirmwareVersion(version), variant: variant, binURL: url, signature: sig))
            }
        }
        images = found.sorted { $0.version > $1.version }
    }

    /// The newest image for a variant, if the app has one.
    func image(for variant: String) -> FirmwareImage? { images.first { $0.variant == variant } }

    var newestVersion: FirmwareVersion? { images.first?.version }

    /// Fetch the newest release's signed images. Needs internet, so not on the jelly network.
    func downloadLatest() async {
        guard !downloading else { return }
        downloading = true
        downloadStatus = String(localized: "Asking GitHub…")
        defer { downloading = false }
        do {
            struct Release: Decodable {
                struct Asset: Decodable { let name: String; let browser_download_url: URL }
                let tag_name: String
                let assets: [Asset]
            }
            var req = URLRequest(url: Self.releasesAPI)
            req.setValue("application/vnd.github+json", forHTTPHeaderField: "Accept")
            req.timeoutInterval = 20
            let (data, _) = try await URLSession.shared.data(for: req)
            let release = try JSONDecoder().decode(Release.self, from: data)
            // Only names the app understands; they also become file names on this phone.
            let bins = release.assets.filter { FirmwareImage.parse(fileName: $0.name) != nil }
            let sigs = Dictionary(release.assets.filter { $0.name.hasSuffix(".bin.sig") }.map { ($0.name, $0) }, uniquingKeysWith: { a, _ in a })
            let signed = bins.filter { sigs[$0.name + ".sig"] != nil }
            guard !signed.isEmpty else {
                downloadStatus = bins.isEmpty
                    ? String(localized: "Release \(release.tag_name) has no firmware for updates over the air.")
                    : String(localized: "Release \(release.tag_name) is not signed yet.")
                return
            }
            try FileManager.default.createDirectory(at: storeDir, withIntermediateDirectories: true)
            for (i, asset) in signed.enumerated() {
                downloadStatus = String(localized: "Downloading \(release.tag_name): \(i + 1) of \(signed.count)")
                guard let sigAsset = sigs[asset.name + ".sig"] else { continue }
                let (bin, binResponse) = try await URLSession.shared.data(from: asset.browser_download_url)
                let (sig, sigResponse) = try await URLSession.shared.data(from: sigAsset.browser_download_url)
                let sigText = String(decoding: sig, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
                guard (binResponse as? HTTPURLResponse)?.statusCode == 200, (sigResponse as? HTTPURLResponse)?.statusCode == 200,
                      sigText.count == 128, sigText.allSatisfy(\.isHexDigit), !bin.isEmpty else { throw URLError(.badServerResponse) }
                try bin.write(to: storeDir.appendingPathComponent(asset.name), options: .atomic)
                try sig.write(to: storeDir.appendingPathComponent(asset.name + ".sig"), options: .atomic)
            }
            reload()
            downloadStatus = String(localized: "Firmware \(release.tag_name) is on this phone.")
        } catch {
            downloadStatus = String(localized: "Download failed. Is the phone on the internet?")
        }
    }

    // MARK: jellies

    /// Ask every jelly at once; an unreachable one must not hold up the others.
    func checkAll(_ jellies: [RosterEntry]) async {
        await withTaskGroup(of: Void.self) { group in
            for j in jellies { group.addTask { await self.check(j) } }
        }
    }

    /// Ask a jelly whether and how it can be updated. Firmware before 1.2.0 has no answer.
    /// Only a real answer changes what the row shows: a jelly that is busy or briefly out of
    /// reach, or a check cut short by leaving the tab, keeps what was known before.
    func check(_ jelly: RosterEntry) async {
        guard RosterEntry.isValidIPv4(jelly.ip), jelly.role != .app else { return }
        if progress[jelly.id]?.isActive == true { return } // the update is asking already
        do {
            try await confirmIdentity(jelly.ip, jelly.id)
            let s = try await status(of: jelly.ip)
            jellyInfo[jelly.id] = s
            // Back after an update the app could not follow to the end: the row's version
            // chip says what it runs now.
            if progress[jelly.id]?.phase == .unconfirmed, s.trial != true, s.state == "idle" { progress[jelly.id] = nil }
            if s.capable { notCapable.remove(jelly.id) } else { notCapable.insert(jelly.id) }
        } catch UpdateError.noUpdateSupport {
            jellyInfo[jelly.id] = nil
            notCapable.insert(jelly.id)
        } catch {
            // No answer, someone else at that address, or cancelled: nothing learned.
        }
    }

    /// Send `image` to a jelly. `locate` gives the jelly's current address from the roster: a
    /// jelly that restarts can come back at another one (the AP role moves when the AP restarts).
    func update(_ jelly: RosterEntry, with image: FirmwareImage, locate: @escaping () -> String?) async {
        let id = jelly.id
        if progress[id]?.isActive == true { return } // a second tap while one is running
        progress[id] = UpdateProgress(phase: .checking)
        holdAwake()
        defer { releaseAwake() }
        let resumeKey = "ota.started.\(id)"
        do {
            guard let ip = [locate(), jelly.ip].compactMap({ $0 }).first(where: RosterEntry.isValidIPv4) else {
                throw UpdateError.message(String(localized: "The jelly's address is unknown. Tap roll call and try again."))
            }
            let data = try Data(contentsOf: image.binURL)
            try await confirmIdentity(ip, id)
            var s = try await status(of: ip)
            guard s.capable else { throw UpdateError.message(String(localized: "This jelly needs one update over USB first.")) }
            guard s.variant == image.variant else {
                throw UpdateError.message(String(localized: "This jelly is a \(s.variant) build; the image is \(image.variant)."))
            }
            let runningBefore = s.running
            // Carry on where an interrupted transfer of this very image stopped, or start afresh.
            // The size alone is not enough: another image of the same size would only fail the
            // signature check at the very end.
            var offset = 0
            if s.state == "receiving" && s.size == data.count && s.written > 0
                && UserDefaults.standard.string(forKey: resumeKey) == image.signature {
                offset = s.written
            } else {
                s = try await post(ip, "/api/ota/begin", body: Data("\(data.count) \(image.signature)".utf8))
                guard s.state == "receiving" else { throw UpdateError.message(s.error.isEmpty ? String(localized: "The jelly refused the update.") : s.error) }
                UserDefaults.standard.set(image.signature, forKey: resumeKey)
            }
            var failures = 0
            while offset < data.count {
                try Task.checkCancellation()
                let end = min(offset + chunkSize, data.count)
                var body = Data(count: 4)
                body.withUnsafeMutableBytes { $0.storeBytes(of: UInt32(offset).littleEndian, as: UInt32.self) }
                body.append(data[offset..<end])
                progress[id] = UpdateProgress(phase: .sending, fraction: Double(offset) / Double(data.count))
                do {
                    _ = try await post(ip, "/api/ota/chunk", body: body)
                    s = try await waitUntil(ip) { $0.written >= end || $0.state != "receiving" }
                    try Self.stillReceiving(s)
                    offset = s.written
                    failures = 0
                } catch UpdateError.message(let m) {
                    throw UpdateError.message(m)
                } catch is CancellationError {
                    throw CancellationError()
                } catch {
                    // A dropped packet or a busy jelly: ask where it stands and go on from there.
                    failures += 1
                    if failures > 8 { throw UpdateError.message(String(localized: "Lost the connection to the jelly. Try again; it resumes.")) }
                    try? await Task.sleep(nanoseconds: 500_000_000)
                    if let now = try? await status(of: ip) { try Self.stillReceiving(now); offset = now.written }
                }
            }

            // Finish: the jelly checks the signature (its main loop stalls for a moment, so
            // requests may go unanswered), says "rebooting", and restarts 0.8 s later. A lost
            // answer is no failure: silence after the finish means it is restarting.
            progress[id] = UpdateProgress(phase: .verifying, fraction: 1)
            let finishedAt = Date()
            _ = try? await post(ip, "/api/ota/finish", body: Data())
            var restarting = false
            var sawVerifying = false
            while Date().timeIntervalSince(finishedAt) < 25 {
                try Task.checkCancellation()
                if let now = try? await status(of: ip) {
                    if now.state == "failed" { throw UpdateError.message(now.error.isEmpty ? String(localized: "The jelly refused the image.") : now.error) }
                    if now.state == "rebooting" || now.running != runningBefore { restarting = true; break }
                    if now.state == "verifying" { sawVerifying = true }
                    if now.state == "receiving" && now.written >= data.count && Date().timeIntervalSince(finishedAt) > 2 {
                        _ = try? await post(ip, "/api/ota/finish", body: Data()) // the finish got lost
                    }
                    if now.state == "idle" { throw UpdateError.message(String(localized: "The jelly dropped the update. Try again.")) }
                } else if sawVerifying || Date().timeIntervalSince(finishedAt) > 8 {
                    // Silence once the check has begun, or for long: it is restarting. One
                    // lost poll alone proves nothing.
                    restarting = true
                    break
                }
                try await Task.sleep(nanoseconds: 200_000_000)
            }
            guard restarting else { throw UpdateError.message(String(localized: "The jelly did not confirm the update. Try again; it resumes.")) }

            // Wait until the jelly runs the new image and has confirmed it (it leaves its trial
            // run once its LEDs and radio work; if it hangs, the old image comes back). The AP
            // role may move meanwhile, so look it up again and make sure it is the same jelly.
            progress[id] = UpdateProgress(phase: .restarting, fraction: 1)
            try await Task.sleep(nanoseconds: 3_000_000_000)
            let restartedAt = Date()
            while Date().timeIntervalSince(restartedAt) < 150 {
                try Task.checkCancellation()
                var addresses = [ip]
                if let now = locate(), RosterEntry.isValidIPv4(now), now != ip { addresses.insert(now, at: 0) }
                for address in addresses {
                    guard (try? await confirmIdentity(address, id)) != nil, let now = try? await status(of: address) else { continue }
                    if now.running != runningBefore && now.trial == true && !now.error.isEmpty {
                        // It runs, but could not confirm itself: it may fall back on the next restart.
                        throw UpdateError.message(now.error)
                    }
                    if now.running != runningBefore && now.trial != true && now.state != "rebooting" {
                        UserDefaults.standard.removeObject(forKey: resumeKey)
                        jellyInfo[id] = now
                        progress[id] = UpdateProgress(phase: .done, fraction: 1)
                        return
                    }
                    if now.running == runningBefore {
                        switch now.state {
                        case "failed":
                            // It never restarted: the check failed after all.
                            throw UpdateError.message(now.error.isEmpty ? String(localized: "The jelly refused the image.") : now.error)
                        case "receiving" where now.written >= data.count:
                            _ = try? await post(address, "/api/ota/finish", body: Data()) // the finish got lost
                        case "idle":
                            UserDefaults.standard.removeObject(forKey: resumeKey)
                            throw UpdateError.message(String(localized: "The new firmware did not start; the jelly went back to its old one."))
                        default:
                            break // verifying or about to restart
                        }
                    }
                }
                try await Task.sleep(nanoseconds: 1_000_000_000)
            }
            progress[id] = UpdateProgress(phase: .unconfirmed, fraction: 1)
        } catch UpdateError.message(let m) {
            progress[id] = UpdateProgress(phase: .failed(m))
        } catch is CancellationError {
            progress[id] = UpdateProgress(phase: .failed(String(localized: "Stopped. Try again; it resumes.")))
        } catch UpdateError.otherJelly {
            progress[id] = UpdateProgress(phase: .failed(String(localized: "Another jelly answers at this address now. Tap roll call and try again.")))
        } catch UpdateError.noUpdateSupport {
            progress[id] = UpdateProgress(phase: .failed(String(localized: "This jelly needs one update over USB first.")))
        } catch {
            progress[id] = UpdateProgress(phase: .failed(String(localized: "The jelly did not answer.")))
        }
    }

    private static func stillReceiving(_ s: OTAStatus) throws {
        switch s.state {
        case "receiving": return
        case "failed": throw UpdateError.message(s.error.isEmpty ? String(localized: "The jelly stopped the update.") : s.error)
        default: throw UpdateError.message(String(localized: "The jelly restarted during the transfer. Try again."))
        }
    }

    // MARK: keeping the phone awake

    private var awakeCount = 0
    private var backgroundTask: UIBackgroundTaskIdentifier = .invalid

    /// While an update runs the screen must not lock (that suspends the app and cuts the
    /// transfer), and leaving the app briefly should not stop it either.
    private func holdAwake() {
        awakeCount += 1
        UIApplication.shared.isIdleTimerDisabled = true
        guard backgroundTask == .invalid else { return }
        var task: UIBackgroundTaskIdentifier = .invalid
        task = UIApplication.shared.beginBackgroundTask(withName: "Firmware update") { [weak self] in
            // Out of background time: the transfer stops and resumes on the next try.
            UIApplication.shared.endBackgroundTask(task)
            Task { @MainActor in if self?.backgroundTask == task { self?.backgroundTask = .invalid } }
        }
        backgroundTask = task
    }

    private func releaseAwake() {
        awakeCount = max(awakeCount - 1, 0)
        guard awakeCount == 0 else { return }
        UIApplication.shared.isIdleTimerDisabled = false
        if backgroundTask != .invalid { UIApplication.shared.endBackgroundTask(backgroundTask); backgroundTask = .invalid }
    }

    // MARK: HTTP

    private enum UpdateError: Error {
        case message(String)
        /// The jelly answered, but has no update endpoint (firmware before 1.2.0).
        case noUpdateSupport
        /// A different jelly answers at this address.
        case otherJelly
    }

    private func url(_ ip: String, _ path: String) throws -> URL {
        guard RosterEntry.isValidIPv4(ip), let u = URL(string: "http://\(ip)\(path)") else { throw URLError(.badURL) }
        return u
    }

    /// The jelly at `ip` is the one we mean: its status page starts with {"id":"<id>". Firmware
    /// from before 1.1.0 has no such page, and no updates over the air either.
    private func confirmIdentity(_ ip: String, _ id: String) async throws {
        let (data, response) = try await session.data(from: try url(ip, "/api/state.json"))
        let code = (response as? HTTPURLResponse)?.statusCode ?? 0
        if code == 404 { throw UpdateError.noUpdateSupport }
        guard code == 200 else { throw URLError(.badServerResponse) }
        // Only the first field is needed; reading it by hand also copes with a page whose
        // later fields are not valid JSON.
        let head = String(decoding: data.prefix(64), as: UTF8.self)
        guard let r = head.range(of: "\"id\":\"") else { throw URLError(.cannotParseResponse) }
        let rest = head[r.upperBound...]
        guard let q = rest.firstIndex(of: "\"") else { throw URLError(.cannotParseResponse) }
        if rest[..<q] != Substring(id) { throw UpdateError.otherJelly }
    }

    private func status(of ip: String) async throws -> OTAStatus {
        let (data, response) = try await session.data(from: try url(ip, "/api/ota.json"))
        let code = (response as? HTTPURLResponse)?.statusCode ?? 0
        if code == 404, try await lacksUpdateSupport(ip) { throw UpdateError.noUpdateSupport }
        guard code == 200 else { throw URLError(.badServerResponse) }
        // A garbled answer is a bad moment, not proof of old firmware.
        do { return try JSONDecoder().decode(OTAStatus.self, from: data) } catch { throw URLError(.cannotParseResponse) }
    }

    /// The jelly's web server also answers 404 when it is briefly short of memory; only firmware
    /// whose status page has no "ota" field (before 1.2.0) really cannot update over the air.
    private func lacksUpdateSupport(_ ip: String) async throws -> Bool {
        let (data, response) = try await session.data(from: try url(ip, "/api/state.json"))
        let code = (response as? HTTPURLResponse)?.statusCode ?? 0
        if code == 404 { return true }
        guard code == 200 else { return false }
        return String(decoding: data, as: UTF8.self).range(of: "\"ota\":") == nil
    }

    private func post(_ ip: String, _ path: String, body: Data) async throws -> OTAStatus {
        var req = URLRequest(url: try url(ip, path))
        req.httpMethod = "POST"
        req.setValue("application/octet-stream", forHTTPHeaderField: "Content-Type")
        req.httpBody = body
        let (data, _) = try await session.data(for: req)
        return try JSONDecoder().decode(OTAStatus.self, from: data)
    }

    /// Poll the status until the jelly has caught up (it writes each chunk from its main loop).
    private func waitUntil(_ ip: String, timeout: Double = 5, _ done: (OTAStatus) -> Bool) async throws -> OTAStatus {
        let deadline = Date().addingTimeInterval(timeout)
        var s = try await status(of: ip)
        while !done(s) {
            if Date() > deadline { throw URLError(.timedOut) }
            try await Task.sleep(nanoseconds: 40_000_000)
            s = try await status(of: ip)
        }
        return s
    }
}
