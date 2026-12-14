package com.example.transfer_server
import java.io.InputStream
import com.example.app.network.RealtimeLogger

object HuangTransport {
    private const val TAG = "HUANG_TRANSPORT"
    fun getStat(isQuic: Boolean, path: String) = ZhiAuthNative.vfsStat(isQuic, path)
    fun listFiles(isQuic: Boolean, path: String) = ZhiAuthNative.vfsList(isQuic, path)
    fun createEmptyFile(isQuic: Boolean, path: String) = ZhiAuthNative.vfsCreate(isQuic, path)
    fun makeDirectory(isQuic: Boolean, path: String) = ZhiAuthNative.vfsMkdir(isQuic, path)
    fun deleteFile(isQuic: Boolean, path: String) = ZhiAuthNative.vfsDelete(isQuic, path)
    fun renameOrMoveFile(isQuic: Boolean, oldPath: String, newPath: String) = ZhiAuthNative.vfsRename(isQuic, oldPath, newPath)
    fun download(isQuic: Boolean, remotePath: String, localPath: String) = ZhiAuthNative.vfsDownload(isQuic, remotePath, localPath)

    // TRONG HuangTransport.kt
    fun uploadStream(isQuic: Boolean, path: String, inputStream: InputStream): Boolean {
        // 1. Tạo file rỗng trên Server trước (OP_TRUNCATE hoặc OP_WRITE rỗng)
        val createSuccess = ZhiAuthNative.vfsCreate(isQuic, path)
        if (!createSuccess) {
            RealtimeLogger.e(TAG, "❌ [UPLOAD] Thất bại khi khởi tạo file trên Server: $path")
            return false
        }

        if (!ZhiAuthNative.vfsTruncate(isQuic, path, 0L)) {
            RealtimeLogger.e(TAG, "❌ [UPLOAD] Không truncate được file đích: $path")
            return false
        }

        // Giữ mỗi message KCP dưới giới hạn phân mảnh của server.
        val chunkSize = 128 * 1024
        val buffer = ByteArray(chunkSize)
        var offset: Long = 0
        var bytesRead: Int

        RealtimeLogger.i(TAG, "🚀 [UPLOAD] Bắt đầu bơm data lên Server...")

        // 3. Vòng lặp bơm data TUẦN TỰ
        try {
            while (inputStream.read(buffer).also { bytesRead = it } != -1) {
                if (bytesRead > 0) {
                    val chunk = buffer.copyOfRange(0, bytesRead)

                    // GỌI HÀM GHI VÀ BẮT BUỘC ĐỢI ACK TỪ SERVER
                    var retryCount = 0
                    var chunkSuccess = false

                    while (retryCount < 3 && !chunkSuccess) {
                        chunkSuccess = ZhiAuthNative.vfsWrite(isQuic, path, offset, chunk)
                        if (chunkSuccess) {
                            offset += bytesRead.toLong()
                        } else {
                            retryCount++
                            RealtimeLogger.w(TAG, "⚠️ [UPLOAD] Lỗi ghi chunk tại offset $offset, thử lại $retryCount/3...")
                            Thread.sleep(500) // Đợi nửa giây cho Server xả mệt rồi bơm tiếp
                        }
                    }

                    if (!chunkSuccess) {
                        RealtimeLogger.e(TAG, "💀 [UPLOAD] Đứt gánh giữa đường tại offset $offset. Hủy upload!")
                        return false
                    }
                }
            }
            RealtimeLogger.i(TAG, "✅ [UPLOAD] Hoàn tất 100%! Tổng dung lượng: $offset bytes.")
            return true
        } catch (e: Exception) {
            RealtimeLogger.e(TAG, "❌ [UPLOAD] Lỗi I/O khi đọc file: ${e.message}")
            return false
        }
    }
}
