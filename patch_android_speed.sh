# 1. Chống phân mảnh RAM cho C++ JNI (Reserve Memory)
sed -i 's/std::vector<uint8_t> pkt; uint32_t magic/std::vector<uint8_t> pkt; pkt.reserve(27 + path_len + data_len); uint32_t magic/g' app/src/main/cpp/zhiauth_jni.cpp

# 2. Hạ xung nhịp Update KCP xuống 1ms (Tăng phản xạ)
sed -i 's/sleep_for(std::chrono::milliseconds(5))/sleep_for(std::chrono::milliseconds(1))/g' app/src/main/cpp/zhiauth_jni.cpp

# 3. Nâng Chunk Size Download từ 256KB lên 2MB (Vừa khít với 16384 Window Size của Server)
sed -i 's/val chunkSize = 256 \* 1024L/val chunkSize = 2048 \* 1024L \/\/ 2MB Chunk/g' app/src/main/java/com/example/transfer_server/ZhiAuthNative.kt
