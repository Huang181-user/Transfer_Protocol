
#include "common/logger.h"
#include "bridge/auth_bridge.h"
#include <nlohmann/json.hpp>
#include <fstream>
#include <iostream>
#include <thread>
#include <chrono>
#include <vector>
#include <mutex>
#include <unordered_map>
#include <sodium.h>
#include <cstring>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <cstdlib>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <arpa/inet.h>

using json = nlohmann::json;

// Tailscale IPv4 addresses use 100.64.0.0/10. The peer address must also
// match the client's advertised TS address; otherwise keep app CryptoBox on.
static bool is_tailscale_ipv4(const std::string& ip) {
    struct in_addr addr {};
    if (inet_pton(AF_INET, ip.c_str(), &addr) != 1) return false;
    const uint32_t host = ntohl(addr.s_addr);
    return (host & 0xFFC00000u) == 0x64400000u;
}

struct UserContext {
    std::string username;
    std::string shared_path;
    std::string lan_ip;
    std::string ts_ip;
    uint64_t last_active;
    std::string token_hash;
};

struct TimeoutStage {
    uint64_t started_at;
    std::shared_ptr<UserContext> context;
    bool finalizing = false;
};

static std::unordered_map<std::string, std::shared_ptr<UserContext>> g_session_cache;
static std::unordered_map<std::string, TimeoutStage> g_timeout_stages;
static std::mutex g_session_mtx;
static json g_config;

static std::string shell_quote(const std::string& value) {
    std::string quoted = "'";
    for (char c : value) {
        if (c == '\'') quoted += "'\\''";
        else quoted += c;
    }
    quoted += "'";
    return quoted;
}


static bool user_has_active_session_locked(const std::string& username) {
    for (const auto& item : g_session_cache) {
        if (item.second && item.second->username == username) return true;
    }
    return false;
}

static bool ip_used_by_other_token_locked(const std::string& ip,
                                          const std::string& token_hash) {
    if (ip.empty() || ip == "NONE") return false;
    for (const auto& item : g_session_cache) {
        const auto& ctx = item.second;
        if (!ctx || ctx->token_hash == token_hash) continue;
        if (item.first == ip || ctx->lan_ip == ip || ctx->ts_ip == ip) return true;
    }
    return false;
}

static bool ip_used_by_other_token(const std::string& ip,
                                   const std::string& token_hash) {
    std::lock_guard<std::mutex> lock(g_session_mtx);
    return ip_used_by_other_token_locked(ip, token_hash);
}

static void revoke_session_ip_rules(const std::shared_ptr<UserContext>& ctx,
                                    const std::string& token_hash) {
    if (!ctx) return;

    std::vector<std::string> candidates;
    auto add_candidate = [&](const std::string& ip) {
        if (ip.empty() || ip == "NONE") return;
        for (const auto& seen : candidates) if (seen == ip) return;
        candidates.push_back(ip);
    };
    add_candidate(ctx->lan_ip);
    add_candidate(ctx->ts_ip);

    std::vector<std::string> to_close;
    {
        std::lock_guard<std::mutex> lock(g_session_mtx);
        bool token_is_active = false;
        for (const auto& item : g_session_cache) {
            if (item.second && item.second->token_hash == token_hash) {
                token_is_active = true;
                break;
            }
        }
        if (token_is_active) return;

        for (const auto& ip : candidates) {
            if (!ip_used_by_other_token_locked(ip, token_hash))
                to_close.push_back(ip);
        }
    }
    for (const auto& ip : to_close) zhiauth_revoke_access(ip.c_str(), "");
}

static void stop_user_worker_if_idle(const std::string& username) {
    bool active = false;
    {
        std::lock_guard<std::mutex> lock(g_session_mtx);
        active = user_has_active_session_locked(username);
    }
    if (active) {
        ZHI_LOG_INFO("[WATCHDOG] Giữ worker dùng chung của user=" + username +
                     " vì còn token khác đang hoạt động.");
        return;
    }

    std::string cmd = "sudo pkill -9 -u " + shell_quote(username) +
                      " -f zhiauth_kcp_worker";
    system(cmd.c_str());
    remove(("/home/huang/zhiauth/run/zhiauth_kcp_" + username + ".sock").c_str());
}


extern "C" const char* cxx_get_username_by_ip(const char* ip) {
    std::lock_guard<std::mutex> lock(g_session_mtx);
    auto it = g_session_cache.find(ip);
    if (it != g_session_cache.end()) {
        it->second->last_active = time(NULL);
        return strdup(it->second->username.c_str());
    }
    return nullptr;
}

std::string hash_sha256(const std::string& input) {
    unsigned char hash[crypto_hash_sha256_BYTES];
    crypto_hash_sha256(hash, (const unsigned char*)input.c_str(), input.length());
    char hex[crypto_hash_sha256_BYTES * 2 + 1];
    for(int i=0; i<crypto_hash_sha256_BYTES; i++) snprintf(hex + i*2, sizeof(hex) - i*2, "%02x", hash[i]);
    return std::string(hex);
}

std::string extract_field(const std::string& payload, const std::string& key) {
    size_t pos = payload.find(key + ":");
    if (pos == std::string::npos) return "";
    pos += key.length() + 1;
    size_t end = payload.find("|", pos);
    if (end == std::string::npos) end = payload.length();
    
    std::string val = payload.substr(pos, end - pos);
    val.erase(std::remove_if(val.begin(), val.end(), [](unsigned char c) { 
        return std::iscntrl(c); 
    }), val.end());
    return val;
}

void send_logout_signal(const std::string& token_hash) {
    zhiauth_send_logout_signal_to_token(token_hash.c_str());
}

extern "C" const char* cxx_on_msquic_auth(const char* payload, const char* remote_ip) {
    std::string p(payload);
    if (p == "AUTH_REQ|PING") {
        std::lock_guard<std::mutex> lock(g_session_mtx);
        auto it = g_session_cache.find(remote_ip);
        if (it != g_session_cache.end()) {
            it->second->last_active = time(NULL);
            return strdup("PONG");
        }
        return strdup("AUTH_FAILED");
    }

    std::string salt = g_config["security"]["hash_salt"].get<std::string>();

    if (p.find("AUTH_REQ|") == 0 || p.find("ROAM_REQ|") == 0) {
        std::string user = extract_field(p, "USER");
        std::string pass = extract_field(p, "PASS");
        std::string lan = extract_field(p, "LAN");
        std::string ts = extract_field(p, "TS");
        std::string hwid = extract_field(p, "HWID");
        std::string token = extract_field(p, "TOKEN");
        const bool client_supports_crypto_mode = extract_field(p, "APP_CRYPTO_MODE") == "1";
        const std::string peer_ip = remote_ip ? remote_ip : "";
        const bool verified_tailscale_route =
            !peer_ip.empty() && ts == peer_ip && is_tailscale_ipv4(peer_ip);
        // Fail closed: old clients and unverified routes keep CryptoBox enabled.
        const bool app_crypto_enabled =
            !(client_supports_crypto_mode && verified_tailscale_route);
        ZHI_LOG_INFO("[APP-CRYPTO][AUTH-DECISION] peer=" + peer_ip +
                     " advertised_ts=" + ts +
                     " capability=" + std::string(client_supports_crypto_mode ? "v1" : "legacy") +
                     " verified_ts=" + std::string(verified_tailscale_route ? "yes" : "no") +
                     " kcp_crypto=" + std::string(app_crypto_enabled ? "ON" : "OFF"));

        std::string hashed_pass = pass.empty() ? "" : hash_sha256(pass + salt);
        std::string hashed_token = token.empty() ? "" : hash_sha256(token + salt);

        ZHI_LOG_INFO("[AUTH-GATEWAY] 📩 Nhận gói [" + p.substr(0, 8) + "] từ IP=" + std::string(remote_ip) + " | USER=" + user + " | LAN=" + lan + " | TS=" + ts + " | HWID=" + hwid);

        const char* res = zhiauth_authenticate_and_trigger(user.c_str(), hashed_pass.c_str(), lan.c_str(), ts.c_str(), hwid.c_str(), hashed_token.c_str(), app_crypto_enabled ? 1 : 0);
        std::string res_str = res;

        if (res_str.find("1|") == 0) {
            size_t first = res_str.find('|');
            size_t second = res_str.find('|', first + 1);
            std::string dbUser = res_str.substr(first + 1, second - first - 1);
            std::string dbPath = res_str.substr(second + 1);

            std::string uds_path = "/home/huang/zhiauth/run/zhiauth_kcp_" + dbUser + ".sock";
            int test_sock = socket(AF_UNIX, SOCK_STREAM, 0);
            struct sockaddr_un addr; memset(&addr, 0, sizeof(addr));
            addr.sun_family = AF_UNIX; strncpy(addr.sun_path, uds_path.c_str(), sizeof(addr.sun_path) - 1);
            bool is_alive = (connect(test_sock, (struct sockaddr*)&addr, sizeof(addr)) == 0);
            close(test_sock);

            if (!is_alive) {
                remove(uds_path.c_str());
                std::string log_path = "/home/huang/zhiauth/logs/worker_" + dbUser + ".log";
                std::string cmd = "sudo -n -u " + shell_quote(dbUser) +
                    " /usr/local/bin/zhiauth_kcp_worker " + shell_quote(uds_path) +
                    " " + shell_quote(dbPath) + " > " + shell_quote(log_path) +
                    " 2>&1 &";
                system(cmd.c_str());
                ZHI_LOG_INFO("[MULTI-CLIENT] 🚀 Đã khởi chạy KCP Worker cho user: " + dbUser + " tại socket: " + uds_path);
            }

            std::vector<std::string> stale_ips;
            {
                std::lock_guard<std::mutex> lock(g_session_mtx);
                auto stage = g_timeout_stages.find(hashed_token);
                if (stage != g_timeout_stages.end() && stage->second.finalizing) {
                    ZHI_LOG_WARN("[WATCHDOG] Reauth bị từ chối vì token đang hết hạn: " +
                                 hashed_token.substr(0, 8));
                    return strdup("AUTH_FAILED");
                }
                g_timeout_stages.erase(hashed_token);

                for (auto it = g_session_cache.begin(); it != g_session_cache.end();) {
                    if (it->second && it->second->token_hash == hashed_token) {
                        stale_ips.push_back(it->first);
                        it = g_session_cache.erase(it);
                    } else {
                        ++it;
                    }
                }

                auto ctx = std::make_shared<UserContext>(UserContext{
                    dbUser, dbPath, lan, ts, (uint64_t)time(NULL), hashed_token
                });
                if (!lan.empty() && lan != "NONE") g_session_cache[lan] = ctx;
                if (!ts.empty() && ts != "NONE") g_session_cache[ts] = ctx;
                if (!peer_ip.empty()) g_session_cache[peer_ip] = ctx;
            }

            for (const auto& old_ip : stale_ips) {
                if (old_ip.empty() || old_ip == "NONE" || old_ip == lan ||
                    old_ip == ts || old_ip == peer_ip) continue;
                if (!ip_used_by_other_token(old_ip, hashed_token))
                    zhiauth_revoke_access(old_ip.c_str(), "");
            }

            int quic_port = g_config["network"]["quic_data_port"].get<int>();
            int kcp_port = g_config["network"]["kcp_data_port"].get<int>();

            char resp[512];
            snprintf(resp, sizeof(resp), "AUTH_SUCCESS|%s|%d|%d|%d|%d|%d|%d|%d|%d|%d",
                dbPath.c_str(), quic_port, kcp_port,
                g_config["kcp_tuning"]["nodelay"].get<int>(), g_config["kcp_tuning"]["interval"].get<int>(),
                g_config["kcp_tuning"]["resend"].get<int>(), g_config["kcp_tuning"]["nc"].get<int>(),
                g_config["kcp_tuning"]["snd_wnd"].get<int>(), g_config["kcp_tuning"]["rcv_wnd"].get<int>(),
                app_crypto_enabled ? 1 : 0
            );
            return strdup(resp);
        }
        ZHI_LOG_WARN("[AUTH-GATEWAY] ⛔ Từ chối yêu cầu [" + p.substr(0, 8) + "] từ IP: " + std::string(remote_ip));
    }


    if (!p.empty() &&
        (static_cast<uint8_t>(p[0]) == 0xDE || static_cast<uint8_t>(p[0]) == 0xDD)) {
        const uint8_t signal_code = static_cast<uint8_t>(p[0]);
        const std::string peer_ip = remote_ip ? remote_ip : "";
        const std::string token = extract_field(p, "TOKEN");
        const std::string hashed_token = token.empty() ? "" : hash_sha256(token + salt);
        if (hashed_token.empty()) return strdup("AUTH_FAILED");

        std::shared_ptr<UserContext> ctx;
        std::string target_user;
        {
            std::lock_guard<std::mutex> lock(g_session_mtx);
            auto active = g_session_cache.find(peer_ip);
            if (active != g_session_cache.end() && active->second &&
                active->second->token_hash == hashed_token) {
                ctx = active->second;
                target_user = ctx->username;
            }

            if (!ctx) {
                auto stage = g_timeout_stages.find(hashed_token);
                if (stage != g_timeout_stages.end()) {
                    ctx = stage->second.context;
                    if (ctx) target_user = ctx->username;
                }
            }

            if (!ctx || target_user.empty()) {
                ZHI_LOG_WARN("[SESSION-CONTROL] Từ chối mã điều khiển: token không khớp session.");
                return strdup("AUTH_FAILED");
            }

            for (auto it = g_session_cache.begin(); it != g_session_cache.end();) {
                if (it->second && it->second->token_hash == hashed_token)
                    it = g_session_cache.erase(it);
                else
                    ++it;
            }
            g_timeout_stages.erase(hashed_token);
        }

        zhiauth_revoke_access("", hashed_token.c_str());
        revoke_session_ip_rules(ctx, hashed_token);
        stop_user_worker_if_idle(target_user);

        const char* label = signal_code == 0xDE ? "EXIT" : "LOGOUT";
        ZHI_LOG_INFO("[SESSION-CONTROL] User=" + target_user +
                     " token=" + hashed_token.substr(0, 8) +
                     " yêu cầu " + label + "; ACK 0x" +
                     (signal_code == 0xDE ? std::string("DE") : std::string("DD")));
        std::string ack(1, static_cast<char>(signal_code));
        return strdup(ack.c_str());
    }

    if (p.find("LOGOUT_REQ|") == 0) {
        const std::string token = extract_field(p, "TOKEN");
        if (token.empty()) return strdup("AUTH_FAILED");

        std::string control_request(1, static_cast<char>(0xDD));
        control_request += "|TOKEN:" + token;
        const char* raw_reply = cxx_on_msquic_auth(control_request.c_str(), remote_ip);
        const std::string reply = raw_reply ? raw_reply : "";
        if (raw_reply) free((void*)raw_reply);

        if (reply.size() == 1 && static_cast<uint8_t>(reply[0]) == 0xDD)
            return strdup("signed out");
        return strdup("AUTH_FAILED");
    }

    return strdup("AUTH_FAILED");
}

void watchdog_loop() {
    int timeout_sec = g_config["security"]["session_timeout_seconds"].is_number()
        ? g_config["security"]["session_timeout_seconds"].get<int>() : 120;
    if (timeout_sec < 1) timeout_sec = 120;

    ZHI_LOG_INFO("[WATCHDOG] Timeout mỗi giai đoạn=" + std::to_string(timeout_sec) +
                 "s; theo dõi độc lập từng token.");

    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const uint64_t now = time(NULL);
        std::unordered_map<std::string, std::shared_ptr<UserContext>> active;
        std::vector<std::pair<std::string, TimeoutStage>> first_stage;
        std::vector<std::pair<std::string, TimeoutStage>> second_stage;

        {
            std::lock_guard<std::mutex> lock(g_session_mtx);
            for (const auto& item : g_session_cache) {
                const auto& ctx = item.second;
                if (!ctx || ctx->token_hash.empty()) continue;
                auto current = active.find(ctx->token_hash);
                if (current == active.end() ||
                    current->second->last_active < ctx->last_active)
                    active[ctx->token_hash] = ctx;
            }

            for (const auto& item : active) {
                const auto& token_hash = item.first;
                const auto& ctx = item.second;
                uint64_t last_active = ctx->last_active;
                const uint64_t kcp_lan = zhiauth_check_kcp_active(ctx->lan_ip.c_str());
                const uint64_t kcp_ts = zhiauth_check_kcp_active(ctx->ts_ip.c_str());
                if (kcp_lan > last_active) last_active = kcp_lan;
                if (kcp_ts > last_active) last_active = kcp_ts;

                if (now >= last_active &&
                    now - last_active >= (uint64_t)timeout_sec &&
                    g_timeout_stages.find(token_hash) == g_timeout_stages.end()) {
                    TimeoutStage stage{now, ctx, false};
                    g_timeout_stages[token_hash] = stage;
                    first_stage.emplace_back(token_hash, stage);
                }
            }

            for (auto& item : g_timeout_stages) {
                auto& stage = item.second;
                if (!stage.finalizing && now >= stage.started_at &&
                    now - stage.started_at >= (uint64_t)timeout_sec) {
                    stage.finalizing = true;
                    second_stage.emplace_back(item.first, stage);
                }
            }
        }

        for (const auto& item : first_stage) {
            const auto& token_hash = item.first;
            const auto& stage = item.second;
            bool still_pending = false;
            {
                std::lock_guard<std::mutex> lock(g_session_mtx);
                auto it = g_timeout_stages.find(token_hash);
                still_pending = it != g_timeout_stages.end() &&
                    it->second.started_at == stage.started_at &&
                    !it->second.finalizing;
                if (still_pending) {
                    for (auto cache = g_session_cache.begin(); cache != g_session_cache.end();) {
                        if (cache->second && cache->second->token_hash == token_hash)
                            cache = g_session_cache.erase(cache);
                        else
                            ++cache;
                    }
                }
            }
            if (!still_pending) continue;

            ZHI_LOG_WARN("[WATCHDOG][TIMEOUT-1] User=" + stage.context->username +
                         " token=" + token_hash.substr(0, 8) + " hết " +
                         std::to_string(timeout_sec) +
                         "s; dừng quyền của phiên này, giữ token thêm " +
                         std::to_string(timeout_sec) + "s.");

            revoke_session_ip_rules(stage.context, token_hash);
            stop_user_worker_if_idle(stage.context->username);
        }

        for (const auto& item : second_stage) {
            const auto& token_hash = item.first;
            const auto& stage = item.second;
            bool still_finalizing = false;
            {
                std::lock_guard<std::mutex> lock(g_session_mtx);
                auto it = g_timeout_stages.find(token_hash);
                still_finalizing = it != g_timeout_stages.end() &&
                    it->second.started_at == stage.started_at &&
                    it->second.finalizing;
            }
            if (!still_finalizing) continue;

            ZHI_LOG_WARN("[WATCHDOG][TIMEOUT-2] User=" + stage.context->username +
                         " token=" + token_hash.substr(0, 8) + " hết thêm " +
                         std::to_string(timeout_sec) +
                         "s; xóa đúng token này rồi gửi 0xDD.");

            zhiauth_revoke_access("", token_hash.c_str());
            send_logout_signal(token_hash);

            {
                std::lock_guard<std::mutex> lock(g_session_mtx);
                for (auto cache = g_session_cache.begin(); cache != g_session_cache.end();) {
                    if (cache->second && cache->second->token_hash == token_hash)
                        cache = g_session_cache.erase(cache);
                    else
                        ++cache;
                }
                auto it = g_timeout_stages.find(token_hash);
                if (it != g_timeout_stages.end() &&
                    it->second.started_at == stage.started_at)
                    g_timeout_stages.erase(it);
            }

            revoke_session_ip_rules(stage.context, token_hash);
            stop_user_worker_if_idle(stage.context->username);
        }
    }
}

int main() {
    std::ifstream f("/home/huang/zhiauth/config/config.json");
    if (!f.is_open()) return 1;
    g_config = json::parse(f);
    ZHI_LOG_INFO("🚀 ZHIAUTH PURE C++ DAEMON v6.0 - TỐI ĐA HÓA SỨC MẠNH VẬT LÝ");
    std::string db_path = "/home/huang/zhiauth/" + g_config["paths"]["database"].get<std::string>();
    std::string master_key = g_config["security"]["master_sym_key"].get<std::string>();
    std::string crt_path = "/home/huang/zhiauth/config/zhiserver.tailc979c1.ts.net.crt";
    std::string key_path = "/home/huang/zhiauth/config/zhiserver.tailc979c1.ts.net.key";
    
    zhiauth_core_init(db_path.c_str(), master_key.c_str(), g_config["network"]["auth_port"].get<int>(), g_config["network"]["kcp_data_port"].get<int>(), g_config["network"]["quic_data_port"].get<int>(), crt_path.c_str(), key_path.c_str(), g_config["kcp_tuning"]["nodelay"].get<int>(), g_config["kcp_tuning"]["interval"].get<int>(), g_config["kcp_tuning"]["resend"].get<int>(), g_config["kcp_tuning"]["nc"].get<int>(), g_config["kcp_tuning"]["snd_wnd"].get<int>(), g_config["kcp_tuning"]["rcv_wnd"].get<int>());

    std::thread watchdog(watchdog_loop);
    watchdog.join(); 
    return 0;
}
