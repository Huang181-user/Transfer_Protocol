#include <jni.h>
#include <string>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <map>
#include <vector>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <android/log.h>
#include "ikcp.h"
#include "crypto_box.h"
#include "rpc_quic/msquic_client.h"
#include "system/sys_utils.hpp"
#include "rpc_client/vfs_packet.h"

// 🚀 HỆ THỐNG LOG THỜI GIAN THỰC ĐẾN TỪNG MILISECOND
static void real_log(int prio, const char* fmt, ...) {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    char buf[4096]; va_list args; va_start(args, fmt); vsnprintf(buf, sizeof(buf), fmt, args); va_end(args);
    __android_log_print(prio, "HUANG_C++_CORE", "[%lld ms] %s", (long long)ms, buf);
}
#define LOGI(...) real_log(ANDROID_LOG_INFO, __VA_ARGS__)
#define LOGE(...) real_log(ANDROID_LOG_ERROR, __VA_ARGS__)
#define LOGW(...) real_log(ANDROID_LOG_WARN, __VA_ARGS__)

static int g_socket_fd = -1;
static ikcpcb* g_kcp = nullptr;
static std::string g_master_key;
static struct sockaddr_in g_server_addr;

static std::thread g_recv_thread, g_update_thread, g_ping_thread;
std::atomic<bool> g_running{false};
static std::atomic<uint8_t> g_session_control_code{0};
static std::atomic<bool> g_app_crypto_enabled{true};
static std::atomic<uint32_t> g_kcp_ping_misses{0};
static std::atomic<uint32_t> g_req_id{0};
static uint32_t g_client_id = 0;
static std::mutex g_kcp_mutex;

// 🔥 XÓA CHỮ STATIC ĐỂ LUỒNG QUIC CÓ THỂ XÀI KÉ KHO PROMISE NÀY
struct RequestWait { std::vector<uint8_t> data; bool done = false; bool success = true; std::condition_variable cv; };
std::map<uint64_t, std::shared_ptr<RequestWait>> g_pending_requests;
std::mutex g_promise_mutex;

static int udp_output(const char *buf, int len, ikcpcb *kcp, void *user) {
    if (g_socket_fd >= 0) {
        ssize_t sent = sendto(g_socket_fd, buf, len, 0, (struct sockaddr*)&g_server_addr, sizeof(g_server_addr));
        if (sent < 0) {
            LOGE("❌ [UDP-OUT] LỖI GỬI MẠNG: %s (errno=%d)", strerror(errno), errno);
        }
    }
    return 0;
}


static void process_server_cipher(const std::vector<uint8_t>& cipher) {
    std::vector<uint8_t> plain;
    if (g_app_crypto_enabled.load()) {
        if (!CryptoBox::decrypt_payload(cipher, g_master_key, plain)) return;
    } else {
        plain = cipher;
    }
    if (plain.size() < 27) return;

    uint32_t magic = 0;
    memcpy(&magic, plain.data(), sizeof(magic));
    if (magic != 0x5A484941) return;

    const uint8_t opcode = plain[4];
    if (opcode == 0xDD || opcode == 0xDE) {
        g_session_control_code.store(opcode);
        LOGW("[SESSION] Nhận mã điều khiển 0x%02X từ server.", opcode);
        return;
    }

    uint64_t sess_id = 0;
    memcpy(&sess_id, plain.data() + 5, sizeof(sess_id));
    if (sess_id == 0) return;
    std::lock_guard<std::mutex> lock(g_promise_mutex);
    auto it = g_pending_requests.find(sess_id);
    if (it == g_pending_requests.end()) return;

    if (opcode == 0xFF) {
        LOGE("💀 [UDP-RECV] Server trả OP_ERROR cho SessionID %llu",
             static_cast<unsigned long long>(sess_id));
        it->second->success = false;
    } else {
        it->second->success = true;
        it->second->data.assign(plain.begin() + 27, plain.end());
    }
    it->second->done = true;
    it->second->cv.notify_all();
}

static void kcp_ping_loop() {
    while (g_running) {
        for (int i = 0; i < 150 && g_running; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!g_running) break;

        const uint64_t sid = (static_cast<uint64_t>(g_client_id) << 32) | (++g_req_id);
        std::vector<uint8_t> pkt(27, 0);
        const uint32_t magic = 0x5A484941;
        memcpy(pkt.data(), &magic, sizeof(magic));
        pkt[4] = 0x00; // OP_PING
        memcpy(pkt.data() + 5, &sid, sizeof(sid));

        std::vector<uint8_t> cipher;
        if (g_app_crypto_enabled.load()) {
            if (!CryptoBox::encrypt_payload(pkt, g_master_key, cipher)) continue;
        } else {
            cipher = pkt;
        }

        auto waiter = std::make_shared<RequestWait>();
        {
            std::lock_guard<std::mutex> lock(g_promise_mutex);
            // Giống Linux: bỏ lượt ping nếu đang có RPC chờ phản hồi.
            if (!g_pending_requests.empty()) continue;
            g_pending_requests[sid] = waiter;
        }

        ssize_t sent = -1;
        {
            std::lock_guard<std::mutex> lock(g_kcp_mutex);
            if (g_running && g_socket_fd >= 0) {
                sent = sendto(g_socket_fd, cipher.data(), cipher.size(), 0,
                              reinterpret_cast<struct sockaddr*>(&g_server_addr),
                              sizeof(g_server_addr));
            }
        }

        if (sent < 0 || static_cast<size_t>(sent) != cipher.size()) {
            std::lock_guard<std::mutex> lock(g_promise_mutex);
            g_pending_requests.erase(sid);
            LOGW("⚠️ [UDP-PING] Không gửi được ping.");
            continue;
        }

        std::unique_lock<std::mutex> lock(g_promise_mutex);
        waiter->cv.wait_for(lock, std::chrono::seconds(5),
                            [&] { return waiter->done || !g_running; });
        const bool acked = g_running && waiter->done && waiter->success;
        g_pending_requests.erase(sid);

        if (acked) {
            g_kcp_ping_misses.store(0);
            LOGI("✅ [UDP-PING] Nhận ACK cho SessionID %llu",
                 static_cast<unsigned long long>(sid));
        } else if (g_running) {
            g_kcp_ping_misses.fetch_add(1);
            LOGW("⏰ [UDP-PING] Hết 5 giây mà chưa nhận ACK cho SessionID %llu",
                 static_cast<unsigned long long>(sid));
        }
    }
}

static void kcp_update_loop() {
    while (g_running) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::lock_guard<std::mutex> lock(g_kcp_mutex);
        if (g_kcp && g_running) {
            uint32_t current_clock =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()
                ).count() & 0xFFFFFFFF;
            ikcp_update(g_kcp, current_clock);
        }
    }
}

static void kcp_recv_loop() {
    uint8_t buf[65535];
    LOGI("🎧 [KCP-RECV] Bắt đầu luồng lắng nghe UDP trên Socket fd = %d...", g_socket_fd);

    while (g_running) {
        struct timeval tv{0, 100000}; setsockopt(g_socket_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        struct sockaddr_in src; socklen_t len = sizeof(src);
        int n = recvfrom(g_socket_fd, buf, sizeof(buf), 0, (struct sockaddr*)&src, &len);

        // Rổ đựng dữ liệu thô rút ra từ KCP
        std::vector<std::vector<uint8_t>> ready_packets;

        if (n > 0) {
            std::lock_guard<std::mutex> lock(g_kcp_mutex); // 🔒 Khóa KCP lại xử lý chớp nhoáng
            if (g_kcp && g_running) {
                const int input_result = ikcp_input(g_kcp, (const char*)buf, n);
                if (input_result < 0) {
                    // Gói UDP ping/ACK thô không phải segment KCP.
                    ready_packets.emplace_back(buf, buf + n);
                } else {
                    while (true) {
                        int p_size = ikcp_peeksize(g_kcp);
                        if (p_size < 0) break;

                        std::vector<uint8_t> kcp_payload(p_size);
                        int r_len = ikcp_recv(g_kcp, (char*)kcp_payload.data(), p_size);
                        if (r_len > 0) ready_packets.push_back(std::move(kcp_payload));
                    }
                }
            }
        } // 🔓 Ổ khóa g_kcp_mutex đã được MỞ TỰ ĐỘNG ở đây, nhường đường cho kcp_update_loop!

        // 🔥 XỬ LÝ GIẢI MÃ VÀ NHẢ KẾT QUẢ Ở NGOÀI KHÓA
        for (const auto& cipher : ready_packets) process_server_cipher(cipher);
    }
    LOGI("🛑 [KCP-RECV] Luồng lắng nghe UDP đã đóng hoàn toàn.");
}

std::vector<uint8_t> build_vfs_packet(uint8_t opcode, uint64_t session_id, uint64_t offset, uint32_t data_len, const char* c_path, jbyte* c_data) {
    uint16_t path_len = strlen(c_path);
    std::vector<uint8_t> pkt; pkt.reserve(27 + path_len + data_len); uint32_t magic = 0x5A484941;
    pkt.insert(pkt.end(), (uint8_t*)&magic, ((uint8_t*)&magic) + 4);
    pkt.push_back(opcode);
    pkt.insert(pkt.end(), (uint8_t*)&session_id, ((uint8_t*)&session_id) + 8);
    pkt.insert(pkt.end(), (uint8_t*)&offset, ((uint8_t*)&offset) + 8);
    pkt.insert(pkt.end(), (uint8_t*)&data_len, ((uint8_t*)&data_len) + 4);
    pkt.insert(pkt.end(), (uint8_t*)&path_len, ((uint8_t*)&path_len) + 2);
    pkt.insert(pkt.end(), c_path, c_path + path_len);
    if (c_data && data_len > 0 && opcode != 0x03) pkt.insert(pkt.end(), c_data, c_data + data_len);
    return pkt;
}

extern "C" JNIEXPORT jint JNICALL Java_com_example_transfer_1server_ZhiAuthNative_discoverMtu(JNIEnv *env, jobject thiz, jstring ip) {
    const char* c_ip = env->GetStringUTFChars(ip, 0); int mtu = SysUtils::discover_best_huang_mtu(c_ip); env->ReleaseStringUTFChars(ip, c_ip); return mtu;
}

extern "C" JNIEXPORT jstring JNICALL Java_com_example_transfer_1server_ZhiAuthNative_getDeviceIps(JNIEnv *env, jobject thiz) {
    std::string lan = "NONE", ts = "NONE"; SysUtils::auto_detect_ips(lan, ts);
    if (lan.empty()) lan = "NONE"; if (ts.empty()) ts = "NONE";
    std::string res = lan + "|" + ts; return env->NewStringUTF(res.c_str());
}

extern "C" JNIEXPORT jboolean JNICALL Java_com_example_transfer_1server_ZhiAuthNative_initMsQuic(JNIEnv *env, jobject thiz, jstring ip, jint auth_port, jint data_port) {
    const char* c_ip = env->GetStringUTFChars(ip, 0); bool res = MsQuicClient::initialize(c_ip, auth_port, data_port); env->ReleaseStringUTFChars(ip, c_ip); return res ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jstring JNICALL Java_com_example_transfer_1server_ZhiAuthNative_authMsQuic(JNIEnv *env, jobject thiz, jstring payload, jint timeout_sec) {
    const char* c_payload = env->GetStringUTFChars(payload, 0);
    std::string res = MsQuicClient::auth_sync(c_payload, timeout_sec);
    env->ReleaseStringUTFChars(payload, c_payload);
    return env->NewStringUTF(res.c_str());
}

extern "C" JNIEXPORT void JNICALL Java_com_example_transfer_1server_ZhiAuthNative_shutdownQuic(JNIEnv *env, jobject thiz) { MsQuicClient::shutdown(); }

extern "C" JNIEXPORT jint JNICALL Java_com_example_transfer_1server_ZhiAuthNative_consumeSessionControl(JNIEnv *env, jobject thiz) {
    return static_cast<jint>(g_session_control_code.exchange(0));
}

extern "C" JNIEXPORT jint JNICALL Java_com_example_transfer_1server_ZhiAuthNative_getKcpPingMisses(JNIEnv *env, jobject thiz) {
    return static_cast<jint>(g_kcp_ping_misses.load());
}

extern "C" JNIEXPORT jint JNICALL Java_com_example_transfer_1server_ZhiAuthNative_getKcpPendingSendCount(JNIEnv *env, jobject thiz) {
    std::lock_guard<std::mutex> lock(g_kcp_mutex);
    return g_running && g_kcp ? ikcp_waitsnd(g_kcp) : 0;
}

extern "C" JNIEXPORT jboolean JNICALL Java_com_example_transfer_1server_ZhiAuthNative_sendSessionControl(JNIEnv *env, jobject thiz, jint opcode, jstring token) {
    if ((opcode != 0xDD && opcode != 0xDE) || token == nullptr) return JNI_FALSE;
    const char* raw_token = env->GetStringUTFChars(token, nullptr);
    if (!raw_token) return JNI_FALSE;
    std::string request(1, static_cast<char>(opcode));
    request += "|TOKEN:";
    request += raw_token;
    env->ReleaseStringUTFChars(token, raw_token);
    const std::string reply = MsQuicClient::auth_sync(request, 3);
    const bool acknowledged = reply.size() == 1 && static_cast<uint8_t>(reply[0]) == static_cast<uint8_t>(opcode);
    LOGI("[SESSION-CONTROL] Sent 0x%02X; server ACK=%s", opcode, acknowledged ? "yes" : "no");
    return acknowledged ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL Java_com_example_transfer_1server_ZhiAuthNative_shutdownKcp(JNIEnv *env, jobject thiz);

extern "C" JNIEXPORT jboolean JNICALL Java_com_example_transfer_1server_ZhiAuthNative_initKcp(JNIEnv *env, jobject thiz, jstring serverIp, jint port, jstring masterKey, jint mtu, jint nodelay, jint interval, jint resend, jint nc, jint sndWnd, jint rcvWnd, jboolean appCryptoEnabled) {
    LOGI("🚀 [KCP-INIT] YÊU CẦU NỔ MÁY C++ KCP ENGINE...");
    if (g_running) Java_com_example_transfer_1server_ZhiAuthNative_shutdownKcp(env, thiz);
    g_session_control_code.store(0);
    g_kcp_ping_misses.store(0);
    g_app_crypto_enabled.store(appCryptoEnabled == JNI_TRUE);
    g_client_id = (uint32_t)(std::chrono::system_clock::now().time_since_epoch().count() & 0xFFFFFFFF) ?: 1;

    const char *ip = env->GetStringUTFChars(serverIp, 0);
    const char *c_mk = env->GetStringUTFChars(masterKey, 0);
    g_master_key = std::string(c_mk);

    CryptoBox::initialize();
    g_socket_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    int rcv_buf = 16777216; setsockopt(g_socket_fd, SOL_SOCKET, SO_RCVBUF, &rcv_buf, sizeof(rcv_buf));
    memset(&g_server_addr, 0, sizeof(g_server_addr)); g_server_addr.sin_family = AF_INET; g_server_addr.sin_port = htons(port); inet_pton(AF_INET, ip, &g_server_addr.sin_addr);
    g_kcp = ikcp_create(0x11223344, nullptr); g_kcp->output = udp_output;

    // 🔥 BƠM DOPING: Bật chế độ Streaming! KCP sẽ tự động gom các mảnh vụn
    // lại cho vừa khít MTU (1200), tiết kiệm tối đa băng thông giáp lưng.
    g_kcp->stream = 0;

    // 🔥 ĐÃ VÁ LỖI MTU Ở ĐÂY
    int safe_mtu = (mtu > 100) ? (mtu - 56) : 1350;
    ikcp_nodelay(g_kcp, nodelay, interval, resend, nc); ikcp_wndsize(g_kcp, sndWnd, rcvWnd); ikcp_setmtu(g_kcp, safe_mtu);
    g_running = true; g_recv_thread = std::thread(kcp_recv_loop); g_update_thread = std::thread(kcp_update_loop); g_ping_thread = std::thread(kcp_ping_loop);
    LOGI("🔥 [KCP-INIT] ĐÃ LÊN NÒNG! Đích: %s:%d | MTU: %d", ip, port, safe_mtu);

    env->ReleaseStringUTFChars(serverIp, ip);
    env->ReleaseStringUTFChars(masterKey, c_mk);
    return JNI_TRUE;
}

// 🔥 Thêm jboolean is_async vào cuối
extern "C" JNIEXPORT jbyteArray JNICALL Java_com_example_transfer_1server_ZhiAuthNative_sendRawKcp(JNIEnv *env, jobject thiz, jbyte opcode, jstring path, jlong offset, jint reqLen, jbyteArray data, jboolean is_async) {
    if (!g_running) return nullptr;
    const char *c_path = env->GetStringUTFChars(path, 0); jbyte* c_data = data ? env->GetByteArrayElements(data, 0) : nullptr;
    uint32_t data_len = data ? env->GetArrayLength(data) : (opcode == 0x03 ? reqLen : 0);
    uint64_t sid = ((uint64_t)g_client_id << 32) | (++g_req_id);

    std::vector<uint8_t> pkt = build_vfs_packet(opcode, sid, offset, data_len, c_path, c_data);
    env->ReleaseStringUTFChars(path, c_path); if (data) env->ReleaseByteArrayElements(data, c_data, JNI_ABORT);

    std::vector<uint8_t> cipher;
    if (g_app_crypto_enabled.load()) {
        if (!CryptoBox::encrypt_payload(pkt, g_master_key, cipher)) return nullptr;
    } else {
        cipher = pkt;
    }

    // 🚀 NẾU BẬT CỜ ASYNC -> BẮN LÊN MẠNG XONG RÚT LUI NGAY (KHÔNG CHỜ)
    if (is_async) {
        std::lock_guard<std::mutex> lock(g_kcp_mutex);
        if (opcode == 0x00) {
            if (g_socket_fd >= 0)
                sendto(g_socket_fd, cipher.data(), cipher.size(), 0,
                       reinterpret_cast<struct sockaddr*>(&g_server_addr), sizeof(g_server_addr));
        } else if (g_kcp) {
            ikcp_send(g_kcp, (const char*)cipher.data(), cipher.size());
            ikcp_flush(g_kcp);
        }
        return env->NewByteArray(1);
    }

    // NẾU LÀ SYNC -> Giữ nguyên logic chờ 30 giây như nãy tui đưa
    auto waiter = std::make_shared<RequestWait>();
    { std::lock_guard<std::mutex> lock(g_promise_mutex); g_pending_requests[sid] = waiter; }

    bool sent = false;
    {
        std::lock_guard<std::mutex> lock(g_kcp_mutex);
        if (opcode == 0x00 && g_socket_fd >= 0) {
            const ssize_t n = sendto(g_socket_fd, cipher.data(), cipher.size(), 0,
                                     reinterpret_cast<struct sockaddr*>(&g_server_addr),
                                     sizeof(g_server_addr));
            sent = n >= 0 && static_cast<size_t>(n) == cipher.size();
        } else if (g_kcp) {
            sent = ikcp_send(g_kcp, (const char*)cipher.data(), cipher.size()) >= 0;
            if (sent) ikcp_flush(g_kcp);
        }
    }
    if (!sent) {
        std::lock_guard<std::mutex> lock(g_promise_mutex);
        g_pending_requests.erase(sid);
        return nullptr;
    }

    std::unique_lock<std::mutex> wait_lock(g_promise_mutex);
    const auto timeout = std::chrono::seconds((opcode == 0x03 || opcode == 0x04) ? 30 : 5);
    if (waiter->cv.wait_for(wait_lock, timeout, [&]{ return waiter->done; })) {
        g_pending_requests.erase(sid);
        if (!waiter->success) return nullptr;
        jbyteArray ret = env->NewByteArray(waiter->data.size());
        if (!waiter->data.empty()) env->SetByteArrayRegion(ret, 0, waiter->data.size(), (jbyte*)waiter->data.data());
        return ret;
    } else {
        LOGE("⏰ [KCP-SEND] Hết thời gian chờ phản hồi cho SessionID %llu", sid);
        g_pending_requests.erase(sid);
        return nullptr;
    }
}

// 🔥 HÀM ĐẶC TRỊ CHO QUIC VFS ĐỂ TRÁNH DEADLOCK (CŨNG DÙNG CHUNG KHO PROMISE CỦA KCP)
// 🔥 Tương tự, thêm jboolean is_async
extern "C" JNIEXPORT jbyteArray JNICALL Java_com_example_transfer_1server_ZhiAuthNative_sendRawQuic(JNIEnv *env, jobject thiz, jbyte opcode, jstring path, jlong offset, jint reqLen, jbyteArray data, jboolean is_async) {
    if (!g_running) return nullptr;
    const char *c_path = env->GetStringUTFChars(path, 0);
    jbyte* c_data = data ? env->GetByteArrayElements(data, 0) : nullptr;
    uint32_t data_len = data ? env->GetArrayLength(data) : (opcode == 0x03 ? reqLen : 0);
    uint64_t sid = ((uint64_t)g_client_id << 32) | (++g_req_id);

    std::vector<uint8_t> pkt = build_vfs_packet(opcode, sid, offset, data_len, c_path, c_data);
    env->ReleaseStringUTFChars(path, c_path);
    if (data) env->ReleaseByteArrayElements(data, c_data, JNI_ABORT);

    // 🚀 BẮN ASYNC CHO LUỒNG QUIC
    if (is_async) {
        MsQuicClient::send_vfs_async(pkt, sid);
        return env->NewByteArray(1);
    }

    auto waiter = std::make_shared<RequestWait>();
    { std::lock_guard<std::mutex> lock(g_promise_mutex); g_pending_requests[sid] = waiter; }

    if (!MsQuicClient::send_vfs_async(pkt, sid)) {
        LOGE("💀 [QUIC-SEND] MsQuic bắn gói tin thất bại!");
        g_pending_requests.erase(sid);
        return nullptr;
    }

    std::unique_lock<std::mutex> wait_lock(g_promise_mutex);
    const auto timeout = std::chrono::seconds((opcode == 0x03 || opcode == 0x04) ? 30 : 8);
    if (waiter->cv.wait_for(wait_lock, timeout, [&]{ return waiter->done; })) {
        g_pending_requests.erase(sid);
        if (!waiter->success) return nullptr;
        jbyteArray ret = env->NewByteArray(waiter->data.size());
        if (!waiter->data.empty()) env->SetByteArrayRegion(ret, 0, waiter->data.size(), (jbyte*)waiter->data.data());
        return ret;
    } else {
        LOGE("⏰ [QUIC-SEND] TIMEOUT 30s! Không thấy Server trả lời SessionID %llu", sid);
        g_pending_requests.erase(sid);
        return nullptr;
    }
}

extern "C" JNIEXPORT void JNICALL Java_com_example_transfer_1server_ZhiAuthNative_shutdownKcp(JNIEnv *env, jobject thiz) {
    LOGI("🛑 [KCP-SHUTDOWN] Đang dập tắt Engine...");
    g_running = false;
    { std::lock_guard<std::mutex> lock(g_promise_mutex); for (auto& p : g_pending_requests) { p.second->done = true; p.second->cv.notify_all(); } }
    if (g_recv_thread.joinable()) g_recv_thread.join(); if (g_update_thread.joinable()) g_update_thread.join(); if (g_ping_thread.joinable()) g_ping_thread.join();
    std::lock_guard<std::mutex> lock(g_kcp_mutex); if (g_kcp) { ikcp_release(g_kcp); g_kcp = nullptr; }
    if (g_socket_fd >= 0) { close(g_socket_fd); g_socket_fd = -1; }
}

extern "C" JNIEXPORT void JNICALL Java_com_example_transfer_1server_ZhiAuthNative_reconnectSocket(JNIEnv *env, jobject thiz) {
    if (!g_running) return;
    std::lock_guard<std::mutex> lock(g_kcp_mutex); if (g_socket_fd >= 0) { close(g_socket_fd); g_socket_fd = -1; }
    g_socket_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_socket_fd >= 0) { int s = 16777216; setsockopt(g_socket_fd, SOL_SOCKET, SO_RCVBUF, &s, sizeof(s)); }
    std::lock_guard<std::mutex> plock(g_promise_mutex); for (auto& p : g_pending_requests) { p.second->data.clear(); p.second->done = true; p.second->success = false; p.second->cv.notify_all(); }
    g_pending_requests.clear();
}