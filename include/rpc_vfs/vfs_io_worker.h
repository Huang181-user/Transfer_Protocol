
#ifndef ZHIAUTH_VFS_IO_WORKER_H
#define ZHIAUTH_VFS_IO_WORKER_H

#include <string>
#include <vector>
#include <cstdint>
#include <sys/stat.h>

class VfsIoWorker {
public:
    // Khởi tạo shared root. Gọi một lần lúc worker startup.
    static bool init(const std::string& shared_root);
    static void shutdown();

    static bool read_block(
        const std::string& path,
        uint64_t offset,
        uint32_t length,
        std::vector<uint8_t>& out_buffer
    );

    static bool write_block(
        const std::string& path,
        uint64_t offset,
        const std::vector<uint8_t>& data
    );

    static bool stat_file(
        const std::string& path,
        uint64_t& out_size,
        bool& out_is_dir
    );

    static bool stat_path(const std::string& path, struct stat& out_stat);

    static bool list_directory(
        const std::string& path,
        std::string& out_list
    );

    static bool mkdir_path(const std::string& path, uint32_t mode = 0755);
    static bool delete_path(const std::string& path);
    static bool truncate_file(const std::string& path, uint64_t size);
    static bool rename_path(const std::string& old_path, const std::string& new_path);

    static void close_cached_fd(const std::string& path);
};

#endif
