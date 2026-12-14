#include "system/ufw_manager.h"
#include "common/logger.h"
#include <cstdlib>
#include <sstream>
#include <cstdio>
#include <array>
#include <memory>

UFWManager::UFWManager() : is_running(false) {}

UFWManager::~UFWManager() {
    stop_worker();
}

static void run_cmd_verbose(const std::string& cmd) {
    std::string full_cmd = cmd + " 2>/dev/null";
    std::array<char, 256> buffer;
    std::string output = "";
    
    FILE* pipe = popen(full_cmd.c_str(), "r");
    if (!pipe) {
        ZHI_LOG_ERR("[NFT-EXEC-FAIL] Failed to open system pipe for command: " + cmd);
        return;
    }
    while (fgets(buffer.data(), buffer.size(), pipe) != nullptr) {
        output += buffer.data();
    }
    int status = pclose(pipe);
    int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) {
        output.pop_back();
    }

    if (exit_code == 0) {
        ZHI_LOG_INFO("[NFT-SUCCESS] Executed: '" + cmd + "' | Output: " + (output.empty() ? "OK" : output));
    } else {
        ZHI_LOG_ERR("[NFT-ERROR] Exit Code [" + std::to_string(exit_code) + "] for: '" + cmd + "' | Error Output: " + output);
    }
}

void UFWManager::start_worker() {
    if (is_running) return;
    
    ZHI_LOG_INFO("=== INITIALIZING UFW MANAGER ===");
    // 🔥 ĐÃ BỎ TOÀN BỘ CÁC LỆNH KHỞI TẠO, FLUSH VÀ ADD RULE LÚC BOOT!
    // Trách nhiệm này đã được devops nhường lại hoàn toàn cho cấu hình file /etc/nftables/main.nft
    
    is_running = true;
    worker_thread = std::thread(&UFWManager::worker_loop, this);
    ZHI_LOG_INFO("UFW Task Worker Thread initialized successfully. Awaiting dynamic Port Knocking tasks.");
}

void UFWManager::stop_worker() {
    if (!is_running) return;
    is_running = false;
    cv.notify_one();
    if (worker_thread.joinable()) {
        worker_thread.join();
    }
    ZHI_LOG_INFO("UFW Task Worker Thread stopped cleanly.");
}

void UFWManager::push_task(const std::string& ip, int port, const std::string& proto, bool allow) {
    UFWTask task{ip, port, proto, allow};
    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        task_queue.push(task);
    }
    cv.notify_one();
}

void UFWManager::worker_loop() {
    while (is_running) {
        UFWTask task;
        {
            std::unique_lock<std::mutex> lock(queue_mutex);
            cv.wait(lock, [this] { return !task_queue.empty() || !is_running; });
            if (!is_running && task_queue.empty()) break;
            task = task_queue.front();
            task_queue.pop();
        }
        execute_system_command(task);
    }
}

void UFWManager::execute_system_command(const UFWTask& task) {
    static std::mutex nft_execution_mutex;
    std::lock_guard<std::mutex> lock(nft_execution_mutex); 

    std::ostringstream oss;
    std::string set_name;
    
    if (task.protocol == "icmp") {
        set_name = "zhiauth_icmp_ips";
    } else if (task.port == 4433) {
        set_name = "zhiauth_quic_ips";
    } else {
        set_name = "zhiauth_kcp_ips";
    }

    // Chỉ thực hiện Thêm (Thành viên hợp lệ) hoặc Xóa (Bị Logout/Timeout) phần tử khỏi Set
    if (task.is_allow_action) {
        oss << "sudo /usr/sbin/nft \"add element inet filter " << set_name << " { " << task.ip_address << " }\"";
    } else {
        oss << "sudo /usr/sbin/nft \"delete element inet filter " << set_name << " { " << task.ip_address << " }\"";
    }
    run_cmd_verbose(oss.str());
}
