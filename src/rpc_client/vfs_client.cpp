#include "rpc_client/vfs_client.h"
#include "rpc_client/crypto_box.h"
#include "rpc_client/vfs_packet.h"
#include "common/logger.h"
#include <iostream>
#include <chrono>
#include <iomanip>
#include <sstream>

using asio::ip::udp;

extern void handle_server_session_signal(uint8_t signal_code);

static bool encode_app_payload(const std::vector<uint8_t>& plain, const std::string& key,
                               bool use_crypto, std::vector<uint8_t>& wire) {
    if (use_crypto) {
        const bool ok = CryptoBox::encrypt_payload(plain, key, wire);
        ZHI_LOG_DEBUG("[APP-CRYPTO][TX] mode=ON bytes=" + std::to_string(plain.size()) +
                      " result=" + std::string(ok ? "ok" : "FAILED"));
        return ok;
    }
    wire = plain;
    ZHI_LOG_DEBUG("[APP-CRYPTO][TX] mode=OFF bytes=" + std::to_string(plain.size()) +
                  " result=raw-over-Tailscale");
    return true;
}
static bool decode_app_payload(const std::vector<uint8_t>& wire, const std::string& key,
                               bool use_crypto, std::vector<uint8_t>& plain) {
    if (use_crypto) {
        const bool ok = CryptoBox::decrypt_payload(wire, key, plain);
        ZHI_LOG_DEBUG("[APP-CRYPTO][RX] mode=ON bytes=" + std::to_string(wire.size()) +
                      " result=" + std::string(ok ? "ok" : "FAILED"));
        return ok;
    }
    plain = wire;
    ZHI_LOG_DEBUG("[APP-CRYPTO][RX] mode=OFF bytes=" + std::to_string(wire.size()) +
                  " result=raw-over-Tailscale");
    return true;
}

static uint32_t crc32_hash(const std::string& str) {
    uint32_t crc = 0xFFFFFFFF;
    for (char c : str) {
        crc ^= static_cast<uint32_t>(c);
        for (int i = 0; i < 8; i++) crc = (crc & 1) ? (crc >> 1) ^ 0xEDB88320 : crc >> 1;
    }
    return ~crc;
}

VfsClient::VfsClient(const std::string& server_ip, uint16_t port, const std::string& sym_key, int mtu,
                     int nodelay, int interval, int resend, int nc, int snd_wnd, int rcv_wnd, const std::string& hwid, bool app_crypto_enabled)
    : socket_(io_context_, udp::endpoint(udp::v4(), 0)), is_running_(false), 
      recv_buffer_(16777216), kcp_cb_(nullptr), sym_key_(sym_key), mtu_(mtu),
      nodelay_(nodelay), interval_(interval), resend_(resend), nc_(nc), snd_wnd_(snd_wnd), rcv_wnd_(rcv_wnd),
      use_app_crypto_(app_crypto_enabled)
{
    client_id_ = crc32_hash(hwid);
    asio::ip::udp::resolver resolver(io_context_);
    server_endpoint_ = *resolver.resolve(udp::v4(), server_ip, std::to_string(port)).begin();
    try { socket_.set_option(asio::socket_base::receive_buffer_size(16777216)); socket_.set_option(asio::socket_base::send_buffer_size(16777216)); } catch(...) {}
}

VfsClient::~VfsClient() { stop(); }

void VfsClient::update_server_endpoint(const std::string& new_server_ip, uint16_t new_port,
                                         bool app_crypto_enabled, int route_mtu) {
    asio::ip::udp::endpoint next_endpoint;
    try {
        asio::ip::udp::resolver resolver(io_context_);
        next_endpoint = *resolver.resolve(udp::v4(), new_server_ip, std::to_string(new_port)).begin();
    } catch (...) {
        ZHI_LOG_ERR("[KCP-ROAMING] Không phân giải được endpoint mới: " + new_server_ip);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(kcp_mutex_);
        server_endpoint_ = next_endpoint;
        use_app_crypto_.store(app_crypto_enabled);
        if (route_mtu > 100) mtu_ = route_mtu;
        if (!app_crypto_enabled && mtu_ > 1280) mtu_ = 1280;

        if (kcp_cb_) ikcp_release(kcp_cb_);
        kcp_cb_ = ikcp_create(0x11223344, this);
        if (!kcp_cb_) {
            ZHI_LOG_ERR("[KCP-ROAMING] Không tạo lại được KCP control block");
            return;
        }

        kcp_cb_->output = kcp_output_callback;
        ikcp_nodelay(kcp_cb_, nodelay_, interval_, resend_, nc_);
        ikcp_wndsize(kcp_cb_, snd_wnd_, rcv_wnd_);
        kcp_cb_->stream = 0;
        ikcp_setmtu(kcp_cb_, mtu_ > 100 ? mtu_ - 56 : 1350);
        kcp_cb_->rx_minrto = 10;
    }

    {
        std::lock_guard<std::mutex> lock(rpc_map_mutex_);
        for (auto& item : rpc_map_) {
            auto& ctx = item.second;
            std::lock_guard<std::mutex> ctx_lock(ctx->mtx);
            ctx->response.clear();
            ctx->done = true;
            ctx->cv.notify_all();
        }
        rpc_map_.clear();
    }

    ZHI_LOG_INFO("[KCP-ROAMING] Đã reset KCP sequence; endpoint=" + new_server_ip +
                 ":" + std::to_string(new_port) +
                 " app_crypto=" + std::string(app_crypto_enabled ? "ON" : "OFF") +
                 " route_mtu=" + std::to_string(mtu_));
}

int VfsClient::get_pending_send_count() {
    std::lock_guard<std::mutex> lock(kcp_mutex_);
    if (!kcp_cb_) return 0;
    return ikcp_waitsnd(kcp_cb_);
}

bool VfsClient::start() {
    if (is_running_) return true;
    is_running_ = true;
    kcp_cb_ = ikcp_create(0x11223344, this);
    kcp_cb_->output = kcp_output_callback;
    
    ikcp_nodelay(kcp_cb_, nodelay_, interval_, resend_, nc_);
    int safe_mtu = (mtu_ > 100) ? (mtu_ - 56) : 1350; 
    ikcp_wndsize(kcp_cb_, snd_wnd_, rcv_wnd_); 
    kcp_cb_->stream = 0; ikcp_setmtu(kcp_cb_, safe_mtu); kcp_cb_->rx_minrto = 10;
    
    ZHI_LOG_INFO("[KCP-ENGINE] Mở đường hầm C++ KCP: NoDelay=" + std::to_string(nodelay_) + " MTU=" + std::to_string(safe_mtu));
    io_thread_ = std::thread(&VfsClient::receive_loop, this);
    timer_thread_ = std::thread(&VfsClient::kcp_update_loop, this);
    return true;
}

void VfsClient::stop() {
    if (!is_running_) return;
    is_running_ = false;
    std::error_code ec; socket_.shutdown(asio::ip::udp::socket::shutdown_both, ec); socket_.close(ec);
    if (io_thread_.joinable()) io_thread_.join();
    if (timer_thread_.joinable()) timer_thread_.join();
    if (kcp_cb_) { ikcp_release(kcp_cb_); kcp_cb_ = nullptr; }
}

int VfsClient::kcp_output_callback(const char* buf, int len, ikcpcb* kcp, void* user) {
    VfsClient* client = static_cast<VfsClient*>(user);
    std::error_code ec; client->socket_.send_to(asio::buffer(buf, len), client->server_endpoint_, 0, ec);
    return 0;
}

void VfsClient::receive_loop() {
    while (is_running_) {
        std::error_code ec; asio::ip::udp::endpoint sender;
        size_t bytes_recvd = socket_.receive_from(asio::buffer(recv_buffer_), sender, 0, ec);
        if (ec || bytes_recvd == 0) continue;

        std::lock_guard<std::mutex> lock(kcp_mutex_);
        int kcp_res = ikcp_input(kcp_cb_, reinterpret_cast<const char*>(recv_buffer_.data()), bytes_recvd);
        
        if (kcp_res < 0) {
            std::vector<uint8_t> raw_payload(recv_buffer_.data(), recv_buffer_.data() + bytes_recvd);
            std::vector<uint8_t> plaintext;
            if (decode_app_payload(raw_payload, sym_key_, use_app_crypto_.load(), plaintext) && plaintext.size() >= sizeof(VfsPacketHeader)) {
                VfsPacketHeader* hdr = reinterpret_cast<VfsPacketHeader*>(plaintext.data());
                if (hdr->opcode == VfsOpcode::OP_PING || hdr->opcode == VfsOpcode::OP_DEATH_WARNING || hdr->opcode == VfsOpcode::OP_LOGOUT) {
                    if (hdr->opcode == VfsOpcode::OP_DEATH_WARNING || hdr->opcode == VfsOpcode::OP_LOGOUT) {
                        ZHI_LOG_WARN("[KCP-ENGINE] [SESSION-CONTROL] Nhận 0xDE/0xDD từ Server; xử lý phiên...");
                        std::thread([signal_code = static_cast<uint8_t>(hdr->opcode)]() {
                            handle_server_session_signal(signal_code);
                        }).detach();
                        continue; 
                    }
                    
                    uint64_t full_session_id;
                    memcpy(&full_session_id, plaintext.data() + 5, 8);
                    uint32_t req_id = (uint32_t)(full_session_id & 0xFFFFFFFF);
                    
                    if (hdr->opcode == VfsOpcode::OP_PING) {
                        ZHI_LOG_DEBUG("[DEBUG-CLIENT-RECV] 🟢 Bắt được PING BYPASS KCP | ReqID=" + std::to_string(req_id));
                    }

                    std::lock_guard<std::mutex> rpc_lock(rpc_map_mutex_);
                    auto it = rpc_map_.find(req_id);
                    if (it != rpc_map_.end()) {
                        it->second->response = plaintext;
                        it->second->done = true;
                        it->second->cv.notify_all();
                    }
                }
            }
            continue; 
        }
        
        int len;
        while ((len = ikcp_peeksize(kcp_cb_)) > 0) {
            std::vector<uint8_t> encrypted_payload(len);
            if (ikcp_recv(kcp_cb_, reinterpret_cast<char*>(encrypted_payload.data()), len) < 0) break;

            std::vector<uint8_t> plaintext;
            if (decode_app_payload(encrypted_payload, sym_key_, use_app_crypto_.load(), plaintext) && plaintext.size() >= sizeof(VfsPacketHeader)) {
                VfsPacketHeader* hdr = reinterpret_cast<VfsPacketHeader*>(plaintext.data());
                
                if (hdr->opcode == VfsOpcode::OP_DEATH_WARNING || hdr->opcode == VfsOpcode::OP_LOGOUT) {
                    ZHI_LOG_WARN("[KCP-ENGINE] [SESSION-CONTROL] Nhận 0xDE/0xDD từ Server; xử lý phiên...");
                    std::thread([signal_code = static_cast<uint8_t>(hdr->opcode)]() {
                            handle_server_session_signal(signal_code);
                        }).detach();
                    continue; 
                }

                uint64_t full_session_id;
                memcpy(&full_session_id, plaintext.data() + 5, 8);
                uint32_t req_id = (uint32_t)(full_session_id & 0xFFFFFFFF);
                
                if (hdr->opcode == VfsOpcode::OP_PING) {
                     ZHI_LOG_DEBUG("[DEBUG-CLIENT-RECV] 🟢 Nhận lại Ping (Đã qua KCP) ReqID=" + std::to_string(req_id));
                }

                std::lock_guard<std::mutex> rpc_lock(rpc_map_mutex_);
                auto it = rpc_map_.find(req_id);
                if (it != rpc_map_.end()) {
                    it->second->response = plaintext;
                    it->second->done = true;
                    it->second->cv.notify_all();
                }
            }
        }
    }
}

void VfsClient::kcp_update_loop() {
    while (is_running_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        uint32_t clock = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        std::lock_guard<std::mutex> lock(kcp_mutex_);
        if (kcp_cb_) ikcp_update(kcp_cb_, clock);
    }
}

std::vector<uint8_t> VfsClient::send_rpc_sync(const std::vector<uint8_t>& payload, uint32_t req_id, int timeout_override_sec) {
    auto ctx = std::make_shared<RpcContext>();
    { std::lock_guard<std::mutex> lock(rpc_map_mutex_); rpc_map_[req_id] = ctx; }

    int timeout_limit = 5; 
    bool is_ping = false;
    
    std::vector<uint8_t> fixed_payload = payload;

    if (fixed_payload.size() >= sizeof(VfsPacketHeader)) {
        VfsPacketHeader* hdr = reinterpret_cast<VfsPacketHeader*>(fixed_payload.data());
        
        uint64_t full_session_id = ((uint64_t)client_id_ << 32) | (req_id & 0xFFFFFFFF);
        memcpy(fixed_payload.data() + 5, &full_session_id, 8);

        if (hdr->opcode == VfsOpcode::OP_READ || hdr->opcode == VfsOpcode::OP_WRITE) {
            timeout_limit = 30; 
        }
        if (hdr->opcode == VfsOpcode::OP_PING) {
            is_ping = true;
        }
    }

    if (timeout_override_sec > 0) timeout_limit = timeout_override_sec;

    std::vector<uint8_t> encrypted;
    if (encode_app_payload(fixed_payload, sym_key_, use_app_crypto_.load(), encrypted)) {
        if (is_ping) {
            ZHI_LOG_DEBUG("[DEBUG-CLIENT-SEND] 🔵 Gửi PING BYPASS UDP | ReqID=" + std::to_string(req_id));
            std::error_code ec; 
            socket_.send_to(asio::buffer(encrypted.data(), encrypted.size()), server_endpoint_, 0, ec);
        } else {
            std::lock_guard<std::mutex> lock(kcp_mutex_);
            ikcp_send(kcp_cb_, reinterpret_cast<const char*>(encrypted.data()), encrypted.size());
            ikcp_flush(kcp_cb_);
        }
    }

    std::unique_lock<std::mutex> wait_lock(ctx->mtx);
    if (ctx->cv.wait_for(wait_lock, std::chrono::seconds(timeout_limit), [&]{ return ctx->done; })) {
        std::vector<uint8_t> res = ctx->response;
        std::lock_guard<std::mutex> clean_lock(rpc_map_mutex_); rpc_map_.erase(req_id);
        return res;
    }

    if (is_ping) {
        ZHI_LOG_WARN("[DEBUG-CLIENT-TIMEOUT] 🔴 Timeout gói PING ReqID=" + std::to_string(req_id));
    } else {
        ZHI_LOG_WARN("[KCP-TIMEOUT] Quá hạn " + std::to_string(timeout_limit) + "s cho ReqID: " + std::to_string(req_id) + " -> Ổ đĩa Server quá tải I/O. Chuyển sang kênh dự phòng MsQUIC.");
    }
    
    std::lock_guard<std::mutex> clean_lock(rpc_map_mutex_); rpc_map_.erase(req_id);
    return {};
}

void VfsClient::send_rpc_async(const std::vector<uint8_t>& payload, uint32_t req_id) {
    auto start_time = std::chrono::high_resolution_clock::now();

    std::vector<uint8_t> fixed_payload = payload;
    if (fixed_payload.size() >= sizeof(VfsPacketHeader)) {
        uint64_t full_session_id = ((uint64_t)client_id_ << 32) | (req_id & 0xFFFFFFFF);
        memcpy(fixed_payload.data() + 5, &full_session_id, 8);
    }

    std::vector<uint8_t> encrypted;
    if (encode_app_payload(fixed_payload, sym_key_, use_app_crypto_.load(), encrypted)) {
        std::lock_guard<std::mutex> lock(kcp_mutex_);
        ikcp_send(kcp_cb_, reinterpret_cast<const char*>(encrypted.data()), encrypted.size());
        ikcp_flush(kcp_cb_);
    }
}
