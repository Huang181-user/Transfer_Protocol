import os
import subprocess
import time

# --- CẤU HÌNH THAM SỐ TỐI ƯU ---
MAX_LINES_PER_FILE = 3000  # Giới hạn dòng mỗi file nén
IGNORE_DIRS = {
    'build', '.git', '__pycache__', 'DerivedData',
    '.swiftpm', 'SourcePackages', 'checkouts', 'repositories',
    'Pods', 'xcshareddata', 'xcuserdata'
}
VALID_EXTENSIONS = {
    '.swift', '.yml', '.plist', '.h', '.cpp', '.c',
    '.json', '.mod', '.sum', '.txt', '.example', '.md'
}

PREFIX = "ios_client_"
SCRIPT_FILENAME = os.path.basename(__file__)


def get_realtime_ts():
    return time.strftime("%Y-%m-%d %H:%M:%S")


def get_filename_ts():
    # Định dạng: ngày_tháng_năm.giờ_phút_giây
    return time.strftime("%d_%m_%Y.%H_%M_%S")


def log_info(msg):
    print(f"[{get_realtime_ts()}] [INFO] ℹ️ {msg}", flush=True)


def log_success(msg):
    print(f"[{get_realtime_ts()}] [SUCCESS] 🎉 {msg}", flush=True)


def log_debug(msg):
    print(f"[{get_realtime_ts()}] [DEBUG] 🔍 {msg}", flush=True)


def run_tree_command():
    log_debug("Đang quét sơ đồ cây thư mục dự án iOS...")
    try:
        output = subprocess.check_output(
            ['tree', '-I', 'DerivedData|.git|.swiftpm|SourcePackages|build|Pods'],
            text=True
        )
        line_count = len(output.splitlines())
        log_success(f"Thu thập sơ đồ cây thư mục thành công! ({line_count} dòng tree)")
        return output
    except Exception as e:
        log_info(f"Không thể chạy lệnh tree (Dùng danh sách fallback): {e}")
        return "Tree command not available.\n"


def build_output_filename(file_index, run_ts):
    return f"{PREFIX}{file_index}_{run_ts}.txt"


def is_previous_output_file(file_path, filename):
    # Chặn cả file output cũ dạng ios_client_0.txt lẫn dạng có timestamp ios_client_0_dd_mm_yyyy.HH_MM_SS.txt
    if filename.startswith(PREFIX) and filename.endswith(".txt"):
        return True
    norm_path = file_path.replace("\\", "/")
    if "/" not in norm_path and filename.startswith(("ios_client_", "client_", "server_", "Cl_Linux_", "Cl_wins_", "android_")) and filename.endswith(".txt"):
        return True
    return False


def main():
    run_ts = get_filename_ts()
    first_file = build_output_filename(0, run_ts)

    log_info(f"Khởi động hệ thống gom mã nguồn iOS Client v2.1 (Prefix: {PREFIX})")
    log_debug(f"Thư mục làm việc hiện tại: {os.path.abspath(os.getcwd())}")
    log_debug(f"Timestamp phiên chạy: {run_ts} | Giới hạn dòng/file: {MAX_LINES_PER_FILE}")
    log_debug(f"Tên file script hiện tại: {SCRIPT_FILENAME}")
    log_debug(f"Danh sách thư mục bỏ qua: {sorted(IGNORE_DIRS)}")
    log_debug(f"Danh sách phần mở rộng hợp lệ: {sorted(VALID_EXTENSIONS)}")

    old_outputs = [
        f for f in os.listdir('.')
        if os.path.isfile(f) and is_previous_output_file(f, f)
    ]
    if old_outputs:
        log_debug(f"Phát hiện {len(old_outputs)} file output cũ ở thư mục gốc (giữ nguyên và bỏ qua): {sorted(old_outputs)}")

    files_to_pack = []

    # Ưu tiên các file cấu hình quan trọng ở gốc
    priority_files = ["project.yml", "CMakeLists.txt"]
    for pf in priority_files:
        if os.path.exists(pf):
            log_debug(f"Phát hiện file cấu hình ưu tiên: {pf}")
            files_to_pack.append(pf)
        else:
            log_debug(f"Không tìm thấy file cấu hình ưu tiên '{pf}' ở gốc.")

    log_debug("Bắt đầu quét toàn bộ thư mục dự án iOS...")
    scanned_dirs = 0
    skipped_files = 0

    for root, dirs, files in os.walk('.'):
        before_dirs = set(dirs)
        # Bỏ qua các thư mục rác build Xcode/SPM
        dirs[:] = [
            d for d in dirs
            if d not in IGNORE_DIRS and not d.endswith('.xcodeproj') and not d.endswith('.xcworkspace')
        ]
        ignored_here = sorted(before_dirs - set(dirs))
        if ignored_here:
            log_debug(f"[{root}] Bỏ qua thư mục Xcode/SPM/cache: {ignored_here}")

        scanned_dirs += 1
        log_debug(f"Đang quét thư mục #{scanned_dirs}: {root} ({len(files)} tệp tin)")

        for file in sorted(files):
            file_path = os.path.relpath(os.path.join(root, file), '.')

            # Chặn file script hiện tại và các file ẩn/temp/output cũ
            if file in {"compress_code.py", SCRIPT_FILENAME} or file.startswith('.') or is_previous_output_file(file_path, file):
                skipped_files += 1
                log_debug(f"Bỏ qua file script/ẩn/output cũ: {file_path}")
                continue

            ext = os.path.splitext(file)[1]
            if ext in VALID_EXTENSIONS or file in priority_files:
                if file_path not in files_to_pack:
                    files_to_pack.append(file_path)
                    log_debug(f"Đã thêm file iOS hợp lệ: {file_path} (ext='{ext}')")
                else:
                    log_debug(f"File đã có trong danh sách ưu tiên, bỏ qua trùng: {file_path}")
            else:
                skipped_files += 1
                log_debug(f"Bỏ qua file không nằm trong VALID_EXTENSIONS: {file_path} (ext='{ext or 'NONE'}')")

    log_info(
        f"Tổng hợp chiến trường: Quét qua [{scanned_dirs}] thư mục, bỏ qua [{skipped_files}] file, "
        f"phát hiện [{len(files_to_pack)}] file mã nguồn iOS hợp lệ cần đóng gói."
    )

    file_index = 0
    current_lines = []
    created_files = []

    tree_structure = run_tree_command()
    current_lines.append("==================================================\n")
    current_lines.append(f"📂 PROJECT TREE STRUCTURE OUTPUT (ZHIAUTH iOS CLIENT)\n")
    current_lines.append("==================================================\n")
    current_lines.append(tree_structure)
    current_lines.append("\n\n")
    log_debug(f"Đã nạp block sơ đồ cây vào buffer ({len(current_lines)} dòng).")

    total_files = len(files_to_pack)
    for idx, file_path in enumerate(files_to_pack, start=1):
        log_debug(f"[{idx}/{total_files}] Đang bóc tách dữ liệu tệp tin: {file_path}")
        try:
            with open(file_path, 'r', encoding='utf-8', errors='ignore') as f:
                content = f.readlines()
        except Exception as e:
            log_info(f"Bỏ qua file {file_path} do lỗi đọc: {e}")
            continue

        file_header = f"--- START FILE PATH: {file_path} ---\n"
        file_footer = f"\n--- END OF FILE: {file_path} ---\n\n"

        estimated_lines = len(current_lines) + len(content) + 2
        log_debug(
            f"File '{file_path}' có {len(content)} dòng | Buffer hiện tại: {len(current_lines)} dòng | "
            f"Ước tính sau gộp: {estimated_lines}/{MAX_LINES_PER_FILE} dòng."
        )

        if estimated_lines > MAX_LINES_PER_FILE and len(current_lines) > 5:
            output_name = build_output_filename(file_index, run_ts)
            log_info(f"Đạt giới hạn trần dòng ({estimated_lines} > {MAX_LINES_PER_FILE}). Đang xuất xưởng container: {output_name}")
            with open(output_name, 'w', encoding='utf-8') as out_f:
                out_f.writelines(current_lines)
            created_files.append((output_name, len(current_lines)))
            log_success(f"Ghi thành công tệp tin: {output_name} ({len(current_lines)} dòng)")

            file_index += 1
            current_lines = []
            log_debug(f"Đã reset buffer và tăng file_index lên {file_index}.")

        current_lines.append(file_header)
        current_lines.extend(content)
        current_lines.append(file_footer)
        log_debug(f"Đã gộp xong '{file_path}' vào buffer (tổng buffer hiện tại: {len(current_lines)} dòng).")

    if current_lines:
        output_name = build_output_filename(file_index, run_ts)
        log_info(f"Đang đóng gói container cuối cùng: {output_name}")
        with open(output_name, 'w', encoding='utf-8') as out_f:
            out_f.writelines(current_lines)
        created_files.append((output_name, len(current_lines)))
        log_success(f"Đóng gói hoàn tất: {output_name} ({len(current_lines)} dòng)")
    else:
        log_debug("Buffer cuối rỗng, không cần ghi thêm container.")

    last_file = build_output_filename(file_index, run_ts)
    fmt_ts = get_realtime_ts()
    print(f"\n==========================================================================", flush=True)
    print(f"🏆 PIPELINE HOÀN THÀNH MỸ MÃN LÚC [{fmt_ts}]", flush=True)
    print(f"👉 Mã nguồn iOS đã gom sạch sẽ từ {first_file} đến {last_file}", flush=True)
    print(f"📦 Tổng số file đã tạo: {len(created_files)} file", flush=True)
    for fname, flines in created_files:
        print(f"   - {fname}: {flines} dòng", flush=True)
    print(f"==========================================================================", flush=True)


if __name__ == "__main__":
    main()
