# Nâng từ 256KB lên 320KB
sed -i 's/val chunkSize = 256 \* 1024L/val chunkSize = 320 \* 1024L \/\/ 320KB Max Limit/g' app/src/main/java/com/example/transfer_server/ZhiAuthNative.kt
