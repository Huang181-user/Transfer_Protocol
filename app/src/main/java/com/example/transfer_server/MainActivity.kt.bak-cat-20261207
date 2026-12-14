package com.example.transfer_server

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.Bundle
import android.os.SystemClock
import android.provider.Settings
import androidx.activity.ComponentActivity
import androidx.activity.OnBackPressedCallback
import androidx.activity.compose.setContent
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.unit.dp
import androidx.lifecycle.lifecycleScope
import com.example.app.network.RealtimeLogger
import com.example.transfer_server.ui.theme.Transfer_serverTheme
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.security.SecureRandom
import java.util.concurrent.atomic.AtomicBoolean

class MainActivity : ComponentActivity() {
    var sessionActive by mutableStateOf(false)
    private val controlPending = AtomicBoolean(false)

    private val sessionControlReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            when (intent?.getIntExtra(ZhiAuthService.EXTRA_CONTROL_CODE, 0)) {
                0xDD -> {
                    sessionActive = false
                    NetworkConfig.QUIC_USER = ""
                    NetworkConfig.QUIC_PASS = ""
                    RealtimeLogger.w("SESSION", "Server thu hồi phiên (0xDD); quay về đăng nhập.")
                }
                0xDE -> {
                    sessionActive = false
                    RealtimeLogger.w("SESSION", "Server yêu cầu thoát (0xDE); đang đóng app.")
                    finishAndRemoveTask()
                }
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        AppSecrets.init(this)
        NetworkConfig.LOCAL_IP = AppSecrets.LOCAL_IP
        NetworkConfig.TS_IP = AppSecrets.TS_IP
        NetworkConfig.AUTH_PORT = AppSecrets.AUTH_PORT
        NetworkConfig.SNI_DOMAIN = AppSecrets.SNI_DOMAIN
        NetworkConfig.MASTER_SYM_KEY = AppSecrets.MASTER_SYM_KEY
        NetworkConfig.HW_ID = Settings.Secure.getString(contentResolver, Settings.Secure.ANDROID_ID)
            ?: "UNKNOWN_ANDROID_DEVICE"

        SessionStore.migrateLegacy(this)
        val prefs = getSharedPreferences("HuangQuicPrefs", Context.MODE_PRIVATE)
        NetworkConfig.QUIC_USER = SessionStore.load(this)?.username
            ?: prefs.getString("user", "").orEmpty()
        NetworkConfig.QUIC_PASS = ""
        registerReceiver(
            sessionControlReceiver,
            IntentFilter(ZhiAuthService.ACTION_SESSION_CONTROL),
            Context.RECEIVER_NOT_EXPORTED
        )

        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() = requestSessionControl(0xDE)
        })

        setContent {
            Transfer_serverTheme {
                Surface(modifier = Modifier.fillMaxSize()) { QuicSuperScreen() }
            }
        }
    }

    fun requestSessionControl(code: Int) {
        if (!controlPending.compareAndSet(false, true)) return
        lifecycleScope.launch {
            val record = SessionStore.load(this@MainActivity)
            val acknowledged = withContext(Dispatchers.IO) {
                record != null && NetworkConfig.SERVER_IP.isNotBlank() &&
                    runCatching { ZhiAuthNative.sendSessionControl(code, record.token) }.getOrDefault(false)
            }

            if (acknowledged) {
                SessionStore.clear(this@MainActivity)
                RealtimeLogger.i("SESSION", "Server xác nhận 0x${code.toString(16).uppercase()}; đã xóa token cục bộ.")
            } else if (record != null) {
                RealtimeLogger.w("SESSION", "Không nhận ACK 0x${code.toString(16).uppercase()}; giữ token mã hóa để khôi phục sau.")
            }

            withContext(Dispatchers.IO) {
                runCatching { ZhiAuthNative.shutdownKcp() }
                runCatching { ZhiAuthNative.shutdownQuic() }
            }
            stopService(Intent(this@MainActivity, ZhiAuthService::class.java))

            if (code == 0xDD && acknowledged) {
                sessionActive = false
                NetworkConfig.QUIC_USER = ""
                NetworkConfig.QUIC_PASS = ""
                controlPending.set(false)
            } else {
                finishAndRemoveTask()
            }
        }
    }

    override fun onDestroy() {
        runCatching { unregisterReceiver(sessionControlReceiver) }
        super.onDestroy()
    }
}

@Composable
fun QuicSuperScreen() {
    val context = LocalContext.current
    val activity = context as? MainActivity
    val scope = rememberCoroutineScope()
    val appLogs by RealtimeLogger.appLogs.collectAsState()
    var busy by remember { mutableStateOf(false) }
    var status by remember { mutableStateOf("") }
    var pendingSession by remember { mutableStateOf<SessionRecord?>(null) }
    var showRestoreDialog by remember { mutableStateOf(false) }
    var restoreSeconds by remember { mutableIntStateOf(5) }

    suspend fun installSession(reply: AuthSuccess, token: String, username: String): Boolean {
        val installed = withContext(Dispatchers.IO) {
            runCatching {
                ZhiAuthNative.remoteRoot = reply.remoteRoot
                ZhiAuthNative.shutdownQuic()
                val quicReady = ZhiAuthNative.initMsQuic(
                    reply.serverIp, NetworkConfig.AUTH_PORT.toInt(), reply.quicPort
                )
                if (!quicReady) RealtimeLogger.w("AUTH", "QUIC data chưa sẵn sàng; KCP thử chạy chính.")

                var mtu = ZhiAuthNative.discoverMtu(reply.serverIp)
                if (mtu < 576) mtu = 1280
                if (!reply.appCryptoEnabled && mtu > 1280) mtu = 1280
                ZhiAuthNative.shutdownKcp()
                val kcpReady = ZhiAuthNative.initKcp(
                    reply.serverIp, reply.kcpPort, NetworkConfig.MASTER_SYM_KEY, mtu,
                    reply.nodelay, reply.interval, reply.resend, reply.nc,
                    reply.sndWnd, reply.rcvWnd, reply.appCryptoEnabled
                )
                if (!kcpReady) throw IllegalStateException("Không khởi tạo được KCP.")
                mtu
            }.getOrElse {
                RealtimeLogger.e("AUTH", "Khởi tạo tunnel thất bại: ${it.message}")
                null
            }
        } ?: return false

        NetworkConfig.SERVER_IP = reply.serverIp
        NetworkConfig.QUIC_PORT = reply.quicPort.toString()
        NetworkConfig.KCP_PORT = reply.kcpPort.toString()
        NetworkConfig.QUIC_MTU = installed
        NetworkConfig.SESSION_TIMEOUT_SECONDS = reply.timeoutSeconds
        NetworkConfig.QUIC_USER = username
        NetworkConfig.QUIC_PASS = ""
        ZhiAuthNative.resetKcpPrimary()
        SessionStore.save(context, token, username, reply.timeoutSeconds)
        context.getSharedPreferences("HuangQuicPrefs", Context.MODE_PRIVATE)
            .edit().remove("pass").putString("user", username).apply()
        context.startForegroundService(Intent(context, ZhiAuthService::class.java))
        activity?.sessionActive = true
        status = "Đã kết nối tới ${reply.serverIp}; CryptoBox ${if (reply.appCryptoEnabled) "ON" else "OFF"}."
        RealtimeLogger.i("AUTH", "Đăng nhập/khôi phục thành công qua ${reply.serverIp}; MTU=$installed, timeout=${reply.timeoutSeconds}s.")
        return true
    }

    suspend fun restoreSession(record: SessionRecord) {
        if (busy) return
        busy = true
        pendingSession = record
        // Server retains a disconnected session for two equal timeout periods.
        val restoreWindowSeconds = record.timeoutSeconds * 2
        val deadline = SystemClock.elapsedRealtime() + restoreWindowSeconds * 1000L
        val deviceIps = withContext(Dispatchers.IO) { ZhiAuthNative.getDeviceIps().split("|") }
        val payload = "ROAM_REQ|TOKEN:${record.token}|LAN:${deviceIps.getOrElse(0) { "NONE" }}|TS:${deviceIps.getOrElse(1) { "NONE" }}|HWID:${NetworkConfig.HW_ID}|APP_CRYPTO_MODE:1"
        status = "Đang khôi phục phiên cũ trong tối đa ${restoreWindowSeconds}s..."
        while (SystemClock.elapsedRealtime() < deadline) {
            when (val attempt = withContext(Dispatchers.IO) { AuthProtocol.authenticate(payload) }) {
                is AuthAttempt.Success -> {
                    if (installSession(attempt.value, record.token, record.username)) {
                        pendingSession = null
                        busy = false
                        return
                    }
                }
                is AuthAttempt.Rejected -> {
                    SessionStore.clear(context)
                    pendingSession = null
                    NetworkConfig.QUIC_USER = ""
                    status = "Server không còn chấp nhận phiên cũ; đăng nhập lại bằng mật khẩu."
                    RealtimeLogger.w("SESSION", "Token cũ hết hiệu lực; đã xóa và giữ màn hình đăng nhập.")
                    busy = false
                    return
                }
                AuthAttempt.Unavailable -> {
                    delay(2000)
                }
            }
        }
        status = "Chưa nối lại được trong ${restoreWindowSeconds}s. Token vẫn được giữ; có thể thử lại."
        RealtimeLogger.w("SESSION", status)
        busy = false
    }

    suspend fun loginNewSession() {
        if (busy) return
        val username = NetworkConfig.QUIC_USER.trim()
        val password = NetworkConfig.QUIC_PASS
        if (username.isEmpty() || password.isEmpty()) {
            status = "Nhập tài khoản và mật khẩu trước."
            return
        }
        busy = true
        val token = ByteArray(32).also { SecureRandom().nextBytes(it) }
            .joinToString("") { (it.toInt() and 0xff).toString(16).padStart(2, '0') }
        val ips = ZhiAuthNative.getDeviceIps().split("|")
        val payload = "AUTH_REQ|USER:$username|PASS:$password|LAN:${ips.getOrElse(0) { "NONE" }}|TS:${ips.getOrElse(1) { "NONE" }}|HWID:${NetworkConfig.HW_ID}|TOKEN:$token|APP_CRYPTO_MODE:1"
        status = "Đang xác thực qua LAN rồi tới Tailscale..."
        when (val attempt = withContext(Dispatchers.IO) { AuthProtocol.authenticate(payload) }) {
            is AuthAttempt.Success -> {
                if (!installSession(attempt.value, token, username)) status = "Server đã xác thực nhưng không mở được tunnel."
            }
            is AuthAttempt.Rejected -> status = "Server từ chối đăng nhập. Kiểm tra tài khoản/mật khẩu."
            AuthAttempt.Unavailable -> status = "Không liên lạc được server; thử lại khi mạng ổn định."
        }
        NetworkConfig.QUIC_PASS = ""
        busy = false
    }

    LaunchedEffect(Unit) {
        val saved = SessionStore.load(context)
        if (saved != null && activity?.sessionActive != true) {
            pendingSession = saved
            NetworkConfig.QUIC_USER = saved.username
            showRestoreDialog = true
            for (seconds in 5 downTo 1) {
                restoreSeconds = seconds
                delay(1000)
                if (!showRestoreDialog) return@LaunchedEffect
            }
            if (showRestoreDialog) {
                showRestoreDialog = false
                restoreSession(saved)
            }
        }
    }

    if (showRestoreDialog && pendingSession != null) {
        AlertDialog(
            onDismissRequest = {},
            title = { Text("Khôi phục phiên?") },
            text = { Text("Phiên cũ còn được lưu an toàn. Chọn khôi phục trong $restoreSeconds giây; hết giờ app tự chọn Có.") },
            confirmButton = {
                TextButton(onClick = {
                    val saved = pendingSession
                    showRestoreDialog = false
                    if (saved != null) scope.launch { restoreSession(saved) }
                }) { Text("CÓ, KHÔI PHỤC") }
            },
            dismissButton = {
                TextButton(onClick = {
                    SessionStore.clear(context)
                    pendingSession = null
                    showRestoreDialog = false
                    NetworkConfig.QUIC_USER = ""
                    NetworkConfig.QUIC_PASS = ""
                    status = "Đã bỏ phiên cũ; đăng nhập lại bằng tài khoản/mật khẩu."
                }) { Text("KHÔNG") }
            }
        )
    }

    Column(Modifier.fillMaxSize().padding(24.dp), horizontalAlignment = Alignment.CenterHorizontally) {
        Text("ZHIAUTH ANDROID CLIENT", style = MaterialTheme.typography.headlineMedium)
        Spacer(Modifier.height(10.dp))
        OutlinedTextField(NetworkConfig.LOCAL_IP, { NetworkConfig.LOCAL_IP = it }, label = { Text("IP LAN Server") }, modifier = Modifier.fillMaxWidth())
        OutlinedTextField(NetworkConfig.TS_IP, { NetworkConfig.TS_IP = it }, label = { Text("IP Tailscale Server") }, modifier = Modifier.fillMaxWidth())

        if (activity?.sessionActive != true) {
            OutlinedTextField(NetworkConfig.QUIC_USER, { NetworkConfig.QUIC_USER = it }, label = { Text("Tài khoản") }, modifier = Modifier.fillMaxWidth())
            OutlinedTextField(NetworkConfig.QUIC_PASS, { NetworkConfig.QUIC_PASS = it }, label = { Text("Mật khẩu") }, visualTransformation = PasswordVisualTransformation(), modifier = Modifier.fillMaxWidth())
            Row(horizontalArrangement = Arrangement.spacedBy(12.dp), modifier = Modifier.padding(top = 16.dp)) {
                Button(enabled = !busy, onClick = {
                    val saved = pendingSession
                    scope.launch { if (saved != null) restoreSession(saved) else loginNewSession() }
                }) { Text(if (busy) "ĐANG KẾT NỐI..." else if (pendingSession != null) "KHÔI PHỤC" else "KẾT NỐI") }
                if (pendingSession != null) {
                    OutlinedButton(enabled = !busy, onClick = {
                        SessionStore.clear(context)
                        pendingSession = null
                        status = "Đã bỏ phiên cũ; đăng nhập bằng tài khoản/mật khẩu."
                    }) { Text("BỎ PHIÊN CŨ") }
                }
            }
        } else {
            Text("Đã đăng nhập: ${NetworkConfig.QUIC_USER}", modifier = Modifier.padding(16.dp))
            Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                Button(onClick = { activity?.requestSessionControl(0xDD) }, colors = ButtonDefaults.buttonColors(containerColor = Color.Red)) { Text("ĐĂNG XUẤT") }
                OutlinedButton(onClick = { activity?.requestSessionControl(0xDE) }) { Text("THOÁT APP") }
            }
        }
        if (status.isNotBlank()) Text(status, modifier = Modifier.padding(top = 8.dp), style = MaterialTheme.typography.bodySmall)
        Spacer(Modifier.height(16.dp))
        Card(Modifier.fillMaxWidth().weight(1f), colors = CardDefaults.cardColors(containerColor = Color.DarkGray)) {
            Text(text = appLogs, modifier = Modifier.padding(16.dp).verticalScroll(rememberScrollState()), color = Color.Cyan, style = MaterialTheme.typography.bodySmall)
        }
    }
}
