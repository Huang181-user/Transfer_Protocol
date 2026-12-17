#define FUSE_USE_VERSION 31
#include <fuse3/fuse.h>
#include "vfs/fuse_driver.h"
#include "rpc_client/vfs_packet.h"
#include "rpc_client/vfs_client.h"
#include "rpc_quic/msquic_client.h"
#include "common/logger.h"
#include <cstring>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <atomic>
#include <unordered_map>
#include <mutex>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <cstdint>

extern VfsClient* g_vfs_client;
extern bool trigger_emergency_reauth();

std::string g_remote_base;
std::atomic<uint32_t> g_req_id{1};
static unsigned char g_kcp_mount_context = 0;
static unsigned char g_quic_mount_context = 0;
static std::atomic<bool> g_kcp_primary{true};

struct FileMeta { bool is_dir; uint64_t size; uint32_t mode; time_t exp; uint64_t mtime; uint64_t ctime; uint64_t atime; };
static std::unordered_map<std::string, FileMeta> g_ram_cache;
static std::mutex g_cache_mtx;

// Hàm kiểm tra RPC trả về CỦA CÁC THAO TÁC FILE (Bỏ đoạn check 0xFF tử hình ở đây)
static bool is_rpc_ok(const std::vector<uint8_t>& res) {
    if (res.size() < sizeof(VfsPacketHeader)) return false;
    const VfsPacketHeader* hdr = reinterpret_cast<const VfsPacketHeader*>(res.data());
    return hdr->opcode != VfsOpcode::OP_ERROR;
}

void InjectBulkCache(const std::string& parentPath, const std::vector<uint8_t>& payload) {
    std::lock_guard<std::mutex> lock(g_cache_mtx);
    if (payload.size() <= sizeof(VfsPacketHeader)) return;
    const uint8_t* p = payload.data() + sizeof(VfsPacketHeader);
    size_t total = payload.size() - sizeof(VfsPacketHeader);
    size_t cur = 0;
    while (cur + 39 <= total) {
        uint16_t nameLen; memcpy(&nameLen, p + cur, 2);
        uint8_t isDir = p[cur + 2];
        uint64_t size; memcpy(&size, p + cur + 3, 8);
        uint64_t mtime; memcpy(&mtime, p + cur + 11, 8);
        uint64_t ctime; memcpy(&ctime, p + cur + 19, 8);
        uint64_t atime; memcpy(&atime, p + cur + 27, 8);
        uint32_t mode; memcpy(&mode, p + cur + 35, 4);
        cur += 39;
        if (cur + nameLen > total) break;
        std::string name((char*)(p + cur), nameLen);
        cur += nameLen;
        std::string fullPath = parentPath + "/" + name;
        if (parentPath == "/") fullPath = "/" + name;
        g_ram_cache[fullPath] = {isDir == 1, size, mode, time(NULL) + 5, mtime, ctime, atime};
    }
}

bool CheckRAMCache(const std::string& fullPath, FileMeta& out_meta) {
    std::lock_guard<std::mutex> lock(g_cache_mtx);
    auto it = g_ram_cache.find(fullPath);
    if (it != g_ram_cache.end() && time(NULL) < it->second.exp) {
        out_meta = it->second; return true;
    }
    return false;
}

void RemoveFromRAMCache(const std::string& fullPath) {
    std::lock_guard<std::mutex> lock(g_cache_mtx); g_ram_cache.erase(fullPath);
}

static int rpc_timeout_seconds(VfsOpcode opcode, uint32_t read_len, size_t write_len) {
    if (opcode == VfsOpcode::OP_PING) return 5;

    if (opcode == VfsOpcode::OP_READ || opcode == VfsOpcode::OP_WRITE) {
        const uint64_t bytes = opcode == VfsOpcode::OP_READ ? read_len : write_len;
        const uint64_t chunks = bytes / (256 * 1024) + (bytes % (256 * 1024) != 0);
        const uint64_t seconds = 30 + chunks * 5;
        return static_cast<int>(seconds > 120 ? 120 : seconds);
    }

    return 15; // STAT/LIST and other metadata/control operations
}

std::vector<uint8_t> DispatchRpc(VfsOpcode opcode, const std::string& path, uint64_t offset, uint32_t reqLen, const std::vector<uint8_t>& in_data, int override_kcp = -1, bool is_async = false) {
    bool use_kcp = true;
    if (override_kcp != -1) {
        use_kcp = (override_kcp == 1);
    } else if (fuse_get_context() != nullptr) {
        void* mount_context = fuse_get_context()->private_data;
        if (mount_context == static_cast<void*>(&g_kcp_mount_context)) {
            use_kcp = true;
        } else if (mount_context == static_cast<void*>(&g_quic_mount_context)) {
            use_kcp = false;
        }
    }

    const int rpc_timeout = rpc_timeout_seconds(opcode, reqLen, in_data.size());

    for (int attempt = 0; attempt < 3; ++attempt) {
        uint32_t req_id = g_req_id.fetch_add(1);
        uint32_t data_len = (opcode == VfsOpcode::OP_READ) ? reqLen : in_data.size();
        std::vector<uint8_t> req(sizeof(VfsPacketHeader) + path.size() + in_data.size());
        
        VfsPacketHeader* hdr = reinterpret_cast<VfsPacketHeader*>(req.data());
        hdr->magic = 0x5A484941; hdr->opcode = opcode; 
        if (g_vfs_client) {
            hdr->session_id = ((uint64_t)g_vfs_client->get_client_id() << 32) | req_id;
        } else {
            hdr->session_id = req_id;
        }
        hdr->offset = offset; hdr->data_len = data_len; hdr->path_len = path.size();

        memcpy(req.data() + sizeof(VfsPacketHeader), path.data(), path.size());
        if (!in_data.empty()) memcpy(req.data() + sizeof(VfsPacketHeader) + path.size(), in_data.data(), in_data.size());

        if (use_kcp && g_vfs_client && g_kcp_primary.load()) {
            if (is_async) {
                g_vfs_client->send_rpc_async(req, req_id);
                return {1}; 
            } else {
                auto res = g_vfs_client->send_rpc_sync(req, req_id, rpc_timeout);
                if (!res.empty() && res.size() >= sizeof(VfsPacketHeader)) return res;
                g_kcp_primary.store(false);
                ZHI_LOG_WARN("[FUSE-ROUTE][KCP-DOWN] KCP không trả lời; các lượt duyệt tiếp theo đi thẳng MsQuic cho tới khi reauth.");
            }
        }
        
        if (is_async) {
            MsQuicClient::send_vfs_async(req, req_id);
            return {1};
        } else {
            auto fallback_res = MsQuicClient::send_vfs_sync(req, req_id, rpc_timeout);
            if (!fallback_res.empty() && fallback_res.size() >= sizeof(VfsPacketHeader)) {
                ZHI_LOG_INFO("[FUSE-ROUTE][QUIC-RESPONSE] req_id=" + std::to_string(req_id) +
                             " path=" + path + " bytes=" + std::to_string(fallback_res.size()));
                return fallback_res;
            }
            ZHI_LOG_WARN("[FUSE-ROUTE][QUIC-NO-REPLY] req_id=" + std::to_string(req_id) +
                         " path=" + path);
        }

        ZHI_LOG_WARN("[SHIELD-1&2] ⚠️ Kết nối bị đóng khi đang thao tác '" + path + "' (Thử nghiệm " + std::to_string(attempt+1) + "/3). Tự động Re-Auth bằng Token và lưu lại...");
        if (!trigger_emergency_reauth()) std::this_thread::sleep_for(std::chrono::seconds(2));
    }
    return {};
}

static int vfs_rpc_error_errno(const std::vector<uint8_t>& res) {
    if (res.empty()) return -ETIMEDOUT;
    if (res.size() < sizeof(VfsPacketHeader)) return -EIO;

    const auto* hdr = reinterpret_cast<const VfsPacketHeader*>(res.data());
    if (hdr->magic != 0x5A484941 || hdr->opcode != VfsOpcode::OP_ERROR) return -EIO;

    const char* body = reinterpret_cast<const char*>(res.data() + sizeof(VfsPacketHeader));
    std::string message(body, res.size() - sizeof(VfsPacketHeader));
    std::transform(message.begin(), message.end(), message.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (message.find("not found") != std::string::npos ||
        message.find("no such file") != std::string::npos ||
        message.find("does not exist") != std::string::npos ||
        message.find("enoent") != std::string::npos) {
        return -ENOENT;
    }
    return -ENOENT;
}

static int vfs_getattr(const char* path, struct stat* stbuf, struct fuse_file_info* fi) {
    memset(stbuf, 0, sizeof(struct stat));
    std::string full_path = g_remote_base;
    if (std::string(path) != "/") full_path += path;

    if (std::string(path) == "/" || full_path == g_remote_base) {
        stbuf->st_mode = S_IFDIR | 0777; stbuf->st_nlink = 2; stbuf->st_uid = getuid(); stbuf->st_gid = getgid(); 
        stbuf->st_mtime = time(NULL); stbuf->st_atime = time(NULL); stbuf->st_ctime = time(NULL);
        return 0;
    }

    FileMeta meta;
    if (CheckRAMCache(full_path, meta)) {
        stbuf->st_mode = meta.is_dir ? (S_IFDIR | 0777) : meta.mode;
        stbuf->st_nlink = meta.is_dir ? 2 : 1; stbuf->st_size = meta.size;
        stbuf->st_uid = getuid(); stbuf->st_gid = getgid();
        stbuf->st_mtime = meta.mtime; stbuf->st_atime = meta.atime; stbuf->st_ctime = meta.ctime;
        return 0;
    }

    auto res = DispatchRpc(VfsOpcode::OP_STAT, full_path, 0, 0, {});
    if (res.empty()) return -ETIMEDOUT;
    if (res.size() < sizeof(VfsPacketHeader)) return -EIO;
    const auto* response_hdr = reinterpret_cast<const VfsPacketHeader*>(res.data());
    if (response_hdr->magic != 0x5A484941) return -EIO;
    if (response_hdr->opcode == VfsOpcode::OP_ERROR) return vfs_rpc_error_errno(res);
    if (res.size() < sizeof(VfsPacketHeader) + 37) return -EIO;

    uint8_t* payload = res.data() + sizeof(VfsPacketHeader);
    uint64_t size; memcpy(&size, payload, 8); uint8_t isDir = payload[8];
    uint64_t mtime, ctime, atime;
    memcpy(&mtime, payload + 9, 8); memcpy(&ctime, payload + 17, 8); memcpy(&atime, payload + 25, 8);
    uint32_t modeRaw; memcpy(&modeRaw, payload + 33, 4);

    stbuf->st_mode = isDir ? (S_IFDIR | 0777) : modeRaw;
    stbuf->st_nlink = isDir ? 2 : 1; stbuf->st_size = size;
    stbuf->st_uid = getuid(); stbuf->st_gid = getgid();
    stbuf->st_mtime = mtime; stbuf->st_ctime = ctime; stbuf->st_atime = atime;
    
    std::lock_guard<std::mutex> lock(g_cache_mtx);
    g_ram_cache[full_path] = {isDir == 1, size, modeRaw, time(NULL) + 5, mtime, ctime, atime};
    
    return 0;
}

static ino_t string_to_ino(const std::string& path) {
    ino_t hash = 5381; for (char c : path) hash = ((hash << 5) + hash) + c; return hash;
}

static int vfs_readdir(const char* path, void* buf, fuse_fill_dir_t filler, off_t offset, struct fuse_file_info* fi, enum fuse_readdir_flags flags) {
    std::string full_path = g_remote_base;
    if (std::string(path) != "/") full_path += path;

    filler(buf, ".", NULL, 0, static_cast<fuse_fill_dir_flags>(0)); filler(buf, "..", NULL, 0, static_cast<fuse_fill_dir_flags>(0));

    auto res = DispatchRpc(VfsOpcode::OP_LIST, full_path, 0, 0, {});
    if (res.empty()) return -ETIMEDOUT;
    if (res.size() < sizeof(VfsPacketHeader)) return -EIO;
    const auto* response_hdr = reinterpret_cast<const VfsPacketHeader*>(res.data());
    if (response_hdr->magic != 0x5A484941) return -EIO;
    if (response_hdr->opcode == VfsOpcode::OP_ERROR) return vfs_rpc_error_errno(res);
    if (res.size() == sizeof(VfsPacketHeader)) return 0;
    InjectBulkCache(full_path, res);

    uint8_t* p = res.data() + sizeof(VfsPacketHeader);
    size_t total = res.size() - sizeof(VfsPacketHeader); size_t cur = 0;

    while (cur + 39 <= total) {
        uint16_t nameLen; memcpy(&nameLen, p + cur, 2); uint8_t isDir = p[cur + 2];
        uint64_t size; memcpy(&size, p + cur + 3, 8);
        uint64_t mtime; memcpy(&mtime, p + cur + 11, 8);
        uint64_t ctime; memcpy(&ctime, p + cur + 19, 8);
        uint64_t atime; memcpy(&atime, p + cur + 27, 8);
        uint32_t mode; memcpy(&mode, p + cur + 35, 4);
        cur += 39; if (cur + nameLen > total) break;
        std::string name((char*)(p + cur), nameLen); cur += nameLen;
        struct stat st; memset(&st, 0, sizeof(st));
        st.st_ino = string_to_ino(full_path + "/" + name);
        st.st_mode = isDir ? (S_IFDIR | 0777) : mode;
        st.st_size = size; st.st_mtime = mtime; st.st_ctime = ctime; st.st_atime = atime;
        filler(buf, name.c_str(), &st, 0, static_cast<fuse_fill_dir_flags>(0));
    }
    return 0;
}

static int vfs_read(const char* path, char* buf, size_t size, off_t offset, struct fuse_file_info* fi) {
    std::string full_path = g_remote_base;
    if (std::string(path) != "/") full_path += path;
    auto res = DispatchRpc(VfsOpcode::OP_READ, full_path, offset, size, {});
    if (!is_rpc_ok(res)) return -EIO;
    size_t data_sz = res.size() - sizeof(VfsPacketHeader);
    if (data_sz > 0) memcpy(buf, res.data() + sizeof(VfsPacketHeader), data_sz);
    return data_sz;
}

static int vfs_write(const char* path, const char* buf, size_t size, off_t offset, struct fuse_file_info* fi) {
    std::string full_path = g_remote_base;
    if (std::string(path) != "/") full_path += path;
    RemoveFromRAMCache(full_path);
    if (size == 0) {
        auto res = DispatchRpc(VfsOpcode::OP_WRITE, full_path, offset, 0, {}, -1, false);
        return is_rpc_ok(res) ? 0 : -EIO;
    }
    std::vector<uint8_t> data(buf, buf + size);
    auto res = DispatchRpc(VfsOpcode::OP_WRITE, full_path, offset, 0, data, -1, false);
    return is_rpc_ok(res) ? size : -EIO;
}

static int vfs_mkdir(const char* path, mode_t mode) {
    std::string full_path = g_remote_base;
    if (std::string(path) != "/") full_path += path;
    auto res = DispatchRpc(VfsOpcode::OP_MKDIR, full_path, 0, 0, {});
    return is_rpc_ok(res) ? 0 : -EIO;
}

static int vfs_unlink(const char* path) {
    std::string full_path = g_remote_base;
    if (std::string(path) != "/") full_path += path;
    RemoveFromRAMCache(full_path);
    auto res = DispatchRpc(VfsOpcode::OP_DELETE, full_path, 0, 0, {});
    return is_rpc_ok(res) ? 0 : -EIO;
}

static int vfs_rmdir(const char* path) { return vfs_unlink(path); }

static int vfs_rename(const char* oldpath, const char* newpath, unsigned int flags) {
    std::string full_old = g_remote_base; if (std::string(oldpath) != "/") full_old += oldpath;
    std::string full_new = g_remote_base; if (std::string(newpath) != "/") full_new += newpath;
    RemoveFromRAMCache(full_old); RemoveFromRAMCache(full_new);
    std::vector<uint8_t> new_p(full_new.begin(), full_new.end());
    auto res = DispatchRpc(VfsOpcode::OP_RENAME, full_old, 0, 0, new_p);
    return is_rpc_ok(res) ? 0 : -EIO;
}

static int vfs_create(const char* path, mode_t mode, struct fuse_file_info* fi) {
    std::string full_path = g_remote_base;
    if (std::string(path) != "/") full_path += path;
    auto res = DispatchRpc(VfsOpcode::OP_WRITE, full_path, 0, 0, {}); 
    return is_rpc_ok(res) ? 0 : -EIO;
}

static int vfs_truncate(const char* path, off_t size, struct fuse_file_info* fi) {
    std::string full_path = g_remote_base;
    if (std::string(path) != "/") full_path += path;
    RemoveFromRAMCache(full_path);
    auto res = DispatchRpc(VfsOpcode::OP_TRUNCATE, full_path, size, 0, {});
    return is_rpc_ok(res) ? 0 : -EIO;
}

static int vfs_open(const char* path, struct fuse_file_info* fi) { return 0; }
static int vfs_fsync(const char* path, int isdatasync, struct fuse_file_info* fi) { return 0; }
static int vfs_flush(const char* path, struct fuse_file_info* fi) { return 0; }

static int vfs_statfs(const char*, struct statvfs* stbuf) {
    if (!stbuf) return -EINVAL;
    memset(stbuf, 0, sizeof(*stbuf));

    constexpr uint64_t kVirtualCapacityBytes = 1ULL * 1024 * 1024 * 1024 * 1024;
    constexpr uint64_t kBlockSize = 4096;
    constexpr uint64_t kVirtualInodeCount = 1ULL << 30;
    const auto blocks = static_cast<fsblkcnt_t>(kVirtualCapacityBytes / kBlockSize);
    const auto inodes = static_cast<fsfilcnt_t>(kVirtualInodeCount);

    stbuf->f_bsize = static_cast<unsigned long>(kBlockSize);
    stbuf->f_frsize = static_cast<unsigned long>(kBlockSize);
    stbuf->f_blocks = blocks;
    stbuf->f_bfree = blocks;
    stbuf->f_bavail = blocks;
    stbuf->f_files = inodes;
    stbuf->f_ffree = inodes;
    stbuf->f_favail = inodes;
    stbuf->f_namemax = 255;
    return 0;
}

static struct fuse_operations vfs_oper = {
    .getattr = vfs_getattr, .mkdir = vfs_mkdir, .unlink = vfs_unlink, .rmdir = vfs_rmdir, .rename = vfs_rename, .truncate = vfs_truncate,
    .open = vfs_open, .read = vfs_read, .write = vfs_write, .statfs = vfs_statfs, .flush = vfs_flush, .fsync = vfs_fsync, .readdir = vfs_readdir, .create = vfs_create,
};

void FuseDriver::reset_kcp_primary() {
    g_kcp_primary.store(true);
    ZHI_LOG_INFO("[FUSE-ROUTE] Reauth xong; cho phép thử KCP lại.");
}

int FuseDriver::start_fuse(const std::string& mountpoint, const std::string& remote_base, bool use_kcp) {
    g_remote_base = remote_base;
    char* argv[] = { 
        (char*)"zhiauth_fuse", 
        (char*)mountpoint.c_str(), 
        (char*)"-f", 
        (char*)"-o", 
        (char*)"allow_other,kernel_cache,auto_cache,entry_timeout=3,attr_timeout=3,negative_timeout=0,ac_attr_timeout=3" 
    };
    ZHI_LOG_INFO("[FUSE-DRIVER] mount=" + mountpoint + " backend=" +
                 std::string(use_kcp ? "KCP (MsQuic fallback)" : "MsQuic"));
    void* mount_context = use_kcp
        ? static_cast<void*>(&g_kcp_mount_context)
        : static_cast<void*>(&g_quic_mount_context);
    return fuse_main(5, argv, &vfs_oper, mount_context);
}
