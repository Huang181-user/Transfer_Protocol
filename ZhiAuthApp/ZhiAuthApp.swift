import SwiftUI
import UIKit

@main
struct ZhiAuthApp: App {
    @StateObject private var appState = AppState()
    @Environment(\.scenePhase) private var scenePhase

    var body: some Scene {
        WindowGroup {
            Group {
                if appState.isExitRequested {
                    VStack(spacing: 16) {
                        Image(systemName: "checkmark.seal.fill")
                            .font(.system(size: 48)).foregroundColor(.green)
                        Text("Phiên đã kết thúc").font(.title2).bold()
                        Text(appState.sessionNotice.isEmpty
                             ? "Đóng ứng dụng từ màn hình đa nhiệm của iPhone."
                             : appState.sessionNotice)
                            .multilineTextAlignment(.center)
                            .foregroundColor(.secondary)
                            .padding(.horizontal, 24)
                    }
                    .frame(maxWidth: .infinity, maxHeight: .infinity)
                    .background(Color(UIColor.systemBackground))
                } else if appState.isLoggedIn {
                    FileExplorerView().environmentObject(appState)
                } else {
                    LoginView().environmentObject(appState)
                }
            }
            .onOpenURL { appState.enqueueSharedFile(url: $0) }
            .onChange(of: scenePhase) { phase in
                if phase == .active { appState.handleAppForeground() }
            }
            .onReceive(NotificationCenter.default.publisher(for: NSNotification.Name("ZhiAuthLog"))) { note in
                if let message = note.object as? String { appState.log(message) }
            }
            .onReceive(NotificationCenter.default.publisher(for: NSNotification.Name("ZhiSessionControl"))) { note in
                if let code = note.object as? Int { appState.handleServerControl(opcode: code) }
            }
        }
    }
}
