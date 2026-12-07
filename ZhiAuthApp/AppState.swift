import SwiftUI
import Foundation
import Network

@MainActor
class AppState: ObservableObject {
    @Published var isLoggedIn = false
    @Published var isExitRequested = false
    @Published var showRestorePrompt = false
    @Published var canRestoreSession = false
    @Published var currentPath = "/"
    @Published var fileList: [ZhiFileItem] = []
    @Published var isLoading = false
    @Published var logs = "💀 Sẵn sàng kết nối máy chủ ZhiAuth...\n"
    @Published var transferSpeed = "0 KB/s"
    @Published var activeOperations = 0
    @Published var sessionNotice = ""
    @Published var clipboardItem: ZhiFileItem? = nil
    @Published var isCutOperation = false
    @Published var activeTunnel: ActiveTunnel = .none
    @Published var pendingSharedURLs: [URL] = []

    var sharedRoot = ""
    var baseIP = ""
    var kcpPort = 6666
    var quicPort: UInt16 = 4433
    let quicTunnel = ZhiQuicTunnel()
    var lastLanIP = ""
    var lastTsIP = ""
    var sessionToken = ""
    var username = ""
    var hardwareMac = UIDevice.current.identifierForVendor?.uuidString ?? "UNKNOWN_IOS"
    var timeoutSeconds = 120
    var appCryptoEnabled = true

    private var watchdogTimer: Timer?
    private var watchdogFailures = 0
    private var watchdogRunning = false
    private var resumePromptShown = false
    private var resumeLanServer = ""
    private var resumeTsServer = ""
    private var resumeTask: Task<Void, Never>?
    private var reauthTask: Task<Void, Never>?
    private var serverControlGeneration: UInt64 = 0

    private static let timeFormatter: DateFormatter = {
        let formatter = DateFormatter()
        formatter.dateFormat = "HH:mm:ss.SSS"
        return formatter
    }()

    func log(_ message: String) {
        let timestamp = Self.timeFormatter.string(from: Date())
        DispatchQueue.main.async {
            self.logs += "[\(timestamp)] \(message)\n"
            if self.logs.count > 16000 { self.logs = String(self.logs.suffix(12000)) }
        }
    }

    func updateSpeed(bytes: Int, durationSeconds: Double) {
        guard durationSeconds > 0.0001 else { return }
        let rate = Double(bytes) / durationSeconds
        let text = rate >= 1024 * 1024
            ? String(format: "%.2f MB/s", rate / (1024 * 1024))
            : String(format: "%.1f KB/s", rate / 1024)
        transferSpeed = text
    }

    var currentFolderTitle: String {
        if currentPath == "/" { return "ZhiAuth Explorer" }
        let prefix = activeTunnel == .kcp ? "ZhiAuth_KCP" : "ZhiAuth_QUIC"
        if currentPath == sharedRoot { return prefix }
        return URL(fileURLWithPath: currentPath).lastPathComponent
    }

    func displayPath(for rawPath: String) -> String {
        if rawPath == "/" { return "/ (Chọn Luồng)" }
        let prefix = activeTunnel == .kcp ? "/ZhiAuth_KCP" : "/ZhiAuth_QUIC"
        if rawPath.hasPrefix(sharedRoot) {
            let relative = String(rawPath.dropFirst(sharedRoot.count))
            if relative.isEmpty { return prefix }
            return relative.hasPrefix("/") ? prefix + relative : prefix + "/" + relative
        }
        return prefix
    }

    func enqueueSharedFile(url: URL) {
        let hasScope = url.startAccessingSecurityScopedResource()
        defer { if hasScope { url.stopAccessingSecurityScopedResource() } }
        let tempDir = FileManager.default.temporaryDirectory.appendingPathComponent("ZhiSharedInbox", isDirectory: true)
        try? FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
        let destination = tempDir.appendingPathComponent(url.lastPathComponent)
        do {
            if FileManager.default.fileExists(atPath: destination.path) { try FileManager.default.removeItem(at: destination) }
            try FileManager.default.copyItem(at: url, to: destination)
            if !pendingSharedURLs.contains(destination) { pendingSharedURLs.append(destination) }
            log("📎 Nhận tệp '\(destination.lastPathComponent)' từ Share Sheet.")
        } catch {
            log("❌ Không thể nhận tệp chia sẻ: \(error.localizedDescription)")
        }
    }

    func clearPendingSharedFiles() {
        for url in pendingSharedURLs { try? FileManager.default.removeItem(at: url) }
        pendingSharedURLs.removeAll()
    }

    private struct AuthRoutes {
        let lanServer: String
        let tsServer: String
        let lanClient: String
        let tsClient: String
    }

    private func currentRoutes(lanServer: String, tsServer: String) -> AuthRoutes {
        let local = getDeviceIPs()
        return AuthRoutes(lanServer: lanServer.trimmingCharacters(in: .whitespacesAndNewlines),
                          tsServer: tsServer.trimmingCharacters(in: .whitespacesAndNewlines),
                          lanClient: local.lan.isEmpty ? "N/A" : local.lan,
                          tsClient: local.ts.isEmpty ? "N/A" : local.ts)
    }

    func offerSessionRestore(lanServer: String, tsServer: String) {
        guard !resumePromptShown, ZhiSessionStore.load() != nil else { return }
        canRestoreSession = true
        resumePromptShown = true
        resumeLanServer = lanServer
        resumeTsServer = tsServer
        showRestorePrompt = true
        log("[SESSION][RESTORE-PROMPT] Có token lưu trong Keychain; mặc định khôi phục sau 5 giây.")
        Task { [weak self] in
            try? await Task.sleep(nanoseconds: 5_000_000_000)
            guard let self, self.showRestorePrompt else { return }
            self.acceptSessionRestore()
        }
    }

    func acceptSessionRestore() {
        showRestorePrompt = false
        resumeTask?.cancel()
        resumeTask = Task { await restoreSavedSession(lanServer: resumeLanServer, tsServer: resumeTsServer) }
    }

    func declineSessionRestore() {
        showRestorePrompt = false
        canRestoreSession = false
        resumeTask?.cancel()
        ZhiSessionStore.clear()
        sessionNotice = "Phiên cũ đã xóa. Hãy đăng nhập bằng tài khoản."
        log("[SESSION][RESTORE-DENIED] Người dùng chọn bỏ phiên cũ; đã xóa token Keychain.")
    }

    private func routeAuth(_ command: String, routes: AuthRoutes) async throws -> (String, AuthResponse) {
        var lastTransportError: Error?
        if !routes.lanServer.isEmpty {
            do {
                let response = try await ZhiNetworkAuth.executePortKnockingAuth(
                    ip: routes.lanServer, authPort: AppConfig.shared.defaultAuthPort,
                    authCmd: command, timeoutSeconds: 2
                )
                return (routes.lanServer, response)
            } catch let error as ZhiAuthFailure {
                if case .serverRejected(_) = error { throw error }
                lastTransportError = error
                log("[AUTH-ROUTE][LAN] \(routes.lanServer): \(error.localizedDescription); thử Tailscale.")
            } catch {
                lastTransportError = error
                log("[AUTH-ROUTE][LAN] \(routes.lanServer): \(error.localizedDescription); thử Tailscale.")
            }
        }
        if !routes.tsServer.isEmpty && routes.tsServer != routes.lanServer {
            do {
                let response = try await ZhiNetworkAuth.executePortKnockingAuth(
                    ip: routes.tsServer, authPort: AppConfig.shared.defaultAuthPort,
                    authCmd: command, timeoutSeconds: 8
                )
                return (routes.tsServer, response)
            } catch let error as ZhiAuthFailure {
                if case .serverRejected(_) = error { throw error }
                lastTransportError = error
            } catch {
                lastTransportError = error
            }
        }
        throw lastTransportError ?? ZhiAuthFailure.transport("Không có địa chỉ server LAN/Tailscale khả dụng")
    }

    func login(username: String, password: String, lanServer: String, tsServer: String) async {
        guard !isLoading else { return }
        showRestorePrompt = false
        canRestoreSession = false
        resumeTask?.cancel()
        ZhiSessionStore.clear()
        isExitRequested = false
        isLoading = true
        sessionNotice = ""
        self.username = username.trimmingCharacters(in: .whitespacesAndNewlines)
        hardwareMac = UIDevice.current.identifierForVendor?.uuidString ?? "UNKNOWN_IOS"

        guard !self.username.isEmpty, !password.isEmpty else {
            isLoading = false
            sessionNotice = "Nhập username và password trước nhé."
            return
        }
        guard AppConfig.shared.kcpSymmetricKey.count == 32 else {
            isLoading = false
            sessionNotice = "KCP master key trong ZhiConfig.json chưa đủ 32 ký tự."
            return
        }
        let routes = currentRoutes(lanServer: lanServer, tsServer: tsServer)
        guard !routes.lanServer.isEmpty || !routes.tsServer.isEmpty else {
            isLoading = false
            sessionNotice = "Cần ít nhất một IP server LAN hoặc Tailscale."
            return
        }

        let token = String(UUID().uuidString.replacingOccurrences(of: "-", with: "") + UUID().uuidString.replacingOccurrences(of: "-", with: "")).lowercased()
        let command = "AUTH_REQ|USER:\(self.username)|PASS:\(password)|LAN:\(routes.lanClient)|TS:\(routes.tsClient)|HWID:\(hardwareMac)|TOKEN:\(token)|APP_CRYPTO_MODE:1"
        log("[AUTH][TX] user=\(self.username) LAN-client=\(routes.lanClient) TS-client=\(routes.tsClient) capability=1; trying LAN 2s then Tailscale 8s.")

        do {
            let (serverIP, response) = try await routeAuth(command, routes: routes)
            await activate(response, serverIP: serverIP, token: token, username: self.username)
        } catch {
            isLoading = false
            sessionNotice = "Đăng nhập chưa thành công: \(error.localizedDescription)"
            log("[AUTH][FAIL] \(error.localizedDescription)")
        }
    }

    private func restoreSavedSession(lanServer: String, tsServer: String) async {
        guard let saved = ZhiSessionStore.load() else {
            sessionNotice = "Không tìm thấy phiên để khôi phục."
            return
        }
        guard !isLoading else { return }
        isLoading = true
        isExitRequested = false
        sessionNotice = "Đang tìm lại kết nối để khôi phục phiên..."
        username = saved.username
        sessionToken = saved.token
        timeoutSeconds = saved.timeoutSeconds
        hardwareMac = UIDevice.current.identifierForVendor?.uuidString ?? "UNKNOWN_IOS"
        let routes = currentRoutes(lanServer: lanServer, tsServer: tsServer)
        let command = "ROAM_REQ|TOKEN:\(saved.token)|LAN:\(routes.lanClient)|TS:\(routes.tsClient)|HWID:\(hardwareMac)|APP_CRYPTO_MODE:1"
        let deadline = Date().addingTimeInterval(TimeInterval(max(8, saved.timeoutSeconds * 2)))
        log("[SESSION][RESTORE] user=\(saved.username) timeout=\(saved.timeoutSeconds)s; retry window=\(saved.timeoutSeconds * 2)s.")

        while !Task.isCancelled && Date() < deadline {
            do {
                let (serverIP, response) = try await routeAuth(command, routes: routes)
                await activate(response, serverIP: serverIP, token: saved.token, username: saved.username)
                sessionNotice = ""
                return
            } catch let error as ZhiAuthFailure {
                if case .serverRejected(_) = error {
                    ZhiSessionStore.clear()
                    sessionToken = ""
                    isLoading = false
                    canRestoreSession = false
                    sessionNotice = "Server đã hết hạn phiên cũ. Đăng nhập lại bằng username và password."
                    log("[SESSION][RESTORE-REJECTED] Server từ chối token cũ; đã xóa Keychain.")
                    return
                }
                log("[SESSION][RESTORE-RETRY] \(error.localizedDescription)")
            } catch {
                log("[SESSION][RESTORE-RETRY] \(error.localizedDescription)")
            }
            try? await Task.sleep(nanoseconds: 3_000_000_000)
        }
        isLoading = false
        canRestoreSession = true
        resumePromptShown = false
        sessionNotice = "Chưa nối lại được. Token vẫn được giữ an toàn; thử khôi phục lại khi có mạng."
        log("[SESSION][RESTORE-WINDOW-END] Giữ token Keychain để có thể thử lại.")
    }

    private func activate(_ response: AuthResponse, serverIP: String, token: String, username: String) async {
        sharedRoot = response.sharedPath.isEmpty ? "/" : response.sharedPath
        baseIP = serverIP
        kcpPort = response.kcpPort
        quicPort = UInt16(response.quicPort)
        sessionToken = token
        self.username = username
        timeoutSeconds = min(max(response.timeoutSeconds, 1), 86400)
        appCryptoEnabled = response.appCryptoEnabled
        let local = getDeviceIPs()
        lastLanIP = local.lan.isEmpty ? "N/A" : local.lan
        lastTsIP = local.ts.isEmpty ? "N/A" : local.ts

        let kcpStarted = await ZhiKcpEngine.initCore(
            ip: serverIP, port: Int32(response.kcpPort), symKey: response.symKey,
            mtu: AppConfig.shared.defaultMtu, tuning: response.tuning,
            appCryptoEnabled: response.appCryptoEnabled
        )
        quicTunnel.configure(ip: serverIP, port: UInt16(response.quicPort))
        _ = ZhiSessionStore.save(token: token, username: username, timeoutSeconds: timeoutSeconds)
        log("[APP-CRYPTO][AUTH] server=\(serverIP) mode=\(response.appCryptoEnabled ? "ON" : "OFF"); KCP=\(kcpStarted ? "ready" : "failed"); QUIC fallback=ready; session_timeout=\(timeoutSeconds)s (server omitted field 11, default 120s if absent).")
        currentPath = "/"
        fileList.removeAll()
        activeTunnel = .none
        isExitRequested = false
        isLoggedIn = true
        isLoading = false
        canRestoreSession = false
        resumePromptShown = false
        watchdogFailures = 0
        startWatchdog()
    }

    func handleAppForeground() {
        if isLoggedIn {
            Task { await watchdogTick() }
        } else if !isExitRequested {
            offerSessionRestore(lanServer: AppConfig.shared.defaultLanIp,
                                tsServer: AppConfig.shared.defaultTsIp)
        }
    }

    func startWatchdog() {
        watchdogTimer?.invalidate()
        watchdogTimer = Timer.scheduledTimer(withTimeInterval: 15, repeats: true) { [weak self] _ in
            Task { @MainActor in await self?.watchdogTick() }
        }
        log("[WATCHDOG] Started: auth QUIC + idle KCP checks every 15s; reconnect attempts continue for 2× timeout.")
    }

    private func watchdogTick() async {
        guard isLoggedIn, !watchdogRunning else { return }
        watchdogRunning = true
        defer { watchdogRunning = false }

        let current = getDeviceIPs()
        let currentLan = current.lan.isEmpty ? "N/A" : current.lan
        let currentTs = current.ts.isEmpty ? "N/A" : current.ts
        if currentLan != lastLanIP || currentTs != lastTsIP {
            log("[ROAMING][NETWORK-CHANGE] LAN \(lastLanIP) → \(currentLan); TS \(lastTsIP) → \(currentTs). Reauth via token.")
            lastLanIP = currentLan
            lastTsIP = currentTs
            startReauthLoop()
            return
        }

        async let authAlive = ZhiNetworkAuth.ping(ip: baseIP, authPort: AppConfig.shared.defaultAuthPort, timeoutSeconds: 3)
        var kcpAlive = false
        if activeOperations > 0 {
            // Like Linux, skip an idle KCP probe while file RPCs are already in flight.
            kcpAlive = true
            log("[WATCHDOG][KCP-SKIP] active file RPCs=\(activeOperations); tránh chen ping vào luồng dữ liệu.")
        } else {
            do {
                _ = try await ZhiKcpEngine.sendRpcVfs(opcode: .OP_PING, path: "", offset: 0, reqLen: 0, payloadData: nil)
                kcpAlive = true
            } catch {
                log("[WATCHDOG][KCP-FAIL] \(error.localizedDescription)")
            }
        }
        let authOK = await authAlive
        if authOK { log("[WATCHDOG][AUTH-PING] server PONG via QUIC.") }
        if authOK || kcpAlive {
            watchdogFailures = 0
            if kcpAlive { activeTunnel = .kcp }
            return
        }
        watchdogFailures += 1
        log("[WATCHDOG][DUAL-FAIL] auth=\(authOK) KCP=\(kcpAlive) fail_count=\(watchdogFailures)/2")
        if watchdogFailures >= 2 { startReauthLoop() }
    }

    private func startReauthLoop() {
        guard reauthTask == nil else { return }
        reauthTask = Task { [weak self] in
            guard let self else { return }
            await self.reauthenticateUntilTimeout()
            self.reauthTask = nil
        }
    }

    private func reauthenticateUntilTimeout() async {
        guard isLoggedIn, !sessionToken.isEmpty else { return }
        let token = sessionToken
        let deadline = Date().addingTimeInterval(TimeInterval(max(1, timeoutSeconds * 2)))
        let routes = currentRoutes(lanServer: AppConfig.shared.defaultLanIp,
                                   tsServer: AppConfig.shared.defaultTsIp)
        let command = "ROAM_REQ|TOKEN:\(token)|LAN:\(routes.lanClient)|TS:\(routes.tsClient)|HWID:\(hardwareMac)|APP_CRYPTO_MODE:1"
        log("[RE-AUTH][START] token resume window=\(timeoutSeconds * 2)s; LAN 2s, Tailscale 8s.")

        while !Task.isCancelled && isLoggedIn && Date() < deadline {
            do {
                let (serverIP, response) = try await routeAuth(command, routes: routes)
                await activate(response, serverIP: serverIP, token: token, username: username)
                activeTunnel = .kcp
                log("[RE-AUTH][OK] restored via \(serverIP); CryptoBox=\(response.appCryptoEnabled ? "ON" : "OFF").")
                return
            } catch let error as ZhiAuthFailure {
                if case .serverRejected(_) = error {
                    ZhiSessionStore.clear()
                    sessionToken = ""
                    isLoggedIn = false
                    isLoading = false
                    watchdogTimer?.invalidate()
                    sessionNotice = "Server đã xóa hoặc từ chối phiên. Đăng nhập lại bằng username và password."
                    log("[RE-AUTH][TOKEN-REJECTED] Cleared expired session token.")
                    return
                }
                log("[RE-AUTH][RETRY] \(error.localizedDescription)")
            } catch {
                log("[RE-AUTH][RETRY] \(error.localizedDescription)")
            }
            try? await Task.sleep(nanoseconds: 3_000_000_000)
        }
        log("[RE-AUTH][WINDOW-END] Không kết nối lại trong 2× timeout; giữ token an toàn để lần sau hỏi khôi phục.")
        stopLocalTunnels()
        isLoggedIn = false
        isLoading = false
        canRestoreSession = true
        resumePromptShown = false
        sessionNotice = "Mất kết nối quá thời hạn. Phiên cục bộ được giữ để thử khôi phục khi mở lại app."
    }

    func dispatchRpc(opcode: VfsOpcode, path: String, offset: UInt64,
                     reqLen: UInt32, payloadData: Data?) async throws -> Data {
        activeOperations += 1
        defer { activeOperations = max(0, activeOperations - 1) }
        let started = CFAbsoluteTimeGetCurrent()
        let response: Data
        if activeTunnel == .quic {
            response = try await quicTunnel.sendRpcVfs(opcode: opcode, path: path,
                                                       offset: offset, reqLen: reqLen,
                                                       payloadData: payloadData)
        } else {
            do {
                response = try await ZhiKcpEngine.sendRpcVfs(opcode: opcode, path: path,
                                                              offset: offset, reqLen: reqLen,
                                                              payloadData: payloadData)
                activeTunnel = .kcp
            } catch {
                log("[FAILOVER][KCP→QUIC] opcode=0x\(String(format: "%02X", opcode.rawValue)) path=\(path) error=\(error.localizedDescription)")
                response = try await quicTunnel.sendRpcVfs(opcode: opcode, path: path,
                                                           offset: offset, reqLen: reqLen,
                                                           payloadData: payloadData)
                activeTunnel = .quic
            }
        }
        let bytes = max(response.count, payloadData?.count ?? 0)
        if bytes > 64 { updateSpeed(bytes: bytes, durationSeconds: CFAbsoluteTimeGetCurrent() - started) }
        return response
    }

    func executeLogout() { requestSessionControl(opcode: 0xDD) }
    func executeExit() { requestSessionControl(opcode: 0xDE) }

    private func requestSessionControl(opcode: UInt8) {
        guard !isLoading, !sessionToken.isEmpty else { return }
        isLoading = true
        watchdogTimer?.invalidate()
        reauthTask?.cancel()
        reauthTask = nil
        let token = sessionToken
        let generationAtStart = serverControlGeneration
        let candidates = [baseIP, AppConfig.shared.defaultLanIp, AppConfig.shared.defaultTsIp]
            .filter { !$0.isEmpty }
            .reduce(into: [String]()) { if !$0.contains($1) { $0.append($1) } }
        let label = opcode == 0xDD ? "LOGOUT" : "EXIT"
        log("[SESSION-CONTROL][TX] \(label) opcode=0x\(String(format: "%02X", opcode)) targets=\(candidates.joined(separator: ","))")

        Task {
            var acknowledged = false
            for ip in candidates {
                if await ZhiNetworkAuth.sendSessionControl(ip: ip,
                                                           authPort: AppConfig.shared.defaultAuthPort,
                                                           opcode: opcode, token: token,
                                                           timeoutSeconds: 3) {
                    acknowledged = true
                    log("[SESSION-CONTROL][ACK] Server echoed exact byte 0x\(String(format: "%02X", opcode)) from \(ip).")
                    break
                }
                log("[SESSION-CONTROL][NO-ACK] No matching 0x\(String(format: "%02X", opcode)) from \(ip).")
            }
            if self.serverControlGeneration != generationAtStart {
                self.isLoading = false
                return
            }
            if acknowledged {
                ZhiSessionStore.clear()
                canRestoreSession = false
                sessionToken = ""
                sessionNotice = opcode == 0xDD ? "Server đã xác nhận đăng xuất." : "Server đã xác nhận thoát phiên. iOS cần đóng app bằng app switcher."
            } else {
                _ = ZhiSessionStore.save(token: token, username: username, timeoutSeconds: timeoutSeconds)
                canRestoreSession = true
                resumePromptShown = false
                sessionNotice = "Chưa nhận được xác nhận từ server. Token được giữ an toàn để khôi phục khi có mạng."
            }
            stopLocalTunnels()
            isLoggedIn = false
            isLoading = false
            if opcode == 0xDE { isExitRequested = true }
            else {
                isExitRequested = false
                resumePromptShown = false
            }
        }
    }

    func handleServerControl(opcode: Int) {
        guard opcode == 0xDD || opcode == 0xDE else { return }
        let label = opcode == 0xDD ? "LOGOUT" : "EXIT"
        serverControlGeneration &+= 1
        log("[SESSION-CONTROL][SERVER-PUSH] Received 0x\(String(format: "%02X", opcode)) (\(label)); clearing local session.")
        watchdogTimer?.invalidate()
        reauthTask?.cancel()
        reauthTask = nil
        ZhiSessionStore.clear()
        canRestoreSession = false
        sessionToken = ""
        stopLocalTunnels()
        isLoggedIn = false
        isLoading = false
        if opcode == 0xDE {
            isExitRequested = true
            sessionNotice = "Server đã kết thúc phiên. Vuốt lên để đóng ứng dụng iPhone."
        } else {
            isExitRequested = false
            sessionNotice = "Server đã đăng xuất phiên này. Hãy đăng nhập lại."
        }
    }

    private func stopLocalTunnels() {
        watchdogTimer?.invalidate()
        watchdogTimer = nil
        ZhiKcpEngine.stopCore()
        quicTunnel.disconnect()
        fileList.removeAll()
        currentPath = "/"
        clipboardItem = nil
        activeTunnel = .none
        transferSpeed = "0 KB/s"
    }
}
