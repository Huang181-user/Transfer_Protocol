package com.example.transfer_server

import android.content.Context
import android.content.Intent
import android.os.Bundle
import android.provider.Settings
import androidx.activity.ComponentActivity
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
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import com.example.transfer_server.ui.theme.Transfer_serverTheme
import com.example.app.network.RealtimeLogger
import java.util.UUID

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        AppSecrets.init(this)
        NetworkConfig.LOCAL_IP = AppSecrets.LOCAL_IP
        NetworkConfig.TS_IP = AppSecrets.TS_IP
        NetworkConfig.AUTH_PORT = AppSecrets.AUTH_PORT
        NetworkConfig.SNI_DOMAIN = AppSecrets.SNI_DOMAIN
        NetworkConfig.MASTER_SYM_KEY = AppSecrets.MASTER_SYM_KEY
        val androidId = Settings.Secure.getString(contentResolver, Settings.Secure.ANDROID_ID)
        NetworkConfig.HW_ID = androidId ?: "UNKNOWN_ANDROID_DEVICE"
        val prefs = getSharedPreferences("HuangQuicPrefs", Context.MODE_PRIVATE)
        NetworkConfig.QUIC_USER = prefs.getString("user", "") ?: ""
        NetworkConfig.QUIC_PASS = prefs.getString("pass", "") ?: ""

        setContent { Transfer_serverTheme { Surface(modifier = Modifier.fillMaxSize()) { QuicSuperScreen() } } }
    }
}

@Composable
fun QuicSuperScreen() {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val appLogs by RealtimeLogger.appLogs.collectAsState()

    Column(Modifier.fillMaxSize().padding(24.dp), horizontalAlignment = Alignment.CenterHorizontally) {
        Text("ZHIAUTH V6.0 CLIENT (PURE C++)", style = MaterialTheme.typography.headlineMedium)
        Spacer(Modifier.height(10.dp))
        OutlinedTextField(NetworkConfig.LOCAL_IP, { NetworkConfig.LOCAL_IP = it }, label = { Text("IP LAN Server") }, modifier = Modifier.fillMaxWidth())
        OutlinedTextField(NetworkConfig.TS_IP, { NetworkConfig.TS_IP = it }, label = { Text("IP Tailscale Server") }, modifier = Modifier.fillMaxWidth())
        OutlinedTextField(NetworkConfig.QUIC_USER, { NetworkConfig.QUIC_USER = it }, label = { Text("Tài khoản") }, modifier = Modifier.fillMaxWidth())
        OutlinedTextField(NetworkConfig.QUIC_PASS, { NetworkConfig.QUIC_PASS = it }, label = { Text("Mật khẩu") }, visualTransformation = PasswordVisualTransformation(), modifier = Modifier.fillMaxWidth())

        Row(horizontalArrangement = Arrangement.spacedBy(16.dp), modifier = Modifier.padding(top = 16.dp)) {
            Button(onClick = {
                val prefs = context.getSharedPreferences("HuangQuicPrefs", Context.MODE_PRIVATE)
                prefs.edit().putString("user", NetworkConfig.QUIC_USER).putString("pass", NetworkConfig.QUIC_PASS).apply()
                scope.launch {
                    RealtimeLogger.i("AUTH", "Đang quét định tuyến mạng tối ưu...")

                    var bestIp = ""
                    withContext(Dispatchers.IO) {
                        bestIp = NetworkConfig.discoverBestRouteSync()
                    }
                    NetworkConfig.SERVER_IP = bestIp

                    if (bestIp == NetworkConfig.LOCAL_IP) {
                        RealtimeLogger.i("AUTH", "Định tuyến ưu tiên mạng LAN/Wi-Fi: $bestIp")
                    } else {
                        RealtimeLogger.w("AUTH", "Đảo tuyến sang mạng riêng ảo Tailscale: $bestIp")
                    }

                    if (NetworkConfig.SERVER_IP.isEmpty() || NetworkConfig.SERVER_IP == "NONE") {
                        RealtimeLogger.e("AUTH", "❌ Không có IP Server nào được cấu hình!")
                    } else {
                        RealtimeLogger.i("AUTH", "Đang gõ cửa UFW Server bằng MsQUIC C++...")

                        val result: String = withContext(Dispatchers.IO) {
                            val deviceIps = ZhiAuthNative.getDeviceIps().split("|")
                            val realLan = deviceIps.getOrNull(0) ?: "NONE"
                            val realTs = deviceIps.getOrNull(1) ?: "NONE"
                            RealtimeLogger.d("AUTH", "IP thật của điện thoại -> LAN: $realLan | TS: $realTs")
                            
                            // 🔥 TẠO & LƯU TOKEN VĨNH VIỄN THEO BẢN THIẾT KẾ
                            var token = prefs.getString("session_token", "") ?: ""
                            if (token.isEmpty()) {
                                token = UUID.randomUUID().toString().replace("-", "")
                                prefs.edit().putString("session_token", token).apply()
                            }

                            ZhiAuthNative.shutdownQuic()

                            val isQuicReady = ZhiAuthNative.initMsQuic(NetworkConfig.SERVER_IP, NetworkConfig.AUTH_PORT.toInt(), NetworkConfig.QUIC_PORT.toInt())
                            if (!isQuicReady) {
                                RealtimeLogger.e("AUTH", "❌ Lỗi chí mạng: Khởi tạo MsQUIC thất bại (Thiếu libmsquic.so hoặc mạng chưa sẵn sàng)!")
                                return@withContext "AUTH_FAILED_INIT"
                            }

                            // Đính kèm Token vào chuỗi Auth để ghim vào DB Server
                            val authPayload = "AUTH_REQ|USER:${NetworkConfig.QUIC_USER}|PASS:${NetworkConfig.QUIC_PASS}|LAN:$realLan|TS:$realTs|HWID:${NetworkConfig.HW_ID}|TOKEN:$token"
                            ZhiAuthNative.authMsQuic(authPayload)
                        }

                        if (result.startsWith("AUTH_SUCCESS")) {
                            val parts = result.split("|")
                            ZhiAuthNative.remoteRoot = parts[1]

                            // 🔥 MỞ KHÓA THUẬT TOÁN RADAR MTU
                            RealtimeLogger.i("RADAR", "Kích hoạt dò quét MTU tới $bestIp...")
                            val bestMtu = withContext(Dispatchers.IO) { ZhiAuthNative.discoverMtu(NetworkConfig.SERVER_IP) }
                            NetworkConfig.QUIC_MTU = bestMtu

                            ZhiAuthNative.initKcp(NetworkConfig.SERVER_IP, parts[3].toInt(), NetworkConfig.MASTER_SYM_KEY, bestMtu, parts[4].toInt(), parts[5].toInt(), parts[6].toInt(), parts[7].toInt(), parts[8].toInt(), parts[9].toInt())

                            context.startService(Intent(context, ZhiAuthService::class.java))
                            RealtimeLogger.i("AUTH", "✅ ĐĂNG NHẬP THÀNH CÔNG! Host: ${NetworkConfig.SERVER_IP} | MTU chốt: $bestMtu Bytes")
                        } else {
                            RealtimeLogger.e("AUTH", "❌ Lỗi đăng nhập: $result")
                        }
                    }
                }
            }) { Text("KẾT NỐI") }

            Button(onClick = {
                val prefs = context.getSharedPreferences("HuangQuicPrefs", Context.MODE_PRIVATE)
                val token = prefs.getString("session_token", "") ?: ""
                prefs.edit().clear().apply() // Xóa hết User, Pass, Token
                NetworkConfig.QUIC_USER = ""; NetworkConfig.QUIC_PASS = ""
                
                scope.launch {
                    withContext(Dispatchers.IO) {
                        // 🔥 BÁO CHO SERVER XÓA TOKEN VÀ ĐÓNG UFW TRƯỚC KHI TẮT APP
                        if (token.isNotEmpty() && NetworkConfig.SERVER_IP.isNotEmpty()) {
                            RealtimeLogger.i("AUTH", "Đang gửi lệnh LOGOUT_REQ để Server đóng tường lửa...")
                            ZhiAuthNative.initMsQuic(NetworkConfig.SERVER_IP, NetworkConfig.AUTH_PORT.toInt(), NetworkConfig.QUIC_PORT.toInt())
                            ZhiAuthNative.authMsQuic("LOGOUT_REQ|TOKEN:$token")
                        }
                        ZhiAuthNative.shutdownQuic()
                        ZhiAuthNative.shutdownKcp()
                    }
                    context.stopService(Intent(context, ZhiAuthService::class.java))
                    RealtimeLogger.i("AUTH", "👋 Đã đăng xuất! Server đã đóng cổng. Tiến trình ngầm đã bị triệt tiêu.")
                }
            }, colors = ButtonDefaults.buttonColors(containerColor = Color.Red)) { Text("ĐĂNG XUẤT") }
        }
        Spacer(Modifier.height(16.dp))
        Card(Modifier.fillMaxWidth().weight(1f), colors = CardDefaults.cardColors(containerColor = Color.DarkGray)) {
            Text(text = appLogs, modifier = Modifier.padding(16.dp).verticalScroll(rememberScrollState()), color = Color.Cyan, style = MaterialTheme.typography.bodySmall)
        }
    }
}
