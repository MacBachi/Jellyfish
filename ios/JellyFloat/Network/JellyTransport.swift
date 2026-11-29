import Foundation
import Network
import dnssd

/// Something that carries text lines to and from the jelly network.
protocol JellyTransport: AnyObject {
    /// Called on the main actor for every line received, with the local monotonic time (µs) of arrival.
    var onLine: ((String, Int64) -> Void)? { get set }
    var onStatus: ((LinkStatus) -> Void)? { get set }
    /// Start talking; calling it again throws the old socket away and opens a fresh one.
    func connect()
    func send(_ line: String)
    func disconnect()
}

/// What the socket says, for the liveness check and the Settings footer.
enum LinkStatus: Equatable {
    case none, preparing, ready, demo, cancelled
    /// iOS refused the local network (Settings, Privacy, Local Network).
    case denied
    case waiting(String), failed(String)

    var text: String {
        switch self {
        case .none: return ""
        case .preparing: return "preparing"
        case .ready: return "ready"
        case .demo: return "demo"
        case .cancelled: return "cancelled"
        case .denied: return "local network not allowed"
        case .waiting(let e): return "waiting: \(e)"
        case .failed(let e): return "failed: \(e)"
        }
    }
    /// The socket cannot carry anything right now.
    var isBroken: Bool {
        switch self {
        case .denied, .waiting, .failed: return true
        default: return false
        }
    }
}

/// UDP to the access point jelly. Replies come back on the same connection, so no
/// listener and no broadcast entitlement are needed.
///
/// A connected UDP socket can die quietly: when the AP jelly restarts, the phone gets an ICMP
/// "port unreachable" back and the receive fails for good. The app model notices the silence
/// and calls `connect()` again, which builds a new socket; lines still in flight from the old
/// one are dropped by their generation number.
final class UDPJellyLink: JellyTransport {
    var onLine: ((String, Int64) -> Void)?
    var onStatus: ((LinkStatus) -> Void)?

    private let host: NWEndpoint.Host
    private let port: NWEndpoint.Port
    private let queue = DispatchQueue(label: "at.guggug.jellyfloat.udp")
    private var connection: NWConnection?
    /// Bumped by every connect() and disconnect(); only touched on the main thread.
    private var generation = 0

    init(host: String = "192.168.4.1", port: UInt16 = 4210) {
        self.host = NWEndpoint.Host(host)
        self.port = NWEndpoint.Port(rawValue: port)!
    }

    func connect() {
        disconnect()
        let gen = generation
        let params = NWParameters.udp
        #if !targetEnvironment(simulator)
        params.requiredInterfaceType = .wifi
        #endif
        let c = NWConnection(host: host, port: port, using: params)
        connection = c
        c.stateUpdateHandler = { [weak self] state in
            let status: LinkStatus
            switch state {
            case .ready: status = .ready
            case .waiting(let e): status = Self.isLocalNetworkDenied(e) ? .denied : .waiting(e.localizedDescription)
            case .failed(let e): status = Self.isLocalNetworkDenied(e) ? .denied : .failed(e.localizedDescription)
            case .cancelled: status = .cancelled
            case .preparing, .setup: status = .preparing
            @unknown default: status = .preparing
            }
            DispatchQueue.main.async {
                guard let self, self.generation == gen else { return }
                self.onStatus?(status)
            }
            if case .ready = state { self?.receive(on: c, generation: gen) }
        }
        c.start(queue: queue)
    }

    func send(_ line: String) {
        guard let c = connection else { return }
        c.send(content: Data(line.utf8), completion: .contentProcessed { _ in })
    }

    func disconnect() {
        generation += 1
        connection?.stateUpdateHandler = nil
        connection?.cancel()
        connection = nil
    }

    private func receive(on c: NWConnection, generation gen: Int) {
        c.receiveMessage { [weak self] data, _, _, error in
            guard let self else { return }
            let arrived = TimeSync.nowUs()
            if let data, let text = String(data: data, encoding: .utf8) {
                let lines = text.split(separator: "\n").map(String.init)
                DispatchQueue.main.async {
                    guard self.generation == gen else { return } // from a socket we already dropped
                    for l in lines { self.onLine?(l, arrived) }
                }
            }
            if let error {
                // The chain ends here; tell the model so it builds a new socket.
                DispatchQueue.main.async {
                    guard self.generation == gen else { return }
                    self.onStatus?(.failed(error.localizedDescription))
                }
                return
            }
            self.receive(on: c, generation: gen)
        }
    }

    /// iOS reports a refused local network as a DNS-SD policy error (kDNSServiceErr_PolicyDenied).
    private static func isLocalNetworkDenied(_ e: NWError) -> Bool {
        if case .dns(let code) = e, code == DNSServiceErrorType(kDNSServiceErr_PolicyDenied) { return true }
        return false
    }
}
