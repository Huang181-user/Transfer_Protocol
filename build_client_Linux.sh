#!/bin/bash
cd "$(dirname "$0")"
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
RED='\033[0;31m'
NC='\033[0m'

log() { echo -e "[$GREEN$(date +'%Y-%m-%d %H:%M:%S.%3N')$NC] $1"; }

log "${YELLOW}=======================================================${NC}"
log "${YELLOW}🚀 BẮT ĐẦU BIÊN DỊCH PURE C++ CLIENT VÀ ĐÓNG GÓI PORTABLE${NC}"
log "${YELLOW}=======================================================${NC}"

mkdir -p build && cd build

log "${YELLOW}[CMAKE] Đang tạo cấu hình Makefile...${NC}"
cmake ..
if [ $? -ne 0 ]; then log "${RED}❌ Lỗi cấu hình CMake!${NC}"; exit 1; fi

log "${YELLOW}[MAKE] Đang biên dịch với $(nproc) luồng...${NC}"
make -j$(nproc)
if [ $? -ne 0 ]; then log "${RED}❌ Biên dịch thất bại!${NC}"; exit 1; fi

log "${YELLOW}[PACKAGING] Đang gom các thư viện dùng chung (.so) và config vào gói portable...${NC}"
mkdir -p libs
libs_to_copy=$(ldd zhiauth_client_app | egrep "msquic|sodium|fuse3" | awk '{print $3}')
for lib in $libs_to_copy; do
    if [ -f "$lib" ]; then
        cp -L "$lib" libs/
        log "${GREEN} Đã đóng gói: $lib ${NC}"
    fi
done

if [ -f "../config/config.json" ]; then
    cp "../config/config.json" ./config.json
    log "${GREEN} Đã sao chép config.json vào gói portable.${NC}"
fi

cd ..
log "${GREEN}=======================================================${NC}"
log "${GREEN}✅ CLIENT LINUX PORTABLE ĐÃ SẴN SÀNG TẠI THƯ MỤC: build/${NC}"
log "${GREEN}=======================================================${NC}"