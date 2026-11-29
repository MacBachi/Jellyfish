import Combine
import Foundation
import SwiftUI

/// The one place the interface talks to: settings, the connection, what the bloom is doing,
/// who is in it, and the virtual jelly's engine.
@MainActor
final class AppModel: ObservableObject {
    enum Connection: Equatable {
        case idle, joiningWiFi, connecting, connected, demo, failed(String)
        /// Was connected, and the bloom has gone quiet or the phone has left its Wi-Fi.
        /// The app keeps saying hello, so this heals by itself when the bloom is back.
        case lost(String)

        var label: String {
            switch self {
            case .idle: return String(localized: "Not connected")
            case .joiningWiFi: return String(localized: "Joining the jelly network")
            case .connecting: return String(localized: "Looking for the bloom")
            case .connected: return String(localized: "In the bloom")
            case .demo: return String(localized: "Demo bloom")
            case .failed(let why): return why
            case .lost(let why): return why
            }
        }
        var isLive: Bool { self == .connected || self == .demo }
    }

    let settings = AppSettings()
    @Published private(set) var connection: Connection = .idle
    @Published private(set) var state = JellyState()
    /// False while the AP runs firmware before 1.2.0, which has no bloom-wide sensitivity.
    @Published private(set) var sensitivitySupported = true
    @Published private(set) var slot = -1
    @Published private(set) var apID: String?
    @Published private(set) var roster: [RosterEntry] = []
    @Published private(set) var linkStatus: LinkStatus = .none
    @Published var showJoinPrompt = false
    /// The join was cancelled: ask whether to stop joining automatically for a while.
    @Published var showJoinDeclined = false
    @Published var joinError: String?
    @Published private(set) var engine: JellyEngine
    /// What the playlist plays right now (or the mode itself); depends on time, so a 1 s timer
    /// refreshes it rather than every redraw.
    @Published private(set) var effectiveMode: JellyMode = .micField

    // Read only by the virtual jelly's frame (pulled 30 times a second by its TimelineView), so
    // not @Published: these change 10 to 20 times a second and would otherwise redraw every view.
    private(set) var audio = AudioLevels()
    private(set) var beatCount = 0
    private(set) var networkTempo: NetworkTempo?
    private(set) var identStartUs: Int64 = 0
    private(set) var lastHeardAt: Date?

    /// Set by a cancelled join, cleared when the app goes to the background. iOS' own join
    /// dialog makes the app inactive and active again; without this, cancelling it would
    /// start the next attempt at once, over and over.
    private var skipAutoJoinUntilBackground = false
    /// The join sheet was answered with a button (not swiped away).
    private var joinPromptHandled = false
    /// "Not now" in the sheet: ask about pausing once the sheet is gone. Presenting the dialog
    /// while the sheet is still sliding away fails silently on iOS 16 and 17.
    private var declineDialogPending = false

    private var timeSync = TimeSync()
    private var transport: JellyTransport?
    private var tickTask: Task<Void, Never>?
    private var pendingBeat = false
    private var connectStartedAt = Date()
    private var lastReconnectAt = Date.distantPast
    /// Back from a short trip to the background: reconnected without asking. If the bloom does
    /// not answer, the phone has left its Wi-Fi meanwhile and the usual join flow takes over.
    private var resumedSilently = false
    private var backgroundedAt: Date?
    private var wasOnNetworkWhenBackgrounded = false
    /// When the current loss of the bloom began, and whether a Wi-Fi rejoin has been tried for
    /// it. A new socket heals a restarted AP; when iOS has dropped the jelly network meanwhile
    /// (it does for a join-once network the AP vanished from), only joining again helps.
    private var lostSince: Date?
    private var rejoinTriedForThisLoss = false

    init() {
        engine = JellyEngine(layout: JellyLayout(ringLEDs: settings.virtualRingLEDs))
        Task { [weak self] in
            while !Task.isCancelled {
                guard let self else { return }
                let m = JellyEngine.effectiveMode(self.state.mode, masterUs: self.masterNowUs)
                if m != self.effectiveMode { self.effectiveMode = m }
                try? await Task.sleep(for: .seconds(1))
            }
        }
    }

    // MARK: lifecycle

    func scenePhaseChanged(_ phase: ScenePhase) {
        switch phase {
        case .active:
            // A Keychain read during prewarming (before the first unlock) comes back empty.
            settings.reloadPasswordIfNeeded()
            let wasOnNetwork = wasOnNetworkWhenBackgrounded, away = backgroundedAt.map { Date().timeIntervalSince($0) }
            wasOnNetworkWhenBackgrounded = false; backgroundedAt = nil
            switch connection {
            case .connected, .demo, .connecting, .joiningWiFi, .lost: return // live, or healing by itself
            default: break
            }
            if settings.demoMode { startDemo(); return }
            // iOS keeps a join-once network for about 15 s after the app leaves the foreground.
            if wasOnNetwork, let away, settings.stayConnectedInBackground || away < 12 {
                startNetwork()
                resumedSilently = true
                return
            }
            autoJoinIfWanted()
        case .background:
            skipAutoJoinUntilBackground = false
            rejoinTriedForThisLoss = false
            showJoinDeclined = false
            declineDialogPending = false
            switch connection {
            case .connected, .connecting, .lost: wasOnNetworkWhenBackgrounded = true
            default: wasOnNetworkWhenBackgrounded = false
            }
            backgroundedAt = Date()
            stop()
        default: break
        }
    }

    private func autoJoinIfWanted() {
        guard settings.joinOnForeground, !settings.autoJoinPaused, !skipAutoJoinUntilBackground,
              connection != .joiningWiFi, !showJoinPrompt, !showJoinDeclined else { return }
        if settings.askBeforeJoining { showJoinPrompt = true } else { Task { await joinAndConnect() } }
    }

    /// Join the configured Wi-Fi (system dialog), then start talking to the AP jelly.
    func joinAndConnect() async {
        guard connection != .joiningWiFi else { return }
        if showJoinPrompt { joinPromptHandled = true }
        showJoinPrompt = false
        joinError = nil
        stop()
        connection = .joiningWiFi
        let outcome = await NetworkJoiner.join(ssid: settings.ssid, password: settings.password, joinOnce: !settings.stayConnectedInBackground)
        guard connection == .joiningWiFi else { return } // stopped meanwhile
        switch outcome {
        case .joined, .alreadyConnected:
            settings.autoJoinPausedUntil = nil
            startNetwork()
        case .denied:
            connection = .idle
            declineJoin()
        case .unavailable(let why), .failed(let why):
            joinError = why
            connection = .failed(why)
        }
    }

    /// The user said no to joining (our prompt or iOS' dialog): no new attempt until the app
    /// has been in the background, and the choice to pause or switch off joining automatically.
    func declineJoin() {
        skipAutoJoinUntilBackground = true
        if showJoinPrompt {
            joinPromptHandled = true
            declineDialogPending = settings.joinOnForeground
            showJoinPrompt = false // the dialog follows in joinPromptDismissed()
        } else if settings.joinOnForeground {
            showJoinDeclined = true
        }
    }

    /// The join sheet is gone, by a button or swiped down. Swiping counts as "Not now".
    func joinPromptDismissed() {
        if !joinPromptHandled {
            skipAutoJoinUntilBackground = true
            declineDialogPending = settings.joinOnForeground
        }
        joinPromptHandled = false
        guard declineDialogPending else { return }
        declineDialogPending = false
        Task { [weak self] in
            try? await Task.sleep(for: .milliseconds(300))
            guard let self, !self.showJoinPrompt, !self.connection.isLive else { return }
            self.showJoinDeclined = true
        }
    }

    func pauseAutoJoin(hours: Double) {
        settings.autoJoinPausedUntil = Date().addingTimeInterval(hours * 3600)
        showJoinDeclined = false
    }

    func disableAutoJoin() {
        settings.joinOnForeground = false
        settings.autoJoinPausedUntil = nil
        showJoinDeclined = false
    }

    /// Skip the Wi-Fi step (already on the network, or joined by hand) and just connect.
    func connectWithoutJoining() {
        if showJoinPrompt { joinPromptHandled = true }
        showJoinPrompt = false
        startNetwork()
    }

    /// "No jellyfish yet?" in the join sheet.
    func chooseDemo() {
        if showJoinPrompt { joinPromptHandled = true }
        showJoinPrompt = false
        settings.demoMode = true
        startDemo()
    }

    func startDemo() {
        stop()
        connection = .demo
        attach(DemoJelly())
    }

    private func startNetwork() {
        stop()
        connection = .connecting
        attach(UDPJellyLink())
    }

    private func attach(_ t: JellyTransport) {
        transport = t
        lastHeardAt = nil
        connectStartedAt = Date()
        lastReconnectAt = Date()
        t.onLine = { [weak self] line, at in self?.handle(line, receivedAtUs: at) }
        t.onStatus = { [weak self] s in
            guard let self, self.linkStatus != s else { return }
            self.linkStatus = s
        }
        t.connect()
        // Announce ourselves now and every 5 s: that is what keeps the AP's unicast copies
        // coming. Check the link every second.
        tickTask?.cancel()
        tickTask = Task { [weak self] in
            var tick = 0
            while !Task.isCancelled {
                if tick % 5 == 0 { self?.sendHello() }
                self?.checkLiveness()
                tick += 1
                try? await Task.sleep(for: .seconds(1))
            }
        }
    }

    private func setConnection(_ c: Connection) { if connection != c { connection = c } }

    /// Silence is the only sign the app gets that the bloom is gone: the AP sends STATE every
    /// second and unicasts it to subscribers, so eight seconds without a line means the jelly
    /// stopped, restarted, or the phone is no longer on its Wi-Fi. Then a fresh socket: the
    /// old one may be dead for good (a restarted AP answers it with "port unreachable").
    private func checkLiveness() {
        guard connection != .demo, transport != nil else { return }
        let now = Date()
        let denied = String(localized: "JellyFloat may not use the local network. Allow it in Settings, Privacy, Local Network.")
        let offNetwork = String(localized: "Not on the jelly network")
        switch connection {
        case .connecting:
            if linkStatus == .denied { setConnection(.lost(denied)); return }
            guard now.timeIntervalSince(connectStartedAt) > 10 else { return }
            if resumedSilently {
                // The phone left the jelly Wi-Fi while the app was away: join the usual way.
                resumedSilently = false
                stop()
                autoJoinIfWanted()
                return
            }
            setConnection(.lost(linkStatus.isBroken ? offNetwork : String(localized: "No answer from the bloom yet")))
            reconnect(now)
        case .connected, .lost:
            let silent = now.timeIntervalSince(lastHeardAt ?? connectStartedAt)
            if linkStatus == .denied { setConnection(.lost(denied)) }
            else if linkStatus.isBroken { setConnection(.lost(offNetwork)) }
            else if silent > 8 { setConnection(.lost(String(localized: "No answer from the bloom"))) }
            guard case .lost = connection else { lostSince = nil; pruneRoster(now); return }
            if lostSince == nil { lostSince = now }
            // Lost for a while: the phone has probably left the jelly Wi-Fi (an AP election
            // takes up to two minutes). Join again once per loss, without tearing anything
            // down: the socket keeps being renewed and the roster stays (an update in progress
            // looks the restarted jelly up there), whatever the join's outcome.
            if let since = lostSince, now.timeIntervalSince(since) > 20, !rejoinTriedForThisLoss, linkStatus != .denied,
               settings.joinOnForeground, !settings.autoJoinPaused, !skipAutoJoinUntilBackground {
                rejoinTriedForThisLoss = true
                if settings.askBeforeJoining {
                    if !showJoinPrompt && !showJoinDeclined { showJoinPrompt = true }
                } else {
                    Task { await self.rejoinInPlace() }
                }
            }
            reconnect(now)
        default:
            break
        }
    }

    /// Join the jelly Wi-Fi again while the link stays up, for a loss that lasted.
    private func rejoinInPlace() async {
        let outcome = await NetworkJoiner.join(ssid: settings.ssid, password: settings.password, joinOnce: !settings.stayConnectedInBackground)
        guard case .lost = connection else { return } // healed meanwhile, or stopped
        switch outcome {
        case .joined, .alreadyConnected:
            lastReconnectAt = .distantPast
            reconnect(Date())
        case .denied:
            skipAutoJoinUntilBackground = true
        case .unavailable, .failed:
            break // the network may still be electing its AP; the socket keeps trying
        }
    }

    private func reconnect(_ now: Date) {
        guard now.timeIntervalSince(lastReconnectAt) >= 5, let t = transport else { return }
        lastReconnectAt = now
        t.connect()
        sendHello()
    }

    func stop() {
        tickTask?.cancel(); tickTask = nil
        transport?.disconnect(); transport = nil
        resumedSilently = false
        switch connection {
        case .connected, .demo, .connecting, .lost, .joiningWiFi: connection = .idle
        default: break
        }
        lostSince = nil
        if linkStatus != .none { linkStatus = .none }
        timeSync.reset()
        networkTempo = nil
        lastHeardAt = nil
        if slot != -1 { slot = -1 }
        if !roster.isEmpty { roster = [] }
    }

    // MARK: commands

    func select(_ mode: JellyMode) { state.mode = mode; send(OutboundLine.mode(mode)) }
    func stepMode(_ delta: Int) {
        let n = JellyMode.allCases.count
        let next = JellyMode(rawValue: ((state.mode.rawValue + delta) % n + n) % n)!
        select(next)
    }
    func setBrightness(_ v: Double) { state.brightness = v; throttled("BRIGHT") { self.send(OutboundLine.brightness(v)) } }
    func setHue(_ v: Double) { state.hueOffset = v; throttled("HUE") { self.send(OutboundLine.hue(v)) } }
    func setCycle(_ v: Double) { state.cyclePeriod = v; throttled("CYCLE") { self.send(OutboundLine.cycle(v)) } }
    func setNoodleFollow(_ on: Bool) { state.noodleFollow = on; send(OutboundLine.noodleFollow(on)) }
    func setSensitivity(_ v: Double) { state.sensitivity = v; throttled("SENS") { self.send(OutboundLine.sensitivity(v)) } }
    /// One jelly's microphone trim: the AP passes the line on, the addressed jelly keeps it.
    func setTrim(of jelly: RosterEntry, _ v: Double) {
        let clamped = min(max(v, 0.25), 4)
        if let i = roster.firstIndex(where: { $0.id == jelly.id }) { roster[i].micTrim = clamped }
        send(OutboundLine.trim(id: jelly.id, clamped))
    }
    func identify() { send(OutboundLine.identify) }
    /// Only this jelly blinks; the AP stamps the start and tells the bloom.
    func blink(_ jelly: RosterEntry) { send(OutboundLine.blink(jelly.id)) }
    func rollCall() { send(OutboundLine.rollCall) }
    func sendBeat() { send(OutboundLine.beat) }

    private var throttleTasks: [String: Task<Void, Never>] = [:]
    /// Sliders fire constantly; send at most every 60 ms per parameter, always the latest value.
    private func throttled(_ key: String, _ action: @escaping () -> Void) {
        guard throttleTasks[key] == nil else { pendingActions[key] = action; return }
        action()
        throttleTasks[key] = Task { [weak self] in
            try? await Task.sleep(for: .milliseconds(60))
            guard let self else { return }
            self.throttleTasks[key] = nil
            if let later = self.pendingActions.removeValue(forKey: key) { self.throttled(key, later) }
        }
    }
    private var pendingActions: [String: () -> Void] = [:]

    private func send(_ line: String) { transport?.send(line) }

    private func sendHello() { send(OutboundLine.hello(id: settings.jellyID, slot: slot)) }

    // MARK: inbound

    private func handle(_ raw: String, receivedAtUs: Int64) {
        lastHeardAt = Date()
        switch connection {
        case .connecting, .lost: connection = .connected; resumedSilently = false; lostSince = nil; rejoinTriedForThisLoss = false
        default: break
        }
        switch InboundLine.parse(raw) {
        case .state(var s, let apTimeUs, let id, let count, let sens):
            if let sens { s.sensitivity = sens } else { s.sensitivity = state.sensitivity }
            if state != s { state = s }
            if sensitivitySupported != (sens != nil) { sensitivitySupported = sens != nil }
            if apID != id {
                // Another jelly runs the network now: the old AP's row would point at the new
                // AP's address (and its update button at the wrong jelly). It comes back with
                // its own hello if it is still around.
                if apID != nil { roster.removeAll { $0.role == .ap && $0.id != id } }
                apID = id
            }
            timeSync.update(apTimeUs: apTimeUs, receivedAtUs: receivedAtUs)
            // Adopt the AP's count when it is ahead of ours, or far behind (the AP restarted).
            if let count { let ahead = count - beatCount; if ahead > 0 || ahead < -8 { beatCount = count } }
            touchRoster(RosterEntry(id: id, role: .ap, slot: 0, ip: "192.168.4.1", lastSeen: Date()))
        case .hello(let entry):
            touchRoster(entry)
        case .slot(let id, let n):
            if id == settings.jellyID, slot != n { slot = n }
        case .beat(let count):
            beatCount = count ?? beatCount + 1; pendingBeat = true
        case .tempo(let periodUs, let anchorUs, let confidence):
            networkTempo = NetworkTempo(periodUs: periodUs, anchorMasterUs: anchorUs, confidence: confidence, receivedAt: Date())
        case .ident(let startUs, let id):
            // A blink for one jelly is not for the virtual jelly on this phone.
            if let id, id != settings.jellyID { break }
            identStartUs = startUs
            Task { [weak self] in
                try? await Task.sleep(for: .seconds(2.5))
                if let self, self.identStartUs == startUs { self.identStartUs = 0 }
            }
        case .level(let a):
            audio = a
        case .mode(let m):
            if let mode = JellyMode(rawValue: m), state.mode != mode { state.mode = mode }
        case .brightness(let v): if state.brightness != v { state.brightness = v }
        case .hue(let v): if state.hueOffset != v { state.hueOffset = v }
        case .cycle(let v): if state.cyclePeriod != v { state.cyclePeriod = v }
        case .noodleFollow(let on): if state.noodleFollow != on { state.noodleFollow = on }
        case .sensitivity(let v): if state.sensitivity != v { state.sensitivity = v }
        case .unknown: break
        }
    }

    private func touchRoster(_ entry: RosterEntry) {
        // The AP replays our own HELLO back to us; that carries our slot, nothing more.
        if entry.role == .app && entry.id == settings.jellyID { if slot != entry.slot { slot = entry.slot }; return }
        var e = entry
        if let i = roster.firstIndex(where: { $0.id == entry.id }) {
            let old = roster[i]
            // A STATE line names the AP without version or address: keep what a HELLO told us.
            if e.firmware == nil { e.firmware = old.firmware; e.modeCount = old.modeCount }
            if e.ip.isEmpty { e.ip = old.ip }
            if e.micTrim == nil { e.micLevel = old.micLevel; e.micFloor = old.micFloor; e.micCeiling = old.micCeiling; e.micTrim = old.micTrim }
            // The AP's STATE touches its row every second; redraw for that only now and then.
            var same = e; same.lastSeen = old.lastSeen
            if same == old && e.lastSeen.timeIntervalSince(old.lastSeen) < 4 { return }
            roster[i] = e
        } else {
            roster.append(e)
        }
        roster.sort { ($0.role == .ap ? -1 : $0.slot) < ($1.role == .ap ? -1 : $1.slot) }
    }

    /// The AP replays its roster to us every 5 s (our HELLO asks for it) and drops members
    /// silent for 35 s; a row not refreshed for 45 s belongs to a jelly that is gone.
    private func pruneRoster(_ now: Date) {
        if roster.contains(where: { now.timeIntervalSince($0.lastSeen) > 45 }) {
            roster.removeAll { now.timeIntervalSince($0.lastSeen) > 45 }
        }
    }

    // MARK: firmware overview

    /// The jellies proper, without other phones.
    var jellies: [RosterEntry] { roster.filter { $0.role != .app } }

    /// The newest firmware anyone in the bloom announced, if anyone did.
    var newestFirmwareInBloom: FirmwareVersion? { jellies.compactMap(\.firmwareVersion).max() }

    /// Jellies that said how many modes they have and lack this one. They still take the
    /// command; the firmware wraps the number around, see `RosterEntry.fallback(for:)`.
    func jelliesLacking(_ mode: JellyMode) -> [RosterEntry] { jellies.filter { $0.knows(mode) == false } }

    /// One line on the state of the bloom's firmware, for the Jellies tab.
    var firmwareSummary: String {
        let js = jellies
        if js.isEmpty { return connection.isLive ? String(localized: "No jelly has introduced itself yet.") : String(localized: "Connect to see what the jellies run.") }
        var groups: [(String, Int)] = []
        for j in js {
            let key = j.firmwareVersion?.text ?? String(localized: "no version")
            if let i = groups.firstIndex(where: { $0.0 == key }) { groups[i].1 += 1 } else { groups.append((key, 1)) }
        }
        let latest = BuildInfo.latestFirmware
        if groups.count == 1, let only = groups.first {
            if only.0 == latest.text { return js.count == 1 ? String(localized: "The jelly runs \(only.0), the same as this app.") : String(localized: "All \(js.count) jellies run \(only.0), the same as this app.") }
            if only.0 == String(localized: "no version") {
                return js.count == 1 ? String(localized: "The jelly reports no version: firmware from before \(latest.text). Modes added since may not exist there.")
                                     : String(localized: "The jellies report no version: firmware from before \(latest.text). Modes added since may not exist there.")
            }
        }
        let parts = groups.map { "\($0.1) × \($0.0)" }.joined(separator: ", ")
        var text = String(localized: "Mixed firmware: \(parts).")
        if js.contains(where: { $0.firmwareStatus == .newer }) { text += String(localized: " One jelly is newer than this app; it may have modes the app cannot show.") }
        if js.contains(where: { $0.firmwareStatus == .older || $0.firmwareStatus == .unknown }) { text += String(localized: " Newer modes fall back to another mode on older jellies; nothing is blocked.") }
        return text
    }

    // MARK: virtual jelly

    var masterNowUs: Int64 { timeSync.masterNowUs() }

    /// One frame of the virtual jelly. Call from the drawing timeline.
    func renderFrame() -> JellyFrame {
        let beat = pendingBeat; pendingBeat = false
        let now = masterNowUs
        // The AP's tempo, with the phase running on master time like on the jellies: smooth
        // instead of the 10 Hz steps of the LEVEL stream, and in step with the bloom. After
        // the AP falls silent it fades over a few seconds (jell_config.hpp TEMPO_*).
        var a = audio
        if let t = networkTempo, t.periodUs > 0 {
            let age = Date().timeIntervalSince(t.receivedAt)
            let fade = age < 2 ? 1.0 : exp(-(age - 2) / 8)
            let conf = t.confidence * fade
            if conf > a.tempoConfidence {
                let into = ((now - t.anchorMasterUs) % t.periodUs + t.periodUs) % t.periodUs
                a.tempoPhase = Double(into) / Double(t.periodUs)
                a.tempoConfidence = conf
            }
        }
        let input = JellyEngine.Input(
            mode: state.mode, masterUs: now, slot: slot, cyclePeriod: state.cyclePeriod,
            brightness: state.brightness, hueOffset: state.hueOffset, noodleFollow: state.noodleFollow,
            audio: a, beat: beat, beatCount: beatCount, identStartUs: identStartUs, isAP: false)
        return engine.render(input)
    }


    func rebuildEngine() { engine = JellyEngine(layout: JellyLayout(ringLEDs: settings.virtualRingLEDs)) }
}
