package com.example.transfer_server

import com.example.app.network.RealtimeLogger
import java.io.File
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

object ZhiAuthNative {
    var remoteRoot: String = ""
    private const val TAG = "ZHIAUTH_JNI"

    init {
        try {
            System.loadLibrary("zhiauth_jni")
            RealtimeLogger.i(TAG, "✅ Đã nạp NDK libzhiauth_jni.so!")
        } catch (e: Throwable) {
            RealtimeLogger.e(TAG, "❌ Lỗi nạp C++: ${e.message}")
        }
    }

    external fun discoverMtu(ip: String): Int
    external fun getDeviceIps(): String
    
    external fun initMsQuic(ip: String, authPort: Int, dataPort: Int): Boolean
    external fun authMsQuic(payload: String, timeoutSeconds: Int): String
    external fun shutdownQuic()
    external fun sendSessionControl(opcode: Int, token: String): Boolean

    external fun initKcp(serverIp: String, port: Int, masterKey: String, mtu: Int, nodelay: Int, interval: Int, resend: Int, nc: Int, sndWnd: Int, rcvWnd: Int, appCryptoEnabled: Boolean): Boolean
    external fun sendRawKcp(opcode: Byte, path: String, offset: Long, reqLen: Int, data: ByteArray?, isAsync: Boolean): ByteArray?
    external fun sendRawQuic(opcode: Byte, path: String, offset: Long, reqLen: Int, data: ByteArray?, isAsync: Boolean): ByteArray?
    external fun shutdownKcp()
    external fun consumeSessionControl(): Int
    external fun getKcpPingMisses(): Int
    external fun getKcpPendingSendCount(): Int
    external fun reconnectSocket()

    @Volatile private var kcpPrimary = true

    fun resetKcpPrimary() { kcpPrimary = true }

    private fun sendVfs(
        isQuic: Boolean, opcode: Int, path: String, offset: Long, reqLen: Int,
        data: ByteArray?, isAsync: Boolean
    ): ByteArray? {
        val fullPath = resolvePath(path)
        if (isQuic || !kcpPrimary) {
            return sendRawQuic(opcode.toByte(), fullPath, offset, reqLen, data, isAsync)
        }
        val primary = sendRawKcp(opcode.toByte(), fullPath, offset, reqLen, data, isAsync)
        if (primary != null || isAsync) return primary

        kcpPrimary = false
        RealtimeLogger.w(TAG, "[VFS-ROUTE][KCP-DOWN] KCP không trả lời; giữ mount KCP nhưng chuyển các RPC sang MsQuic đến khi re-auth.")
        return sendRawQuic(opcode.toByte(), fullPath, offset, reqLen, data, false)
    }

    private fun resolvePath(p: String): String {
        val root = remoteRoot.trimEnd('/').ifBlank { "/" }
        val input = p.trim()
        val relative = when {
            input.isEmpty() || input == "/" || input == root -> ""
            root != "/" && input.startsWith("$root/") ->
                input.removePrefix(root).trimStart('/')
            else -> input.trimStart('/')
        }
        val parts = relative.split('/').filter { it.isNotEmpty() }

        // Path không hợp lệ vẫn nằm trong share; server sẽ từ chối nếu file này không tồn tại.
        if (parts.any { it == "." || it == ".." }) {
            return if (root == "/") "/.__zhiauth_invalid_path__"
                   else "$root/.__zhiauth_invalid_path__"
        }
        return when {
            parts.isEmpty() -> root
            root == "/" -> "/${parts.joinToString("/")}"
            else -> "$root/${parts.joinToString("/")}"
        }
    }

    fun vfsStat(isQuic: Boolean, path: String): String {
        // 🔥 Nếu NULL tức là Timeout hoặc bị Server từ chối (OP_ERROR)
        val res = sendVfs(isQuic, 0x01, path, 0, 0, null, false)
        if (res == null) return "{\"error\": \"Không tìm thấy file hoặc Timeout\"}"
        if (res.size < 37) return "{\"error\": \"Packet too short\"}"
        val buffer = ByteBuffer.wrap(res).order(ByteOrder.LITTLE_ENDIAN)
        val size = buffer.long
        val isDir = buffer.get().toInt() == 1
        val mtime = buffer.long * 1000L
        val ctime = buffer.long * 1000L
        val atime = buffer.long * 1000L
        val mode = buffer.int
        var name = path.substringAfterLast("/")
        if (name.isEmpty() || path == "/") name = if (path == "/") remoteRoot.substringAfterLast("/") else "/"
        if (name.isEmpty()) name = "/"
        return "{\"name\":\"$name\", \"size\":$size, \"is_dir\":$isDir, \"last_modified\":$mtime, \"ctime\":$ctime, \"atime\":$atime, \"mode\":$mode}"
    }

    fun vfsList(isQuic: Boolean, path: String): String {
        val res = sendVfs(isQuic, 0x02, path, 0, 0, null, false)
        if (res == null) return "[]"
        val arr = mutableListOf<String>()
        val vSlash = if (path.endsWith("/")) path else "$path/"
        val buffer = ByteBuffer.wrap(res).order(ByteOrder.LITTLE_ENDIAN)
        while (buffer.remaining() >= 39) {
            val nameLen = buffer.short.toInt() and 0xFFFF
            val isDirByte = buffer.get().toInt()
            val size = buffer.long
            val mtime = buffer.long * 1000L
            val ctime = buffer.long * 1000L
            val atime = buffer.long * 1000L
            val mode = buffer.int
            if (buffer.remaining() < nameLen) break
            val nameBytes = ByteArray(nameLen)
            buffer.get(nameBytes)
            val fileName = String(nameBytes, Charsets.UTF_8).replace("\"", "\\\"")
            val isDirStr = if (isDirByte == 1) "true" else "false"
            arr.add("{\"name\":\"$fileName\",\"is_dir\":$isDirStr,\"size\":$size,\"last_modified\":$mtime,\"ctime\":$ctime,\"atime\":$atime,\"mode\":$mode,\"path\":\"$vSlash$fileName\"}")
        }
        return "[${arr.joinToString(",")}]"
    }

    // Các lệnh Create/Write/Delete/Mkdir trả về thành công có thể sẽ là mảng rỗng (0 bytes).
    // => Chỉ cần check != null là ĐÃ THÀNH CÔNG!
    fun vfsMkdir(isQuic: Boolean, path: String) =
        sendVfs(isQuic, 0x05, path, 0, 0, null, false) != null

    fun vfsDelete(isQuic: Boolean, path: String) =
        sendVfs(isQuic, 0x06, path, 0, 0, null, false) != null

    fun vfsCreate(isQuic: Boolean, path: String) =
        sendVfs(isQuic, 0x04, path, 0, 0, ByteArray(0), false) != null

    fun vfsTruncate(isQuic: Boolean, path: String, size: Long): Boolean {
        val result = sendVfs(isQuic, 0x08, path, size, 0, null, false)
        return result != null
    }

    fun vfsRename(isQuic: Boolean, oldP: String, newP: String) =
        sendVfs(isQuic, 0x07, oldP, 0, 0, resolvePath(newP).toByteArray(), false) != null

    // 🔥 3. RIÊNG ÔNG NỘI WRITE THÌ CẤP QUYỀN ĐỔI CHẾ ĐỘ
    // (Mặc định là false để an toàn tuyệt đối cho file Word, nhưng thích thì bơm true vào để tải max speed)
// TRONG ZhiAuthNative.kt
    fun vfsWrite(isQuic: Boolean, path: String, offset: Long, data: ByteArray): Boolean {
        // LUÔN LUÔN ÉP ĐỢI KẾT QUẢ ĐỒNG BỘ (isAsync = false) ĐỂ CHỐNG NGỘP
        val res = sendVfs(isQuic, 0x04, path, offset, 0, data, false)
        // Trả về mảng rỗng (size = 0) hoặc size > 0 đều được coi là Thành công.
        // Chỉ khi null mới là thất bại.
        return res != null
    }

    fun vfsDownload(isQuic: Boolean, remoteP: String, localP: String): Boolean {
        val statRes = sendVfs(isQuic, 0x01, remoteP, 0, 0, null, false)
        if (statRes == null || statRes.size < 8) return false
        val size = ByteBuffer.wrap(statRes).order(ByteOrder.LITTLE_ENDIAN).long
        if (size == 0L) { File(localP).writeBytes(ByteArray(0)); return true }
        val raf = try { RandomAccessFile(localP, "rw").apply { setLength(size) } } catch (e: Exception) { return false }

        // 🔥 CẤU HÌNH VẮT KIỆT eMMC 5.1: 1 CỤC 1 MEGABYTE!
        val chunkSize = 1024 * 1024L // Nâng lên hẳn 1MB mỗi block!
        val isSuccess = AtomicBoolean(true)
        val downloadedBytes = AtomicLong(0L)

        // 🔥 HẠ XUỐNG 2 LUỒNG: Để ổ cứng khỏi bị "ngáo" khi phải nhảy (seek) quá nhiều
        val executor = Executors.newFixedThreadPool(2)

        var offset = 0L
        while (offset < size) {
            val currentOffset = offset
            val reqLen = if (size - currentOffset < chunkSize) (size - currentOffset).toInt() else chunkSize.toInt()
            executor.submit {
                if (!isSuccess.get()) return@submit
                var retry = 0; var chunkSuccess = false
                while (retry < 3 && !chunkSuccess) {
                    val data = sendVfs(isQuic, 0x03, remoteP, currentOffset, reqLen, null, false)

                    if (data != null && data.isNotEmpty()) {
                        synchronized(raf) { raf.seek(currentOffset); raf.write(data) }
                        chunkSuccess = true
                        val totalNow = downloadedBytes.addAndGet(data.size.toLong())
                        if ((totalNow * 100 / size).toInt() / 10 > ((totalNow - data.size) * 100 / size).toInt() / 10 || totalNow >= size) {
                            RealtimeLogger.i("DOWNLOAD", "⬇️ Tải: ${(totalNow * 100 / size)}% ($totalNow/$size)")
                        }
                    } else {
                        retry++
                        RealtimeLogger.e("DOWNLOAD", "⚠️ Lỗi block offset $currentOffset, retry $retry/3...")
                    }
                }
                if (!chunkSuccess) isSuccess.set(false)
            }
            offset += reqLen
            // ❌ ĐÃ XÓA SẠCH THREAD.SLEEP! CHO CPU BUNG HẾT SỨC MẠNH!
        }
        executor.shutdown()
        try { executor.awaitTermination(1, TimeUnit.HOURS) } catch (e: Exception) { isSuccess.set(false) }
        try { raf.close() } catch (e: Exception) {}
        if (!isSuccess.get()) File(localP).delete()
        return isSuccess.get()
    }
}
