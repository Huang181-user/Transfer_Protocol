
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rpc_vfs/vfs_io_worker.h"
#include "common/logger.h"

#include <sys/syscall.h>
#include <linux/openat2.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include <cstdint>

#ifndef SYS_openat2
#error "This build requires Linux SYS_openat2 support"
#endif

namespace {

static int g_root_fd = -1;
static std::string g_root_path;
static std::mutex g_root_mutex;

static std::string normalize_root_path(const std::string& path)
{
    std::string root = path;
    while (root.size() > 1 && root.back() == '/')
        root.pop_back();
    return root;
}

static bool to_root_relative_path(
    const std::string& path,
    const std::string& root,
    std::string& relative_path
)
{
    if (path.find('\0') != std::string::npos)
        return false;

    if (path.empty()) {
        relative_path = ".";
    } else if (path.front() == '/') {
        size_t start = 0;

        if (root == "/") {
            start = 1;
        } else if (path == root) {
            relative_path = ".";
        } else if (!root.empty() && path.size() > root.size() &&
                   path.compare(0, root.size(), root) == 0 &&
                   path[root.size()] == '/') {
            start = root.size();
        } else {
            return false;
        }

        if (relative_path.empty() && start > 0) {
            while (start < path.size() && path[start] == '/')
                ++start;
            relative_path = path.substr(start);
        }
    } else {
        relative_path = path;
    }

    if (relative_path.empty())
        relative_path = ".";

    size_t start = 0;
    while (start < relative_path.size()) {
        size_t end = relative_path.find('/', start);
        if (end == std::string::npos)
            end = relative_path.size();

        if (relative_path.substr(start, end - start) == "..")
            return false;

        start = end + 1;
    }

    return true;
}

static bool valid_relative_path(const std::string& path)
{
    std::string root;
    {
        std::lock_guard<std::mutex> lock(g_root_mutex);
        if (g_root_fd < 0) {
            errno = EBADF;
            return false;
        }
        root = g_root_path;
    }

    std::string relative_path;
    return to_root_relative_path(path, root, relative_path);
}

static int safe_openat_root(
    const std::string& path,
    int flags,
    mode_t mode = 0
)
{
    int root_fd;
    std::string root_path;

    {
        std::lock_guard<std::mutex> lock(g_root_mutex);

        if (g_root_fd < 0) {
            errno = EBADF;
            return -1;
        }

        root_fd = g_root_fd;
        root_path = g_root_path;
    }

    std::string relative_path;
    if (!to_root_relative_path(path, root_path, relative_path)) {
        errno = EINVAL;
        return -1;
    }

    struct open_how how {};
    how.flags = static_cast<uint64_t>(flags | O_CLOEXEC);
    how.mode = mode;

    how.resolve =
        RESOLVE_BENEATH |
        RESOLVE_NO_MAGICLINKS |
        RESOLVE_NO_SYMLINKS |
        RESOLVE_NO_XDEV;

    return static_cast<int>(
        syscall(
            SYS_openat2,
            root_fd,
            relative_path.c_str(),
            &how,
            sizeof(how)
        )
    );
}

static bool safe_parent_path(const std::string& path)
{
    return valid_relative_path(path) && !path.empty() && path.back() != '/';
}

static bool split_parent_path(
    const std::string& path,
    std::string& parent_path,
    std::string& basename
)
{
    if (!valid_relative_path(path))
        return false;

    std::string root_path;
    {
        std::lock_guard<std::mutex> lock(g_root_mutex);
        if (g_root_fd < 0)
            return false;
        root_path = g_root_path;
    }

    std::string relative_path;
    if (!to_root_relative_path(path, root_path, relative_path) || relative_path == ".")
        return false;

    size_t slash = relative_path.find_last_of('/');
    if (slash == std::string::npos) {
        parent_path = ".";
        basename = relative_path;
    } else {
        parent_path = slash == 0 ? "." : relative_path.substr(0, slash);
        basename = relative_path.substr(slash + 1);
    }

    return !basename.empty() && basename != "." && basename != "..";
}

static int open_parent_directory(const std::string& path, std::string& basename)
{
    std::string parent_path;
    if (!split_parent_path(path, parent_path, basename)) {
        errno = EINVAL;
        return -1;
    }
    return safe_openat_root(parent_path, O_RDONLY | O_DIRECTORY);
}

}

bool VfsIoWorker::init(const std::string& shared_root)
{
    std::lock_guard<std::mutex> lock(g_root_mutex);

    if (g_root_fd >= 0) {
        ZHI_LOG_WARN("[VFS-ROOT] Root FD already initialized");
        return false;
    }

    int fd = open(
        shared_root.c_str(),
        O_RDONLY | O_DIRECTORY | O_CLOEXEC
    );

    if (fd < 0) {
        ZHI_LOG_ERR(
            "[VFS-ROOT] Cannot open shared root: " +
            std::string(strerror(errno))
        );
        return false;
    }

    g_root_fd = fd;
    g_root_path = normalize_root_path(shared_root);

    ZHI_LOG_INFO("[VFS-ROOT] Shared root initialized");
    return true;
}

void VfsIoWorker::shutdown()
{
    std::lock_guard<std::mutex> lock(g_root_mutex);

    if (g_root_fd >= 0) {
        close(g_root_fd);
        g_root_fd = -1;
    }
    g_root_path.clear();

    ZHI_LOG_INFO("[VFS-ROOT] Root FD closed");
}

bool VfsIoWorker::read_block(
    const std::string& path,
    uint64_t offset,
    uint32_t length,
    std::vector<uint8_t>& out_buffer
)
{
    if (!valid_relative_path(path) || path.empty()) {
        ZHI_LOG_WARN("[IO-READ] Invalid relative path");
        return false;
    }

    int fd = safe_openat_root(
        path,
        O_RDONLY | O_NONBLOCK
    );

    if (fd < 0) {
        ZHI_LOG_ERR(
            "[IO-READ] openat2 failed: " +
            std::string(strerror(errno))
        );
        return false;
    }

    struct stat st {};

    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        ZHI_LOG_WARN("[IO-READ] Target is not a regular file");
        return false;
    }

    out_buffer.resize(length);

    ssize_t bytes_read = pread(
        fd,
        out_buffer.data(),
        length,
        static_cast<off_t>(offset)
    );

    close(fd);

    if (bytes_read < 0) {
        out_buffer.clear();
        ZHI_LOG_ERR("[IO-READ] pread failed");
        return false;
    }

    out_buffer.resize(static_cast<size_t>(bytes_read));
    return true;
}

bool VfsIoWorker::write_block(
    const std::string& path,
    uint64_t offset,
    const std::vector<uint8_t>& data
)
{
    if (!safe_parent_path(path)) {
        ZHI_LOG_WARN("[IO-WRITE] Invalid relative path");
        return false;
    }

    int fd = safe_openat_root(
        path,
        O_WRONLY | O_CREAT | O_NONBLOCK,
        0644
    );

    if (fd < 0) {
        ZHI_LOG_ERR(
            "[IO-WRITE] openat2 failed: " +
            std::string(strerror(errno))
        );
        return false;
    }

    struct stat st {};

    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        ZHI_LOG_WARN("[IO-WRITE] Target is not a regular file");
        return false;
    }

    size_t total_written = 0;

    while (total_written < data.size()) {
        ssize_t n = pwrite(
            fd,
            data.data() + total_written,
            data.size() - total_written,
            static_cast<off_t>(offset + total_written)
        );

        if (n < 0) {
            if (errno == EINTR)
                continue;

            close(fd);
            ZHI_LOG_ERR("[IO-WRITE] pwrite failed");
            return false;
        }

        if (n == 0) {
            close(fd);
            return false;
        }

        total_written += static_cast<size_t>(n);
    }

    close(fd);
    return true;
}

bool VfsIoWorker::stat_file(
    const std::string& path,
    uint64_t& out_size,
    bool& out_is_dir
)
{
    int fd = safe_openat_root(
        path,
        O_RDONLY | O_NONBLOCK
    );

    if (fd < 0) {
        ZHI_LOG_ERR("[IO-STAT] openat2 failed");
        return false;
    }

    struct stat st {};

    if (fstat(fd, &st) != 0) {
        close(fd);
        return false;
    }

    close(fd);

    out_size = static_cast<uint64_t>(st.st_size);
    out_is_dir = S_ISDIR(st.st_mode);

    return true;
}

bool VfsIoWorker::stat_path(const std::string& path, struct stat& out_stat)
{
    int fd = safe_openat_root(path, O_PATH);
    if (fd < 0)
        return false;

    bool success = fstat(fd, &out_stat) == 0;
    close(fd);
    return success;
}

bool VfsIoWorker::list_directory(
    const std::string& path,
    std::string& out_list
)
{
    int fd = safe_openat_root(
        path,
        O_RDONLY | O_DIRECTORY
    );

    if (fd < 0) {
        ZHI_LOG_ERR("[IO-LIST] openat2 failed");
        return false;
    }

    DIR* dir = fdopendir(fd);

    if (!dir) {
        close(fd);
        return false;
    }

    out_list.clear();

    bool success = true;
    while (true) {
        errno = 0;
        struct dirent* entry = readdir(dir);

        if (!entry) {
            success = (errno == 0);
            break;
        }

        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0)
            continue;

        struct stat st {};
        if (fstatat(dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
            continue;

        size_t raw_name_len = std::strlen(entry->d_name);
        if (raw_name_len > UINT16_MAX)
            continue;

        uint16_t name_len = static_cast<uint16_t>(raw_name_len);
        uint8_t is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
        uint64_t size = static_cast<uint64_t>(st.st_size);
        uint64_t mtime = static_cast<uint64_t>(st.st_mtime);
        uint64_t ctime = static_cast<uint64_t>(st.st_ctime);
        uint64_t atime = static_cast<uint64_t>(st.st_atime);
        uint32_t mode = static_cast<uint32_t>(st.st_mode);

        auto append_field = [&out_list](const auto& value) {
            out_list.append(
                reinterpret_cast<const char*>(&value),
                sizeof(value)
            );
        };

        append_field(name_len);
        append_field(is_dir);
        append_field(size);
        append_field(mtime);
        append_field(ctime);
        append_field(atime);
        append_field(mode);
        out_list.append(entry->d_name, name_len);
    }

    closedir(dir);

    return success;
}

bool VfsIoWorker::mkdir_path(
    const std::string& path,
    uint32_t mode
)
{
    if (!safe_parent_path(path))
        return false;

    std::string basename;
    int parent_fd = open_parent_directory(path, basename);
    if (parent_fd < 0)
        return false;

    bool success = mkdirat(parent_fd, basename.c_str(), mode) == 0;
    close(parent_fd);
    return success;
}

bool VfsIoWorker::delete_path(const std::string& path)
{
    if (!safe_parent_path(path))
        return false;

    std::string basename;
    int parent_fd = open_parent_directory(path, basename);
    if (parent_fd < 0)
        return false;

    struct stat st {};
    bool success = false;
    if (fstatat(parent_fd, basename.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
        int flags = S_ISDIR(st.st_mode) ? AT_REMOVEDIR : 0;
        success = unlinkat(parent_fd, basename.c_str(), flags) == 0;
    }

    close(parent_fd);
    return success;
}

bool VfsIoWorker::rename_path(
    const std::string& old_path,
    const std::string& new_path
)
{
    if (!safe_parent_path(old_path) || !safe_parent_path(new_path))
        return false;

    std::string old_name;
    int old_parent = open_parent_directory(old_path, old_name);
    if (old_parent < 0)
        return false;

    std::string new_name;
    int new_parent = open_parent_directory(new_path, new_name);
    if (new_parent < 0) {
        close(old_parent);
        return false;
    }

    bool success = renameat(old_parent, old_name.c_str(), new_parent, new_name.c_str()) == 0;
    close(old_parent);
    close(new_parent);
    return success;
}

bool VfsIoWorker::truncate_file(
    const std::string& path,
    uint64_t size
)
{
    if (!safe_parent_path(path))
        return false;

    int fd = safe_openat_root(
        path,
        O_WRONLY | O_NONBLOCK
    );

    if (fd < 0)
        return false;

    struct stat st {};

    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return false;
    }

    bool success = ftruncate(fd, static_cast<off_t>(size)) == 0;

    close(fd);

    return success;
}

void VfsIoWorker::close_cached_fd(const std::string&)
{
    // Bản này không sử dụng FD cache.
}
