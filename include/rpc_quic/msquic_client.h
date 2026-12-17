#ifndef ZHIAUTH_MSQUIC_CLIENT_H
#define ZHIAUTH_MSQUIC_CLIENT_H
#include <msquic.h>
#include <string>
#include <vector>
#include <future>

class MsQuicClient {
public:
    static bool initialize(const std::string& server_ip, uint16_t auth_port, uint16_t data_port = 0);
    static bool connect_data(const std::string& server_ip, uint16_t data_port);
    static bool reconnect_auth(const std::string& server_ip, uint16_t auth_port);
    static void shutdown();
    static std::string auth_sync(const std::string& payload, int timeout_sec = 5);
    
    static std::vector<uint8_t> send_vfs_sync(const std::vector<uint8_t>& payload, uint32_t req_id, int timeout_sec = 15);
    static bool send_vfs_async(const std::vector<uint8_t>& payload, uint32_t req_id);
private:
    static QUIC_STATUS QUIC_API RpcStreamCallback(HQUIC Stream, void* Context, QUIC_STREAM_EVENT* Event);
    static QUIC_STATUS QUIC_API AuthStreamCallback(HQUIC Stream, void* Context, QUIC_STREAM_EVENT* Event);
    static QUIC_STATUS QUIC_API ClientConnCallback(HQUIC Connection, void* Context, QUIC_CONNECTION_EVENT* Event);
};
#endif
