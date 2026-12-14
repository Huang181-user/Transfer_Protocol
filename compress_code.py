#!/usr/bin/env python3
"""Pack only Android app code and build/protocol configuration for review."""
from pathlib import Path
import json
import re
import time

MAX_LINES_PER_FILE = 3000
PREFIX = "android_"

# Android app/build files needed to review behavior and native transport wiring.
FIXED_FILES = [
    "settings.gradle.kts",
    "build.gradle.kts",
    "gradle.properties",
    "gradle/libs.versions.toml",
    "gradle/wrapper/gradle-wrapper.properties",
    "app/build.gradle.kts",
    "app/proguard-rules.pro",
    "app/src/main/AndroidManifest.xml",
    "app/src/main/res/xml/network_security_config.xml",
#     "app/src/main/res/raw/ts_cert.crt",
    "app/src/main/cpp/CMakeLists.txt",
    "app/src/main/assets/config.json",
]
SOURCE_GLOBS = [
    "app/src/main/java/**/*.kt",
    "app/src/main/java/**/*.java",
    "app/src/main/cpp/src/**/*.cpp",
    "app/src/main/cpp/src/**/*.c",
    "app/src/main/cpp/src/**/*.h",
    "app/src/main/cpp/src/**/*.hpp",
    "app/src/main/cpp/include/**/*.h",
    "app/src/main/cpp/include/**/*.hpp",
]
SECRET_KEY = re.compile(r"password|passwd|secret|token|private|credential|cookie|key", re.I)
OMIT_PARTS = {"build", ".gradle", ".git", ".idea", ".kotlin", "msquic", "libsodium"}
OMIT_SUFFIXES = (".before_fix", ".bak", ".orig", ".old")


def timestamp():
    return time.strftime("%d_%m_%Y.%H_%M_%S")


def log(message):
    print(f"[{time.strftime('%Y-%m-%d %H:%M:%S')}] {message}", flush=True)


def should_omit(path: Path) -> bool:
    parts = set(path.parts)
    name = path.name
    return (
        bool(parts & OMIT_PARTS)
        or any(part.startswith(".") for part in path.parts)
        or name == Path(__file__).name
        or name.endswith(OMIT_SUFFIXES)
    )


def collect_files(root: Path):
    selected = set()
    for relative in FIXED_FILES:
        path = root / relative
        if path.is_file() and not should_omit(Path(relative)):
            selected.add(Path(relative))
    for pattern in SOURCE_GLOBS:
        for path in root.glob(pattern):
            relative = path.relative_to(root)
            if path.is_file() and not should_omit(relative):
                selected.add(relative)
    return sorted(selected, key=lambda p: p.as_posix().lower())


def redact_config(text: str) -> str:
    try:
        data = json.loads(text)
    except json.JSONDecodeError:
        return "[config omitted: invalid JSON]\n"

    def scrub(value):
        if isinstance(value, dict):
            return {
                key: ("[REDACTED]" if SECRET_KEY.search(str(key)) else scrub(item))
                for key, item in value.items()
            }
        if isinstance(value, list):
            return [scrub(item) for item in value]
        return value

    return json.dumps(scrub(data), ensure_ascii=False, indent=2) + "\n"


def read_text(root: Path, relative: Path) -> str:
    path = root / relative
    text = path.read_text(encoding="utf-8", errors="replace")
    if relative.as_posix() == "app/src/main/assets/config.json":
        text = redact_config(text)
    return text


def main():
    root = Path.cwd().resolve()
    if not (root / "app/src/main").is_dir():
        raise SystemExit("Chạy script từ thư mục gốc Android Studio (có app/src/main).")

    files = collect_files(root)
    if not files:
        raise SystemExit("Không tìm thấy file Android phù hợp để gom.")

    run_ts = timestamp()
    output_index = 0
    buffer = []
    outputs = []

    def flush():
        nonlocal output_index, buffer
        if not buffer:
            return
        name = f"{PREFIX}{output_index}_{run_ts}.txt"
        (root / name).write_text("".join(buffer), encoding="utf-8")
        outputs.append((name, len(buffer)))
        log(f"Đã ghi {name}: {len(buffer)} dòng")
        output_index += 1
        buffer = []

    buffer.extend([
        "ANDROID SOURCE BUNDLE (chỉ mã app và cấu hình liên quan)\n",
        f"Root: {root}\n",
        "Third-party/vendor, build output, binary, log, backup và file cũ đã bỏ qua.\n",
        "config.json được giữ cấu trúc nhưng các trường bí mật đã che.\n\n",
        "--- INCLUDED FILES ---\n",
    ])
    buffer.extend(f"{path.as_posix()}\n" for path in files)
    buffer.append("\n")

    for relative in files:
        try:
            content = read_text(root, relative).splitlines(keepends=True)
        except (OSError, UnicodeError) as exc:
            log(f"Bỏ qua {relative}: {exc}")
            continue

        block = [f"--- START FILE PATH: {relative.as_posix()} ---\n", *content,
                 f"\n--- END OF FILE: {relative.as_posix()} ---\n\n"]
        if buffer and len(buffer) + len(block) > MAX_LINES_PER_FILE:
            flush()
        buffer.extend(block)
    flush()

    log(f"Hoàn tất: {len(files)} file nguồn/config đã gom thành {len(outputs)} file Android.")


if __name__ == "__main__":
    main()
