package com.example.transfer_server

import com.example.app.network.RealtimeLogger

data class AuthSuccess(
    val serverIp: String,
    val remoteRoot: String,
    val quicPort: Int,
    val kcpPort: Int,
    val nodelay: Int,
    val interval: Int,
    val resend: Int,
    val nc: Int,
    val sndWnd: Int,
    val rcvWnd: Int,
    val appCryptoEnabled: Boolean,
    val timeoutSeconds: Int
)

sealed class AuthAttempt {
    data class Success(val value: AuthSuccess) : AuthAttempt()
    data class Rejected(val response: String) : AuthAttempt()
    object Unavailable : AuthAttempt()
}

object AuthProtocol {
    private const val TAG = "AUTH_PROTOCOL"
    private const val DEFAULT_TIMEOUT_SECONDS = 120

    fun authenticate(payload: String): AuthAttempt {
        val routes = listOf(NetworkConfig.LOCAL_IP, NetworkConfig.TS_IP)
            .map { it.trim() }
            .filter { it.isNotEmpty() && it != "NONE" }
            .distinct()
        if (routes.isEmpty()) return AuthAttempt.Unavailable

        var serverRejected = false
        for (ip in routes) {
            RealtimeLogger.i(TAG, "Thử xác thực MsQuic qua $ip:${NetworkConfig.AUTH_PORT}")
            runCatching { ZhiAuthNative.shutdownQuic() }
            val ready = runCatching {
                ZhiAuthNative.initMsQuic(ip, NetworkConfig.AUTH_PORT.toInt(), 0)
            }.getOrDefault(false)
            if (!ready) {
                RealtimeLogger.w(TAG, "Không mở được kênh xác thực tới $ip; thử tuyến kế tiếp.")
                continue
            }

            // Match Linux routing timeouts: LAN gets 2s, Tailscale gets 8s.
            val timeoutSeconds = if (ip == NetworkConfig.LOCAL_IP.trim()) 2 else 8
            val response = runCatching { ZhiAuthNative.authMsQuic(payload, timeoutSeconds) }.getOrDefault("")
            if (response.startsWith("AUTH_SUCCESS|")) {
                val parsed = parseSuccess(ip, response)
                if (parsed != null) {
                    RealtimeLogger.i(TAG, "Xác thực thành công qua $ip; CryptoBox=${if (parsed.appCryptoEnabled) "ON" else "OFF"}, timeout=${parsed.timeoutSeconds}s")
                    return AuthAttempt.Success(parsed)
                }
                RealtimeLogger.e(TAG, "AUTH_SUCCESS từ $ip thiếu hoặc sai trường giao thức.")
            } else if (response == "AUTH_FAILED") {
                serverRejected = true
                RealtimeLogger.w(TAG, "Server từ chối token/đăng nhập qua $ip; vẫn thử tuyến còn lại.")
            } else {
                RealtimeLogger.w(TAG, "Không nhận phản hồi xác thực hợp lệ qua $ip (transport timeout/mất mạng).")
            }
            runCatching { ZhiAuthNative.shutdownQuic() }
        }
        return if (serverRejected) AuthAttempt.Rejected("AUTH_FAILED") else AuthAttempt.Unavailable
    }

    private fun parseSuccess(ip: String, response: String): AuthSuccess? {
        val p = response.split('|')
        if (p.size < 10 || p[0] != "AUTH_SUCCESS") return null
        return runCatching {
            AuthSuccess(
                serverIp = ip,
                remoteRoot = p[1],
                quicPort = p[2].toInt(),
                kcpPort = p[3].toInt(),
                nodelay = p[4].toInt(),
                interval = p[5].toInt(),
                resend = p[6].toInt(),
                nc = p[7].toInt(),
                sndWnd = p[8].toInt(),
                rcvWnd = p[9].toInt(),
                // Same response index/default as the Linux client: absent/unknown means ON.
                appCryptoEnabled = p.getOrNull(10) != "0",
                // Optional server extension. Older server responses omit this field.
                timeoutSeconds = p.getOrNull(11)?.toIntOrNull()?.coerceIn(1, 86400)
                    ?: DEFAULT_TIMEOUT_SECONDS
            )
        }.getOrNull()
    }
}
