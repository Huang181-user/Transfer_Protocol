import os
import subprocess
import time

# --- CẤU HÌNH THAM SỐ TỐI ƯU ---
MAX_LINES_PER_FILE = 3000  # Nới trần để giảm số lượng file
IGNORE_DIRS = {'build', 'quic-go-custom', '.git', '__pycache__'}
VALID_EXTENSIONS = {'.go', '.cpp', '.h', '.c', '.json', '.mod', '.sum', '.txt', '.example'}

# 🌟 RADAR TỰ ĐỘNG NHẬN DIỆN MÔI TRƯỜNG
CURRENT_DIR_NAME = os.path.basename(os.path.abspath(os.getcwd())).lower()
PREFIX = "Cl_Linux_" if "client" in CURRENT_DIR_NAME else "server_"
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
    log_debug("Đang kích nổ lệnh 'tree' để thu thập cấu trúc hạ tầng...")
    try:
        output = subprocess.check_output(['tree', '-I', 'build|quic-go-custom'], text=True)
        line_count = len(output.splitlines())
        log_success(f"Thu thập sơ đồ cây thư mục thành công! ({line_count} dòng tree)")
        return output
    except Exception as e:
        log_info(f"Không thể chạy lệnh tree (Có thể chưa cài): {e}")
        return "Tree command not available.\n"


def build_output_filename(file_index, run_ts):
    return f"{PREFIX}{file_index}_{run_ts}.txt"


def is_previous_output_txt(file_path):
    # Tránh gom nhầm các file .txt output cũ sinh ra bởi script (cả dạng cũ và dạng có timestamp)
    norm_path = file_path.replace("\\", "/")
    if "/" in norm_path:
        return False
    base = os.path.basename(norm_path)
    return base.startswith(("Cl_Linux_", "server_", "client_")) and base.endswith(".txt")


def main():
    run_ts = get_filename_ts()
    first_file = build_output_filename(0, run_ts)

    log_info(f"Khởi động hệ thống gom mã nguồn tự động v2.1 (Chế độ: {PREFIX.upper().strip('_')})")
    log_debug(f"Thư mục làm việc hiện tại: {os.path.abspath(os.getcwd())}")
    log_debug(f"Prefix nhận diện: '{PREFIX}' | Timestamp phiên chạy: '{run_ts}'")
    log_debug(f"Tên file script hiện tại: '{SCRIPT_FILENAME}'")
    log_debug(f"Danh sách thư mục bỏ qua: {sorted(IGNORE_DIRS)}")
    log_debug(f"Danh sách phần mở rộng hợp lệ: {sorted(VALID_EXTENSIONS)}")

    files_to_pack = []

    if os.path.exists("CMakeLists.txt"):
        log_debug("Phát hiện cấu hình tủy sống CMakeLists.txt, đưa vào danh sách ưu tiên.")
        files_to_pack.append("CMakeLists.txt")
    else:
        log_debug("Không tìm thấy CMakeLists.txt ở thư mục gốc.")

    log_debug("Bắt đầu POSIX API quét sâu toàn bộ thư mục gốc...")
    scanned_dirs = 0
    skipped_files = 0

    for root, dirs, files in os.walk('.'):
        before_dirs = set(dirs)
        dirs[:] = [d for d in dirs if d not in IGNORE_DIRS]
        ignored_here = sorted(before_dirs - set(dirs))
        if ignored_here:
            log_debug(f"[{root}] Bỏ qua thư mục con: {ignored_here}")

        scanned_dirs += 1
        log_debug(f"Đang quét thư mục #{scanned_dirs}: {root} ({len(files)} tệp tin)")

        for file in files:
            file_path = os.path.relpath(os.path.join(root, file), '.')

            if file in {"compress_code.py", "compress_code_2.py", SCRIPT_FILENAME} or file.startswith('.'):
                skipped_files += 1
                log_debug(f"Bỏ qua file hệ thống/ẩn/script: {file_path}")
                continue

            if is_previous_output_txt(file_path):
                skipped_files += 1
                log_debug(f"Bỏ qua file container output cũ để tránh trùng/đệ quy: {file_path}")
                continue

            ext = os.path.splitext(file)[1]
            if ext in VALID_EXTENSIONS or file == "CMakeLists.txt":
                if file_path not in files_to_pack:
                    files_to_pack.append(file_path)
                    log_debug(f"Đã thêm vào danh sách đóng gói: {file_path} (ext='{ext}')")
                else:
                    log_debug(f"File đã có trong danh sách ưu tiên, bỏ qua trùng: {file_path}")
            else:
                skipped_files += 1
                log_debug(f"Bỏ qua file không thuộc VALID_EXTENSIONS: {file_path} (ext='{ext or 'NONE'}')")

    log_info(
        f"Tổng hợp chiến trường: Quét qua [{scanned_dirs}] thư mục, bỏ qua [{skipped_files}] file, "
        f"phát hiện [{len(files_to_pack)}] file mã nguồn hợp lệ cần đóng gói."
    )

    file_index = 0
    current_lines = []
    created_files = []

    tree_structure = run_tree_command()
    current_lines.append("==================================================\n")
    current_lines.append(f"📂 PROJECT TREE STRUCTURE OUTPUT ({PREFIX.upper().strip('_')})\n")
    current_lines.append("==================================================\n")
    current_lines.append(tree_structure)
    current_lines.append("\n\n")
    log_debug(f"Đã nạp block TREE vào bộ nhớ đệm hiện tại ({len(current_lines)} dòng).")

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
            f"Ước tính sau khi gộp: {estimated_lines}/{MAX_LINES_PER_FILE} dòng."
        )

        if estimated_lines > MAX_LINES_PER_FILE and len(current_lines) > 5:
            output_name = build_output_filename(file_index, run_ts)
            if os.path.exists(output_name):
                log_debug(f"Cảnh báo: '{output_name}' đã tồn tại, ghi đè trong cùng phiên chạy.")
            log_info(
                f"Đạt giới hạn trần dòng ({estimated_lines} > {MAX_LINES_PER_FILE}). "
                f"Đang xuất xưởng khối container: {output_name}"
            )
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
        log_info(f"Đang đóng gói khối container cuối cùng: {output_name}")
        with open(output_name, 'w', encoding='utf-8') as out_f:
            out_f.writelines(current_lines)
        created_files.append((output_name, len(current_lines)))
        log_success(f"Hệ thống Live đóng cấu trúc hoàn tất: {output_name} ({len(current_lines)} dòng)")
    else:
        log_debug("Buffer cuối rỗng, không cần ghi thêm file container cuối.")

    last_file = build_output_filename(file_index, run_ts)
    fmt_ts = get_realtime_ts()
    print(f"\n==========================================================================", flush=True)
    print(f"🏆 PIPELINE HOÀN THÀNH MỸ MÃN LÚC [{fmt_ts}]", flush=True)
    print(f"👉 Toàn bộ mã nguồn đã được nén gọn gàng từ {first_file} đến {last_file}", flush=True)
    print(f"📦 Tổng số file đã tạo: {len(created_files)} file", flush=True)
    for fname, flines in created_files:
        print(f"   - {fname}: {flines} dòng", flush=True)
    print(f"==========================================================================", flush=True)


if __name__ == "__main__":
    main()
