import Foundation

@_cdecl("zhiauth_swift_log")
public func zhiauth_swift_log(msg: UnsafePointer<CChar>) {
    let str = String(cString: msg)
    DispatchQueue.main.async {
        NotificationCenter.default.post(name: NSNotification.Name("ZhiAuthLog"), object: str)
    }
}

@_cdecl("zhiauth_swift_on_session_control")
public func zhiauth_swift_on_session_control(opcode: UInt8) {
    DispatchQueue.main.async {
        NotificationCenter.default.post(
            name: NSNotification.Name("ZhiSessionControl"),
            object: Int(opcode)
        )
    }
}

actor KcpRequestManager {
    private var pendingRequests: [UInt32: CheckedContinuation<Data, Error>] = [:]

    func addRequest(id: UInt32, continuation: CheckedContinuation<Data, Error>) {
        pendingRequests[id] = continuation
    }

    func completeRequest(id: UInt32, data: Data) {
        pendingRequests.removeValue(forKey: id)?.resume(returning: data)
    }

    @discardableResult
    func failRequest(id: UInt32, error: Error) -> Bool {
        guard let continuation = pendingRequests.removeValue(forKey: id) else { return false }
        continuation.resume(throwing: error)
        return true
    }

    func failAll(error: Error) {
        let requests = Array(pendingRequests.values)
        pendingRequests.removeAll()
        for continuation in requests { continuation.resume(throwing: error) }
    }
}

public enum VfsOpcode: UInt8 {
    case OP_PING     = 0x00
    case OP_STAT     = 0x01
    case OP_LIST     = 0x02
    case OP_READ     = 0x03
    case OP_WRITE    = 0x04
    case OP_MKDIR    = 0x05
    case OP_DELETE   = 0x06
    case OP_RENAME   = 0x07
    case OP_TRUNCATE = 0x08
    case OP_LOGOUT   = 0xDD
    case OP_EXIT     = 0xDE
    case OP_ERROR    = 0xFF
}

private actor KcpRequestIDGenerator {
    private var value: UInt32 = 0
    func next() -> UInt32 { value &+= 1; return value }
}

public class ZhiKcpEngine {
    private static var vfsClient: UnsafeMutableRawPointer? = nil
    fileprivate static let requestManager = KcpRequestManager()
    private static let requestIdGenerator = KcpRequestIDGenerator()
    private static let requestTimeoutSeconds: UInt64 = 6

    @discardableResult
    public static func initCore(ip: String, port: Int32, symKey: String, mtu: Int32,
                                tuning: KcpTuningParams, appCryptoEnabled: Bool) async -> Bool {
        stopCore()
        await requestManager.failAll(error: NSError(
            domain: "ZhiAuth.KCP", code: -500,
            userInfo: [NSLocalizedDescriptionKey: "KCP engine replaced by reauthentication"]
        ))
        vfsClient = zhiauth_create_vfs_client(
            ip, port, symKey, mtu,
            tuning.noDelay, tuning.interval, tuning.resend, tuning.nc,
            tuning.sndWnd, tuning.rcvWnd, appCryptoEnabled
        )
        guard let client = vfsClient else { return false }
        let started = zhiauth_start_vfs_client(client)
        if !started { stopCore() }
        return started
    }

    public static func stopCore() {
        if let client = vfsClient {
            zhiauth_stop_vfs_client(client)
            zhiauth_destroy_vfs_client(client)
            vfsClient = nil
        }
        Task {
            await requestManager.failAll(error: NSError(
                domain: "ZhiAuth.KCP", code: -500,
                userInfo: [NSLocalizedDescriptionKey: "KCP engine stopped"]
            ))
        }
    }

    public static func sendRpcVfs(opcode: VfsOpcode, path: String, offset: UInt64,
                                  reqLen: UInt32, payloadData: Data?) async throws -> Data {
        guard let client = vfsClient else {
            throw NSError(domain: "ZhiAuth.KCP", code: -501,
                          userInfo: [NSLocalizedDescriptionKey: "KCP engine is not running"])
        }

        let reqId = await requestIdGenerator.next()
        let requestBytes = payloadData ?? Data()

        let response: Data = try await withCheckedThrowingContinuation { continuation in
            Task {
                await requestManager.addRequest(id: reqId, continuation: continuation)
                path.withCString { cPath in
                    requestBytes.withUnsafeBytes { rawBuffer in
                        let base = rawBuffer.bindMemory(to: UInt8.self).baseAddress
                        zhiauth_vfs_send_rpc(client, reqId, opcode.rawValue, cPath,
                                             offset, reqLen, base,
                                             UInt32(requestBytes.count))
                    }
                }
                Task {
                    try? await Task.sleep(nanoseconds: requestTimeoutSeconds * 1_000_000_000)
                    let message = "KCP RPC timeout after \(requestTimeoutSeconds)s; opcode=0x\(String(format: "%02X", opcode.rawValue)), req_id=\(reqId), path=\(path)"
                    let expired = await requestManager.failRequest(
                        id: reqId,
                        error: NSError(domain: "ZhiAuth.KCP", code: -408,
                                       userInfo: [NSLocalizedDescriptionKey: message])
                    )
                    if expired {
                        NotificationCenter.default.post(name: NSNotification.Name("ZhiAuthLog"), object: "❌ [TIMEOUT] " + message)
                    }
                }
            }
        }

        if response.count >= 5 && response[4] == VfsOpcode.OP_ERROR.rawValue {
            throw NSError(domain: "ZhiAuth.KCP", code: -502,
                          userInfo: [NSLocalizedDescriptionKey: "Server returned OP_ERROR (0xFF) for opcode \(opcode)"])
        }
        return response
    }
}

@_cdecl("zhiauth_swift_on_response")
public func zhiauth_swift_on_response(reqId: UInt32, payload: UnsafePointer<UInt8>?, len: UInt32) {
    let data = payload != nil ? Data(bytes: payload!, count: Int(len)) : Data()
    Task { await ZhiKcpEngine.requestManager.completeRequest(id: reqId, data: data) }
}
