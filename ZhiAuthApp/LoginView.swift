import SwiftUI
import UIKit
import Darwin

private func isTailscaleIPv4(_ address: String) -> Bool {
    let octets = address.split(separator: ".").compactMap { Int($0) }
    return octets.count == 4 && octets[0] == 100 && (64...127).contains(octets[1])
}

func getDeviceIPs() -> (lan: String, ts: String) {
    var lan = ""
    var ts = ""
    var firstAddress: UnsafeMutablePointer<ifaddrs>?
    guard getifaddrs(&firstAddress) == 0 else { return (lan, ts) }
    defer { if let firstAddress { freeifaddrs(firstAddress) } }

    var current = firstAddress
    while let entry = current?.pointee {
        current = entry.ifa_next
        guard let address = entry.ifa_addr, address.pointee.sa_family == UInt8(AF_INET) else { continue }
        let interfaceName = String(cString: entry.ifa_name)
        var host = [CChar](repeating: 0, count: Int(NI_MAXHOST))
        let result = getnameinfo(address, socklen_t(address.pointee.sa_len), &host,
                                 socklen_t(host.count), nil, 0, NI_NUMERICHOST)
        guard result == 0 else { continue }
        let ip = String(cString: host)
        if ip.hasPrefix("127.") || ip.hasPrefix("169.254.") { continue }
        if interfaceName == "en0" && lan.isEmpty {
            lan = ip
        }
        if interfaceName.hasPrefix("utun") && isTailscaleIPv4(ip) {
            ts = ip
        }
    }
    return (lan, ts)
}

struct LoginView: View {
    @EnvironmentObject var state: AppState
    @AppStorage("savedLanIP") private var lanIP = AppConfig.shared.defaultLanIp
    @AppStorage("savedTsIP") private var tsIP = AppConfig.shared.defaultTsIp
    @AppStorage("savedUser") private var username = AppConfig.shared.defaultUsername
    @State private var password = ""

    var body: some View {
        VStack(spacing: 14) {
            Text("ZhiAuth v6.0").font(.largeTitle).bold().padding(.top, 20)
            Text("KCP chính · QUIC dự phòng · CryptoBox theo tuyến server")
                .font(.caption).foregroundColor(.secondary)

            VStack(spacing: 10) {
                TextField("IP server LAN", text: $lanIP)
                    .textFieldStyle(.roundedBorder)
                    .keyboardType(.numbersAndPunctuation)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                TextField("IP server Tailscale", text: $tsIP)
                    .textFieldStyle(.roundedBorder)
                    .keyboardType(.numbersAndPunctuation)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                TextField("Username", text: $username)
                    .textFieldStyle(.roundedBorder)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                SecureField("Password", text: $password).textFieldStyle(.roundedBorder)
            }
            .padding(.horizontal, 24)

            if state.isLoading {
                ProgressView("Đang xác thực hoặc khôi phục phiên...").padding(.vertical, 4)
            }
            if !state.sessionNotice.isEmpty {
                Text(state.sessionNotice)
                    .font(.caption)
                    .foregroundColor(.orange)
                    .multilineTextAlignment(.center)
                    .padding(.horizontal, 20)
            }

            if state.canRestoreSession && !state.isLoading {
                Button("Thử khôi phục phiên đã lưu") { state.acceptSessionRestore() }
                    .font(.subheadline)
                    .padding(.top, 2)
            }

            Button(action: signIn) {
                Text("ĐĂNG NHẬP HỆ THỐNG")
                    .font(.headline).foregroundColor(.white).padding()
                    .frame(maxWidth: .infinity)
                    .background(state.isLoading ? Color.gray : Color.blue)
                    .cornerRadius(10)
            }
            .disabled(state.isLoading)
            .padding(.horizontal, 24)

            ScrollView {
                Text(state.logs)
                    .font(.system(size: 10, design: .monospaced))
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(10)
            }
            .background(Color.black.opacity(0.88))
            .foregroundColor(.green)
            .cornerRadius(10)
            .padding(.horizontal, 16)
            .padding(.bottom, 12)
        }
        .task { state.offerSessionRestore(lanServer: lanIP, tsServer: tsIP) }
        .alert("Khôi phục phiên cũ?", isPresented: $state.showRestorePrompt) {
            Button("Khôi phục") { state.acceptSessionRestore() }
            Button("Đăng nhập mới", role: .destructive) { state.declineSessionRestore() }
        } message: {
            Text("Đã tìm thấy token phiên an toàn. Tự khôi phục sau 5 giây nếu bạn chưa chọn.")
        }
    }

    private func signIn() {
        let cleanUser = username.trimmingCharacters(in: .whitespacesAndNewlines)
        username = cleanUser
        Task {
            await state.login(username: cleanUser, password: password,
                              lanServer: lanIP.trimmingCharacters(in: .whitespacesAndNewlines),
                              tsServer: tsIP.trimmingCharacters(in: .whitespacesAndNewlines))
            if state.isLoggedIn { password = "" }
        }
    }
}
