package com.example.transfer_server

import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Context
import android.content.Intent
import android.net.ConnectivityManager
import android.net.Network
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.os.SystemClock
import androidx.core.app.NotificationCompat
import com.example.app.network.RealtimeLogger
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean

class ZhiAuthService : Service() {
    private val tag = "ZHI_SERVICE"
    private lateinit var connectivityManager: ConnectivityManager
    private lateinit var networkCallback: ConnectivityManager.NetworkCallback
    private var wakeLock: PowerManager.WakeLock? = null
    private val mainHandler = Handler(Looper.getMainLooper())
    private val ioExecutor = Executors.newSingleThreadExecutor()
    private val reconnecting = AtomicBoolean(false)
    private var initialNetworkCallback = true
    @Volatile private var networkLostAt = 0L
    @Volatile private var pingFailures = 0

    private val controlPoll = object : Runnable {
        override fun run() {
            val code = runCatching { ZhiAuthNative.consumeSessionControl() }.getOrDefault(0)
            if (code == 0xDD || code == 0xDE) handleServerControl(code)
            else mainHandler.postDelayed(this, 250)
        }
    }

    private val watchdog = object : Runnable {
        override fun run() {
            if (reconnecting.get()) {
                mainHandler.postDelayed(this, 15000)
                return
            }
            ioExecutor.execute {
                val quicOk = runCatching { ZhiAuthNative.authMsQuic("AUTH_REQ|PING", 3) == "PONG" }
                    .getOrDefault(false)
                val kcpMisses = runCatching { ZhiAuthNative.getKcpPingMisses() }.getOrDefault(0)
                val kcpPending = runCatching { ZhiAuthNative.getKcpPendingSendCount() }.getOrDefault(0)
                // Linux treats a busy KCP send queue as evidence the KCP path is active.
                val kcpOk = kcpPending > 0 || kcpMisses < 2
                if (quicOk || kcpOk) {
                    pingFailures = 0
                } else {
                    pingFailures++
                    RealtimeLogger.w(tag, "Cả MsQuic PING và KCP ACK đều lỗi (${pingFailures}/2; KCP misses=$kcpMisses, pending=$kcpPending).")
                    if (pingFailures >= 2) {
                        pingFailures = 0
                        beginReauth("watchdog mất ACK")
                    }
                }
            }
            mainHandler.postDelayed(this, 15000)
        }
    }

    override fun onCreate() {
        super.onCreate()
        val channelId = "ZhiAuth_Channel"
        val channel = NotificationChannel(channelId, "ZhiAuth Background", NotificationManager.IMPORTANCE_LOW)
        getSystemService(NotificationManager::class.java).createNotificationChannel(channel)
        val notification = NotificationCompat.Builder(this, channelId)
            .setContentTitle("ZhiAuth")
            .setContentText("Đang giữ kết nối tới kho tệp")
            .setSmallIcon(R.mipmap.ic_launcher)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .build()
        startForeground(1999, notification)

        val powerManager = getSystemService(Context.POWER_SERVICE) as PowerManager
        wakeLock = powerManager.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "ZhiAuth::Session")
        wakeLock?.acquire()

        connectivityManager = getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
        networkCallback = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(network: Network) {
                if (initialNetworkCallback) {
                    initialNetworkCallback = false
                    return
                }
                RealtimeLogger.w(tag, "Mạng đã có lại/đổi tuyến; bắt đầu khôi phục token.")
                beginReauth("Android NetworkCallback onAvailable")
            }

            override fun onLost(network: Network) {
                if (networkLostAt == 0L) networkLostAt = SystemClock.elapsedRealtime()
                RealtimeLogger.w(tag, "Mất mạng; giữ token và bắt đầu thử khôi phục ngay trong timeout của phiên.")
                beginReauth("Android NetworkCallback onLost")
            }
        }
        connectivityManager.registerDefaultNetworkCallback(networkCallback)
        mainHandler.post(controlPoll)
        mainHandler.postDelayed(watchdog, 15000)
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int = START_STICKY

    private fun beginReauth(reason: String) {
        if (!reconnecting.compareAndSet(false, true)) return
        ioExecutor.execute {
            try {
                reauthUntilTimeout(reason)
            } finally {
                reconnecting.set(false)
            }
        }
    }

    private fun reauthUntilTimeout(reason: String) {
        val saved = SessionStore.load(this)
        if (saved == null) {
            RealtimeLogger.e(tag, "Không có token mã hóa để khôi phục phiên.")
            return
        }
        val start = if (networkLostAt > 0L) networkLostAt else SystemClock.elapsedRealtime()
        // Server keeps the resumable token through two equal timeout windows.
        val reconnectWindowMs = saved.timeoutSeconds * 2_000L
        val deadline = start + reconnectWindowMs
        RealtimeLogger.w(tag, "[RE-AUTH] Lý do=$reason; cửa sổ khôi phục tối đa=${saved.timeoutSeconds * 2}s (2 giai đoạn server); thử LAN trước rồi Tailscale.")

        while (SystemClock.elapsedRealtime() < deadline && !Thread.currentThread().isInterrupted) {
            val deviceIps = ZhiAuthNative.getDeviceIps().split("|")
            val lan = deviceIps.getOrElse(0) { "NONE" }
            val ts = deviceIps.getOrElse(1) { "NONE" }
            val payload = "ROAM_REQ|TOKEN:${saved.token}|LAN:$lan|TS:$ts|HWID:${NetworkConfig.HW_ID}|APP_CRYPTO_MODE:1"
            when (val attempt = AuthProtocol.authenticate(payload)) {
                is AuthAttempt.Success -> {
                    if (installTunnels(attempt.value, saved)) {
                        networkLostAt = 0L
                        pingFailures = 0
                        RealtimeLogger.i(tag, "[RE-AUTH] Đã khôi phục bằng token qua ${attempt.value.serverIp}.")
                        return
                    }
                }
                is AuthAttempt.Rejected -> {
                    RealtimeLogger.e(tag, "Server từ chối token; xóa phiên cũ và quay về đăng nhập.")
                    handleServerControl(0xDD)
                    return
                }
                AuthAttempt.Unavailable -> {
                    RealtimeLogger.w(tag, "[RE-AUTH] Chưa liên lạc được; thử lại sau 2 giây.")
                }
            }
            try {
                Thread.sleep(2000)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
                return
            }
        }
        RealtimeLogger.w(tag, "Hết cửa sổ reconnect ${saved.timeoutSeconds * 2}s; giữ token để lần mở app tiếp theo xác minh với server.")
    }

    private fun installTunnels(reply: AuthSuccess, previous: SessionRecord): Boolean {
        return try {
            ZhiAuthNative.remoteRoot = reply.remoteRoot
            ZhiAuthNative.shutdownQuic()
            val quicReady = ZhiAuthNative.initMsQuic(
                reply.serverIp, NetworkConfig.AUTH_PORT.toInt(), reply.quicPort
            )
            var mtu = ZhiAuthNative.discoverMtu(reply.serverIp)
            if (mtu < 576) mtu = 1280
            if (!reply.appCryptoEnabled && mtu > 1280) mtu = 1280

            ZhiAuthNative.shutdownKcp()
            val kcpReady = ZhiAuthNative.initKcp(
                reply.serverIp, reply.kcpPort, NetworkConfig.MASTER_SYM_KEY, mtu,
                reply.nodelay, reply.interval, reply.resend, reply.nc,
                reply.sndWnd, reply.rcvWnd, reply.appCryptoEnabled
            )
            if (!kcpReady) return false

            NetworkConfig.SERVER_IP = reply.serverIp
            NetworkConfig.QUIC_PORT = reply.quicPort.toString()
            NetworkConfig.KCP_PORT = reply.kcpPort.toString()
            NetworkConfig.QUIC_MTU = mtu
            NetworkConfig.SESSION_TIMEOUT_SECONDS = reply.timeoutSeconds
            ZhiAuthNative.resetKcpPrimary()
            SessionStore.save(this, previous.token, previous.username, reply.timeoutSeconds)
            if (!quicReady) RealtimeLogger.w(tag, "QUIC data chưa sẵn sàng; mount KCP tiếp tục và sẽ thử QUIC khi có kết nối.")
            true
        } catch (e: Exception) {
            RealtimeLogger.e(tag, "Không khởi tạo lại tunnel: ${e.message}")
            false
        }
    }

    private fun handleServerControl(code: Int) {
        if (code != 0xDD && code != 0xDE) return
        mainHandler.removeCallbacks(controlPoll)
        SessionStore.clear(this)
        NetworkConfig.QUIC_USER = ""
        NetworkConfig.QUIC_PASS = ""
        RealtimeLogger.w(tag, "Nhận lệnh server 0x${code.toString(16).uppercase()}; token đã xóa và tunnel đang dừng.")
        Thread({
            runCatching { ZhiAuthNative.shutdownKcp() }
            runCatching { ZhiAuthNative.shutdownQuic() }
            val intent = Intent(ACTION_SESSION_CONTROL)
                .setPackage(packageName)
                .putExtra(EXTRA_CONTROL_CODE, code)
            sendBroadcast(intent)
            stopSelf()
        }, "zhiauth-session-control").start()
    }

    override fun onDestroy() {
        mainHandler.removeCallbacks(controlPoll)
        mainHandler.removeCallbacks(watchdog)
        runCatching { connectivityManager.unregisterNetworkCallback(networkCallback) }
        wakeLock?.takeIf { it.isHeld }?.release()
        ioExecutor.shutdownNow()
        super.onDestroy()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    companion object {
        const val ACTION_SESSION_CONTROL = "com.example.transfer_server.SESSION_CONTROL"
        const val EXTRA_CONTROL_CODE = "control_code"
    }
}
