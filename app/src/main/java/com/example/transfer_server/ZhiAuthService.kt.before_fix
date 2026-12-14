package com.example.transfer_server

import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Context
import android.content.Intent
import android.net.ConnectivityManager
import android.net.Network
import android.os.IBinder
import android.os.PowerManager
import androidx.core.app.NotificationCompat
import com.example.app.network.RealtimeLogger

class ZhiAuthService : Service() {
    private val TAG = "ZHI_SERVICE"
    private var wakeLock: PowerManager.WakeLock? = null
    private lateinit var connectivityManager: ConnectivityManager
    private lateinit var networkCallback: ConnectivityManager.NetworkCallback
    private var isInitialCallback = true

    override fun onCreate() {
        super.onCreate()
        val channelId = "ZhiAuth_Channel"
        val channel = NotificationChannel(channelId, "ZhiAuth Background", NotificationManager.IMPORTANCE_LOW)
        getSystemService(NotificationManager::class.java).createNotificationChannel(channel)
        
        val notification = NotificationCompat.Builder(this, channelId)
            .setContentTitle("ZhiAuth V6.0")
            .setContentText("Trục KCP C++ đang bảo vệ luồng dữ liệu...")
            .setSmallIcon(R.mipmap.ic_launcher)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .build()
        startForeground(1999, notification)

        val powerManager = getSystemService(Context.POWER_SERVICE) as PowerManager
        wakeLock = powerManager.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "ZhiAuth::KcpWakeLock")
        wakeLock?.acquire()

        connectivityManager = getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
        networkCallback = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(network: Network) {
                if (isInitialCallback) {
                    isInitialCallback = false
                    return
                }
                RealtimeLogger.w(TAG, "Phát hiện có sóng mạng hoặc đổi Wi-Fi! Đang Re-Auth UFW...")

                Thread {
                    // 🔥 CHỜ 2 GIÂY ĐỂ OS ANDROID CẬP NHẬT XONG BẢNG ĐỊNH TUYẾN ARP
                    Thread.sleep(2000)

                    NetworkConfig.SERVER_IP = NetworkConfig.discoverBestRouteSync()

                    val prefs = getSharedPreferences("HuangQuicPrefs", Context.MODE_PRIVATE)
                    val token = prefs.getString("session_token", "") ?: ""

                    if (token.isEmpty()) {
                        RealtimeLogger.e(TAG, "❌ Không tìm thấy Session Token, hãy đăng nhập lại!")
                        return@Thread
                    }

                    val realLan = ZhiAuthNative.getDeviceIps().split("|").getOrNull(0) ?: "NONE"
                    val realTs = ZhiAuthNative.getDeviceIps().split("|").getOrNull(1) ?: "NONE"
                    
                    // 🔥 BẮN LÊN GÓI ROAM_REQ VỚI TOKEN BẢO MẬT, KHÔNG BẮN PASSWORD NỮA
                    val authPayload = "ROAM_REQ|TOKEN:$token|LAN:$realLan|TS:$realTs|HWID:${NetworkConfig.HW_ID}"

                    ZhiAuthNative.shutdownQuic()
                    ZhiAuthNative.initMsQuic(NetworkConfig.SERVER_IP, NetworkConfig.AUTH_PORT.toInt(), NetworkConfig.QUIC_PORT.toInt())

                    val result = ZhiAuthNative.authMsQuic(authPayload)
                    if (result.startsWith("AUTH_SUCCESS")) {
                        RealtimeLogger.i(TAG, "✅ [ROAMING] Đã cập nhật IP mới vào Tường lửa Server. Đang nối lại Socket KCP...")
                        ZhiAuthNative.reconnectSocket()
                    } else {
                        RealtimeLogger.e(TAG, "❌ [ROAMING] Server từ chối Token hoặc chệch mã HWID!")
                    }
                }.start()
            }
            override fun onLost(network: Network) {
                RealtimeLogger.e(TAG, "Mất sóng mạng! Chờ C++ Core xử lý...")
            }
        }
        connectivityManager.registerDefaultNetworkCallback(networkCallback)
    }

    override fun onDestroy() {
        wakeLock?.takeIf { it.isHeld }?.release()
        connectivityManager.unregisterNetworkCallback(networkCallback)
        super.onDestroy()
    }

    override fun onBind(intent: Intent?): IBinder? = null
}
