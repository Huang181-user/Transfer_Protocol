#include "common/logger.h"
#include "system/sys_utils.hpp"
#include "rpc_client/vfs_client.h"
#include "rpc_quic/msquic_client.h"
#include "rpc_client/crypto_box.h"
#include "vfs/fuse_driver.h"
#include "rpc_client/vfs_packet.h"
#include <nlohmann/json.hpp>
#include <fstream>
#include <iostream>
#include <thread>
#include <chrono>
#include <unistd.h>
#include <sys/wait.h>
#include <sstream>
#include <csignal>
#include <termios.h>
#include <filesystem>
#include <limits.h>
#include <mutex>
#include <string.h>
#include <cstdint>

using json = nlohmann::json;
VfsClient *g_vfs_client = nullptr;

char g_vfs_dir_safe[PATH_MAX] = {0};
char g_quic_dir_safe[PATH_MAX] = {0};

std::string g_session_token = "";
std::string g_hardware_mac = "";

static std::string g_srv_lan = "";
static std::string g_srv_ts = "";
static std::string g_active_ip = "";
static int g_auth_port = 5555;
static int g_quic_port = 4433;
static int g_kcp_port = 6666;
static std::mutex g_reauth_mtx;
static bool g_client_running = true;

std::string resolve_config_path(const std::string& filename) {
    char result[PATH_MAX];
    ssize_t count = readlink("/proc/self/exe", result, PATH_MAX);
    std::string exe_dir = ".";
    if (count != -1) {
        exe_dir = std::filesystem::path(std::string(result, count)).parent_path().string();
    }
    if (std::filesystem::exists(exe_dir + "/" + filename)) {
        return exe_dir + "/" + filename;
    }
    return exe_dir + "/../config/" + filename;
}

std::string generate_session_token(const std::string& input) {
    uint32_t crc = 0xFFFFFFFF;
    for (char c : input) {
        crc ^= static_cast<uint32_t>(c);
        for (int i = 0; i < 8; i++) crc = (crc & 1) ? (crc >> 1) ^ 0xEDB88320 : crc >> 1;
    }
    return std::to_string(~crc) + "_" + std::to_string(time(NULL));
}

static std::string authenticate_smart_route(const std::string& auth_cmd, bool is_initial) {
    bool server_rejected = false;

    if (!g_srv_lan.empty() && g_srv_lan != "NONE") {
        g_active_ip = g_srv_lan;
        if (is_initial) MsQuicClient::initialize(g_active_ip, g_auth_port, 0);
        else MsQuicClient::reconnect_auth(g_active_ip, g_auth_port);

        std::string res = MsQuicClient::auth_sync(auth_cmd, 2);
        if (res.find("AUTH_SUCCESS|") == 0) return res;
        if (res == "AUTH_FAILED") server_rejected = true;
        ZHI_LOG_WARN("[ANTI-CAFE-COLLISION] LAN chưa xác thực được; thử tuyến Tailscale: " + g_srv_ts);
    }

    if (!g_srv_ts.empty() && g_srv_ts != "NONE") {
        g_active_ip = g_srv_ts;
        if (is_initial && (g_srv_lan.empty() || g_srv_lan == "NONE"))
            MsQuicClient::initialize(g_active_ip, g_auth_port, 0);
        else
            MsQuicClient::reconnect_auth(g_active_ip, g_auth_port);

        std::string res = MsQuicClient::auth_sync(auth_cmd, 8);
        if (res.find("AUTH_SUCCESS|") == 0) return res;
        if (res == "AUTH_FAILED") server_rejected = true;
    }

    return server_rejected ? "AUTH_FAILED" : "";
}

bool trigger_emergency_reauth() {
    std::lock_guard<std::mutex> lock(g_reauth_mtx);
    if (g_session_token.empty() || !g_client_running) return false;

    const std::string previous_server = g_active_ip;
    std::string cur_lan, cur_ts;
    SysUtils::auto_detect_ips(cur_lan, cur_ts);
    std::string roam_cmd = "ROAM_REQ|TOKEN:" + g_session_token + "|LAN:" + cur_lan +
                           "|TS:" + cur_ts + "|HWID:" + g_hardware_mac + "|APP_CRYPTO_MODE:1";

    std::string res = authenticate_smart_route(roam_cmd, false);
    if (res.find("AUTH_SUCCESS|") == 0) {
        std::vector<std::string> parts;
        std::stringstream ss(res);
        std::string item;
        while (std::getline(ss, item, '|')) parts.push_back(item);

        bool app_crypto_enabled = true;
        if (parts.size() >= 11 && parts[10] == "0") app_crypto_enabled = false;
        if (parts.size() >= 4) {
            g_quic_port = std::stoi(parts[2]);
            g_kcp_port = std::stoi(parts[3]);
        }

        int route_mtu = -1;
        if (g_active_ip != previous_server) {
            route_mtu = SysUtils::discover_best_huang_mtu(g_active_ip);
        }
        if (!app_crypto_enabled && (route_mtu <= 0 || route_mtu > 1280)) route_mtu = 1280;

        ZHI_LOG_INFO("[APP-CRYPTO][REAUTH] server_mode=" +
                     std::string(app_crypto_enabled ? "ON" : "OFF") +
                     " selected_server=" + g_active_ip +
                     " route_mtu=" + std::to_string(route_mtu));
        MsQuicClient::connect_data(g_active_ip, g_quic_port);
        if (g_vfs_client) {
            g_vfs_client->update_server_endpoint(g_active_ip, g_kcp_port,
                                                 app_crypto_enabled, route_mtu);
            FuseDriver::reset_kcp_primary();
        }
        ZHI_LOG_INFO("[RE-AUTH] Đã khôi phục phiên qua " + g_active_ip + ".");
        return true;
    }
    ZHI_LOG_ERR("[RE-AUTH] Khôi phục phiên bằng Token thất bại.");
    return false;
}

void handle_server_session_signal(uint8_t signal_code) {
    const bool logout = signal_code == 0xDD;
    ZHI_LOG_WARN("[SESSION-CONTROL] Server gửi mã 0x" +
                 std::string(logout ? "DD LOGOUT" : "DE EXIT") +
                 "; tháo mount và xóa token cục bộ.");
    g_client_running = false;

    std::string session_path = resolve_config_path(".session");
    remove(session_path.c_str());

    if (g_vfs_dir_safe[0] != '\0')
        system((std::string("fusermount3 -u -z ") + g_vfs_dir_safe + " 2>/dev/null").c_str());
    if (g_quic_dir_safe[0] != '\0')
        system((std::string("fusermount3 -u -z ") + g_quic_dir_safe + " 2>/dev/null").c_str());

    if (logout) {
        ZHI_LOG_INFO("[SESSION-CONTROL] Logout hết hạn; mở lại màn hình đăng nhập.");
        execl("/proc/self/exe", "zhiauth_client_app", (char*)nullptr);
        ZHI_LOG_ERR("[SESSION-CONTROL] Không mở lại được ứng dụng.");
    }
    exit(0);
}

void handle_sigint(int sig)
{
    g_client_running = false;
    ZHI_LOG_INFO("\n[SHUTDOWN] Đang dọn dẹp hệ thống. Tháo đĩa an toàn...");
    if (g_vfs_client) g_vfs_client->stop();
    MsQuicClient::shutdown();
    
    if (g_vfs_dir_safe[0] != '\0') system((std::string("fusermount3 -u -z ") + g_vfs_dir_safe + " 2>/dev/null").c_str());
    if (g_quic_dir_safe[0] != '\0') system((std::string("fusermount3 -u -z ") + g_quic_dir_safe + " 2>/dev/null").c_str());
    
    ZHI_LOG_INFO("[EXIT] Đã ngắt kết nối an toàn. Bật bãi!");
    exit(0);
}

void network_monitor_loop(const std::string &old_lan, const std::string &old_ts)
{
    ZHI_LOG_INFO("[MONITOR] 👁️ Khởi động Mắt thần canh gác Card mạng Linux Engine (Chu kỳ: 3s)...");
    std::string curr_lan = old_lan, curr_ts = old_ts;
    while (g_client_running)
    {
        std::this_thread::sleep_for(std::chrono::seconds(3));
        std::string new_lan, new_ts;
        SysUtils::auto_detect_ips(new_lan, new_ts);
        if (new_lan != curr_lan || new_ts != curr_ts)
        {
            ZHI_LOG_WARN("==========================================================================");
            ZHI_LOG_WARN("[⚡ ALERT][MONITOR] PHÁT HIỆN ĐỔI MẠNG (LAN: " + new_lan + " | TS: " + new_ts + ")! KÍCH HOẠT ROAMING PROTOCOL...");
            ZHI_LOG_WARN("==========================================================================");
            trigger_emergency_reauth();
            curr_lan = new_lan;
            curr_ts = new_ts;
        }
    }
}

int main()
{
    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigint);

    ZHI_LOG_INFO("==========================================================================");
    ZHI_LOG_INFO("🚀 HUANG PURE C++ CLIENT v6.0 - FULL NATIVE ARCHITECTURE (PORTABLE)");
    ZHI_LOG_INFO("==========================================================================");

    std::string config_path = resolve_config_path("config.json");
    std::ifstream f(config_path);
    if (!f.is_open())
    {
        ZHI_LOG_ERR("Không tìm thấy config.json tại: " + config_path);
        return 1;
    }
    json cfg = json::parse(f);

    std::string lan_ip, ts_ip;
    SysUtils::auto_detect_ips(lan_ip, ts_ip);
    if (ts_ip.empty()) {
        ZHI_LOG_WARN("[NETWORK-CHECK] LAN-only restriction: WAN access denied (Không tìm thấy IP Tailscale trên thiết bị)");
    }

    g_srv_lan = SysUtils::resolve_host_ipv4(cfg["server_lan_ip"]);
    g_srv_ts = SysUtils::resolve_host_ipv4(cfg["server_ts_ip"]);

    std::string user, pass, mount_path;
    bool has_session = false;

    std::string session_path = resolve_config_path(".session");
    std::string master_key = cfg["master_sym_key"];
    g_hardware_mac = SysUtils::get_hardware_fingerprint();

    CryptoBox::initialize();

    std::ifstream session_file(session_path, std::ios::binary | std::ios::ate);
    if (session_file.is_open())
    {
        std::streamsize size = session_file.tellg();
        session_file.seekg(0, std::ios::beg);
        std::vector<uint8_t> enc_data(size);
        if (session_file.read((char *)enc_data.data(), size))
        {
            std::vector<uint8_t> dec_data;
            if (CryptoBox::decrypt_payload(enc_data, master_key, dec_data))
            {
                std::string session_str(dec_data.begin(), dec_data.end());
                std::stringstream ss(session_str);
                std::getline(ss, user);
                std::getline(ss, g_session_token); 
                std::getline(ss, mount_path);
                if (!user.empty() && !g_session_token.empty())
                {
                    has_session = true;
                    ZHI_LOG_INFO("[SESSION] Đã nạp Thẻ bài bảo mật (Token Binding) cho user: " + user);
                }
            }
        }
        session_file.close();
    }

    std::string auth_cmd;
    if (!has_session)
    {
        std::cout << "👤 Username: ";
        std::cin >> user;
        std::cout << "🔑 Password: ";
        termios oldt; tcgetattr(STDIN_FILENO, &oldt); termios newt = oldt; newt.c_lflag &= ~ECHO; tcsetattr(STDIN_FILENO, TCSANOW, &newt);
        std::cin >> pass; tcsetattr(STDIN_FILENO, TCSANOW, &oldt); std::cout << std::endl;
        std::cout << "👉 Mount Point [/mnt/Cloud]: ";
        std::cin.ignore(); std::getline(std::cin, mount_path);
        if (mount_path.empty()) mount_path = "/mnt/Cloud";

        g_session_token = generate_session_token(user + pass + g_hardware_mac); 
        auth_cmd = "AUTH_REQ|USER:" + user + "|PASS:" + pass + "|LAN:" + lan_ip + "|TS:" + ts_ip + "|HWID:" + g_hardware_mac + "|TOKEN:" + g_session_token + "|APP_CRYPTO_MODE:1";
    } else {
        auth_cmd = "ROAM_REQ|TOKEN:" + g_session_token + "|LAN:" + lan_ip + "|TS:" + ts_ip + "|HWID:" + g_hardware_mac + "|APP_CRYPTO_MODE:1";
    }

    g_auth_port = std::stoi(cfg["auth_port"].get<std::string>());
    std::string auth_res = authenticate_smart_route(auth_cmd, true);

    std::vector<std::string> parts;
    std::stringstream ss(auth_res);
    std::string item;
    while (std::getline(ss, item, '|')) parts.push_back(item);

    if (parts.size() >= 10 && parts[0] == "AUTH_SUCCESS")
    {
        bool app_crypto_enabled = true; // old server or malformed field => keep CryptoBox enabled
        if (parts.size() >= 11 && parts[10] == "0") app_crypto_enabled = false;
        ZHI_LOG_INFO("[APP-CRYPTO][AUTH] selected_server=" + g_active_ip +
                     " server_mode=" + std::string(app_crypto_enabled ? "ON" : "OFF") +
                     " response_fields=" + std::to_string(parts.size()));
        std::string remote_path = parts[1];
        g_quic_port = std::stoi(parts[2]);
        g_kcp_port = std::stoi(parts[3]);
        int s_nodelay = std::stoi(parts[4]), s_interval = std::stoi(parts[5]), s_resend = std::stoi(parts[6]);
        int s_nc = std::stoi(parts[7]), s_snd_wnd = std::stoi(parts[8]), s_rcv_wnd = std::stoi(parts[9]);

        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        MsQuicClient::connect_data(g_active_ip, g_quic_port);
        ZHI_LOG_INFO("✅ Đăng nhập thành công qua [" + g_active_ip + "] -> MsQUIC (Port " + std::to_string(g_quic_port) + ") & KCP (Port " + std::to_string(g_kcp_port) + ")!");

        if (!has_session)
        {
            std::string session_str = user + "\n" + g_session_token + "\n" + mount_path + "\n";
            std::vector<uint8_t> plain_data(session_str.begin(), session_str.end());
            std::vector<uint8_t> enc_data;
            if (CryptoBox::encrypt_payload(plain_data, master_key, enc_data)) {
                std::ofstream out_session(session_path, std::ios::binary);
                out_session.write((char *)enc_data.data(), enc_data.size());
                out_session.close();
                ZHI_LOG_INFO("[SESSION] Đã mã hóa và khóa cứng Thẻ bài vào ổ cứng cục bộ.");
            }
        }

        int best_mtu = SysUtils::discover_best_huang_mtu(g_active_ip);
        g_vfs_client = new VfsClient(g_active_ip, g_kcp_port, master_key, best_mtu, s_nodelay, s_interval, s_resend, s_nc, s_snd_wnd, s_rcv_wnd, g_hardware_mac, app_crypto_enabled);
        g_vfs_client->start();

        std::thread combined_watchdog([]() {
            int fail_count = 0;
            uint32_t ping_req_id = 999999;
            while(g_client_running) {
                std::this_thread::sleep_for(std::chrono::seconds(15));
                std::string quic_res = MsQuicClient::auth_sync("AUTH_REQ|PING", 3);
                bool kcp_ok = false;
                
                // 🔥 THUẬT TOÁN SMART IDLE PING TỐI ƯU CỰC ĐẠI BẰNG HÀNG ĐỢI KCP
                if (g_vfs_client) {
                    if (g_vfs_client->get_pending_send_count() > 0) {
                        // KCP đang bận rộn đẩy Data -> KHÔNG PING ĐỂ CHỐNG NGHẼN HOL!
                        kcp_ok = true;
                    } else {
                        // KCP đang rảnh rỗi hoàn toàn -> Bắn Ping tàng hình qua UDP
                        std::vector<uint8_t> req(sizeof(VfsPacketHeader), 0);
                        VfsPacketHeader* hdr = reinterpret_cast<VfsPacketHeader*>(req.data());
                        hdr->magic = 0x5A484941;
                        hdr->opcode = VfsOpcode::OP_PING; 
                        hdr->path_len = 0;
                        
                        auto pkt_res = g_vfs_client->send_rpc_sync(req, ping_req_id++);
                        if (!pkt_res.empty() && pkt_res.size() >= sizeof(VfsPacketHeader)) {
                            kcp_ok = true;
                        }
                    }
                }

                if ((quic_res == "AUTH_FAILED" || quic_res.empty()) && !kcp_ok) {
                    fail_count++;
                    if (fail_count >= 2) {
                        ZHI_LOG_WARN("[AUTO-RECONNECT] Tái kích hoạt Port Knocking bằng Token...");
                        trigger_emergency_reauth();
                        fail_count = 0;
                    }
                } else { fail_count = 0; }
            } 
        });
        combined_watchdog.detach();

        std::thread net_monitor(network_monitor_loop, lan_ip, ts_ip);
        net_monitor.detach();
        
        std::string vfs_dir = mount_path + "/VFS_DRIVE"; std::string quic_dir = mount_path + "/QUIC_DRIVE";
        strncpy(g_vfs_dir_safe, vfs_dir.c_str(), PATH_MAX - 1); strncpy(g_quic_dir_safe, quic_dir.c_str(), PATH_MAX - 1);
        system(("mkdir -p " + std::string(g_vfs_dir_safe)).c_str()); system(("mkdir -p " + std::string(g_quic_dir_safe)).c_str());
        system(("fusermount3 -u -z " + std::string(g_vfs_dir_safe) + " 2>/dev/null").c_str());
        system(("fusermount3 -u -z " + std::string(g_quic_dir_safe) + " 2>/dev/null").c_str());

        std::thread t1([=]() { FuseDriver::start_fuse(std::string(g_vfs_dir_safe), remote_path, true); });
        std::thread t2([=]() { FuseDriver::start_fuse(std::string(g_quic_dir_safe), remote_path, false); });

        ZHI_LOG_INFO("Trục kép đã mount tại " + std::string(g_vfs_dir_safe) + " và " + std::string(g_quic_dir_safe) + ".");
        ZHI_LOG_INFO("Gõ 'logout' để đăng xuất, hoặc 'exit' để thoát.");

        std::string cmd;
        while (std::getline(std::cin, cmd)) {
            if (cmd == "exit" || cmd == "quit") {
                const uint8_t code = 0xDE;
                std::string request(1, static_cast<char>(code));
                request += "|TOKEN:" + g_session_token;
                std::string reply = MsQuicClient::auth_sync(request, 3);
                const bool ack = reply.size() == 1 &&
                    static_cast<uint8_t>(reply[0]) == code;
                if (ack) {
                    remove(session_path.c_str());
                    ZHI_LOG_INFO("[EXIT] Server xác nhận 0xDE; đã xóa token cục bộ.");
                } else {
                    ZHI_LOG_WARN("[EXIT] Không nhận ACK 0xDE; giữ token để khôi phục khi có mạng.");
                }
                handle_sigint(0);
            }

            if (cmd == "logout") {
                const uint8_t code = 0xDD;
                std::string request(1, static_cast<char>(code));
                request += "|TOKEN:" + g_session_token;
                std::string reply = MsQuicClient::auth_sync(request, 3);
                const bool ack = reply.size() == 1 &&
                    static_cast<uint8_t>(reply[0]) == code;

                if (!ack) {
                    ZHI_LOG_WARN("[LOGOUT] Không nhận ACK 0xDD; giữ token và thoát để khôi phục khi có mạng.");
                    handle_sigint(0);
                }

                remove(session_path.c_str());
                ZHI_LOG_INFO("[LOGOUT] Server xác nhận 0xDD; quay lại màn hình đăng nhập.");
                g_client_running = false;
                if (g_vfs_client) g_vfs_client->stop();
                MsQuicClient::shutdown();

                if (g_vfs_dir_safe[0] != '\0')
                    system((std::string("fusermount3 -u -z ") + g_vfs_dir_safe + " 2>/dev/null").c_str());
                if (g_quic_dir_safe[0] != '\0')
                    system((std::string("fusermount3 -u -z ") + g_quic_dir_safe + " 2>/dev/null").c_str());

                execl("/proc/self/exe", "zhiauth_client_app", (char*)nullptr);
                ZHI_LOG_ERR("[LOGOUT] Không khởi động lại được màn hình đăng nhập.");
                exit(1);
            }
        }
        t1.join(); t2.join();
    } else if (has_session && auth_res == "AUTH_FAILED") {
        ZHI_LOG_WARN("[SESSION] Server từ chối token cũ; xóa token và mở màn hình đăng nhập.");
        remove(session_path.c_str());
        MsQuicClient::shutdown();
        execl("/proc/self/exe", "zhiauth_client_app", (char*)nullptr);
        ZHI_LOG_ERR("[SESSION] Không mở lại được màn hình đăng nhập.");
        return 1;
    } else if (has_session && auth_res.empty()) {
        ZHI_LOG_WARN("[SESSION] Chưa kết nối được server; giữ token để thử khôi phục lần sau.");
        MsQuicClient::shutdown();
        return 1;
    } else if (auth_res.empty()) {
        ZHI_LOG_ERR("[AUTH] Không kết nối được server.");
        MsQuicClient::shutdown();
        return 1;
    } else {
        ZHI_LOG_ERR("❌ Server từ chối đăng nhập; xóa thẻ bài lỗi...");
        remove(session_path.c_str());
    }
    return 0;
}
