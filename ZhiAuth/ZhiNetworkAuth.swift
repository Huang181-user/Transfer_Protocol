import Foundation
import Network

public struct KcpTuningParams {
    public var noDelay: Int32 = 1
    public var interval: Int32 = 10
    public var resend: Int32 = 2
    public var nc: Int32 = 0
    public var sndWnd: Int32 = 512
    public var rcvWnd: Int32 = 512
    public var isDynamic: Bool = false
    public init() {}
}

public struct AuthResponse {
    public var isSuccess = false
    public var sharedPath = ""
    public var quicPort = 4433
    public var kcpPort = 6666
    public var symKey = ""
    public var sessionToken = ""
    public var tuning = KcpTuningParams()
    public var appCryptoEnabled = true
    public var timeoutSeconds = 120
    public init() {}
}

enum ZhiAuthFailure: LocalizedError {
    case serverRejected(String)
    case transport(String)

    var errorDescription: String? {
        switch self {
        case .serverRejected(let reason): return "Server từ chối xác thực: \(reason)"
        case .transport(let reason): return reason
        }
    }
}

private final class AuthByteState: @unchecked Sendable {
    private let lock = NSLock()
    private var completed = false
    private var bytes = Data()

    func append(_ data: Data) {
        lock.lock()
        bytes.append(data)
        lock.unlock()
    }

    func response() -> Data {
        lock.lock()
        defer { lock.unlock() }
        return bytes
    }

    func claim() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        if completed { return false }
        completed = true
        return true
    }
}

public class ZhiNetworkAuth {
    private static func logRealtime(_ msg: String) {
        let formatter = DateFormatter()
        formatter.dateFormat = "HH:mm:ss.SSS"
        let ts = formatter.string(from: Date())
        DispatchQueue.main.async {
            NotificationCenter.default.post(
                name: NSNotification.Name("ZhiAuthLog"),
                object: "AUTH | [\(ts)] \(msg)"
            )
        }
    }

    private static func exchange(ip: String, authPort: UInt16, request: Data,
                                 timeoutSeconds: Int) async throws -> Data {
        try await withCheckedThrowingContinuation { continuation in
            guard let port = NWEndpoint.Port(rawValue: authPort) else {
                continuation.resume(throwing: ZhiAuthFailure.transport("Cổng QUIC không hợp lệ"))
                return
            }

            let options = NWProtocolQUIC.Options(alpn: ["zhiauth-rpc"])
            sec_protocol_options_set_verify_block(
                options.securityProtocolOptions,
                { _, _, complete in complete(true) },
                .main
            )
            let connection = NWConnection(host: NWEndpoint.Host(ip), port: port,
                                           using: NWParameters(quic: options))
            let queue = DispatchQueue(label: "com.zhiauth.auth.\(ip).\(UUID().uuidString)")
            let state = AuthByteState()

            func failOnce(_ error: Error) {
                guard state.claim() else { return }
                connection.cancel()
                continuation.resume(throwing: error)
            }

            func finishOnce() {
                guard state.claim() else { return }
                connection.cancel()
                continuation.resume(returning: state.response())
            }

            func receiveNext() {
                connection.receive(minimumIncompleteLength: 1, maximumLength: 4096) {
                    data, _, isComplete, error in
                    if let data, !data.isEmpty { state.append(data) }
                    if let error {
                        failOnce(error)
                    } else if isComplete {
                        finishOnce()
                    } else {
                        receiveNext()
                    }
                }
            }

            queue.asyncAfter(deadline: .now() + .seconds(max(1, timeoutSeconds))) {
                failOnce(NSError(domain: "ZhiAuth.Network", code: -408,
                                 userInfo: [NSLocalizedDescriptionKey: "QUIC timeout \(timeoutSeconds)s: \(ip)"]))
            }

            connection.stateUpdateHandler = { connState in
                switch connState {
                case .ready:
                    connection.send(content: request, contentContext: .finalMessage,
                                    isComplete: true, completion: .contentProcessed { error in
                        if let error { failOnce(error) }
                        else { receiveNext() }
                    })
                case .failed(let error):
                    failOnce(error)
                case .waiting(let error):
                    logRealtime("[WAITING] \(ip): \(error.localizedDescription); retaining connection until timeout.")
                case .cancelled:
                    failOnce(NSError(domain: "ZhiAuth.Network", code: -402,
                                     userInfo: [NSLocalizedDescriptionKey: "QUIC connection cancelled"]))
                default:
                    break
                }
            }
            connection.start(queue: queue)
        }
    }

    public static func executePortKnockingAuth(ip: String, authPort: UInt16,
                                               authCmd: String,
                                               timeoutSeconds: Int = 5) async throws -> AuthResponse {
        guard let request = authCmd.data(using: .utf8) else {
            throw ZhiAuthFailure.transport("Không mã hóa được yêu cầu xác thực")
        }
        let raw = try await exchange(ip: ip, authPort: authPort, request: request,
                                     timeoutSeconds: timeoutSeconds)
        guard let response = String(data: raw, encoding: .utf8) else {
            throw ZhiAuthFailure.transport("Phản hồi AUTH không phải UTF-8")
        }
        logRealtime("[RX-AUTH] \(ip) → \(response)")
        if response == "AUTH_FAILED" {
            throw ZhiAuthFailure.serverRejected(response)
        }
        guard response.hasPrefix("AUTH_SUCCESS|") else {
            throw ZhiAuthFailure.transport("Phản hồi AUTH không hợp lệ: \(response)")
        }

        let fields = response.split(separator: "|", omittingEmptySubsequences: false).map(String.init)
        guard fields.count >= 10 else {
            throw ZhiAuthFailure.transport("AUTH_SUCCESS thiếu trường")
        }
        var result = AuthResponse()
        result.isSuccess = true
        result.symKey = AppConfig.shared.kcpSymmetricKey
        result.sharedPath = fields[1]
        result.quicPort = Int(fields[2]) ?? 4433
        result.kcpPort = Int(fields[3]) ?? 6666
        result.tuning.noDelay = Int32(fields[4]) ?? 1
        result.tuning.interval = Int32(fields[5]) ?? 10
        result.tuning.resend = Int32(fields[6]) ?? 2
        result.tuning.nc = Int32(fields[7]) ?? 0
        result.tuning.sndWnd = Int32(fields[8]) ?? 512
        result.tuning.rcvWnd = Int32(fields[9]) ?? 512
        result.tuning.isDynamic = true
        result.appCryptoEnabled = fields.count <= 10 || fields[10] != "0"
        result.timeoutSeconds = fields.count > 11
            ? min(max(Int(fields[11]) ?? 120, 1), 86400)
            : 120
        result.sessionToken = authCmd
            .components(separatedBy: "|")
            .first(where: { $0.hasPrefix("TOKEN:") })?
            .replacingOccurrences(of: "TOKEN:", with: "") ?? ""
        return result
    }

    public static func ping(ip: String, authPort: UInt16, timeoutSeconds: Int = 3) async -> Bool {
        guard let request = "AUTH_REQ|PING".data(using: .utf8),
              let response = try? await exchange(ip: ip, authPort: authPort,
                                                 request: request,
                                                 timeoutSeconds: timeoutSeconds),
              String(data: response, encoding: .utf8) == "PONG" else { return false }
        return true
    }

    public static func sendSessionControl(ip: String, authPort: UInt16,
                                          opcode: UInt8, token: String,
                                          timeoutSeconds: Int = 3) async -> Bool {
        guard opcode == 0xDD || opcode == 0xDE else { return false }
        var request = Data([opcode])
        request.append(Data("|TOKEN:\(token)".utf8))
        guard let response = try? await exchange(ip: ip, authPort: authPort,
                                                 request: request,
                                                 timeoutSeconds: timeoutSeconds) else {
            return false
        }
        return response == Data([opcode])
    }
}
