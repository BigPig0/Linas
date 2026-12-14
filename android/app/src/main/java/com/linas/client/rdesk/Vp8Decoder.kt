package com.linas.client.rdesk

import android.media.MediaCodec
import android.media.MediaFormat
import android.view.Surface
import android.util.Log

/**
 * VP8 → Surface 硬解（MediaCodec）。
 *
 * 被控端把一帧画面打包成一个 `EncodedVideoFrame`（`VideoFrame.vp8s.frames[]`
 * 里通常只有 1 个，偶尔会是几帧一批），只有关键帧的头里带分辨率，所以这里
 * 以关键帧为准（重新）configure：分辨率变化（切换显示器、缩放）时旧解码器
 * 直接换掉，拿到首个关键帧前的非关键帧丢弃。
 */
class Vp8Decoder {
    private companion object {
        const val TAG = "Vp8Decoder"
        const val MIME = "video/x-vnd.on2.vp8"
        const val DEQUEUE_TIMEOUT_US = 10_000L
    }

    /** 解码分辨率变化（首帧/切换显示器）时回调，供界面做等比缩放。 */
    @Volatile var onVideoSize: ((width: Int, height: Int) -> Unit)? = null

    private val info = MediaCodec.BufferInfo()
    private var codec: MediaCodec? = null
    private var surface: Surface? = null
    private var width = 0
    private var height = 0
    private var frameIndex = 0L

    /** Surface 还没就绪时收到的关键帧：等解码器建好立刻补喂，避免干等下一个关键帧。 */
    private var pendingKey: ByteArray? = null

    @Synchronized
    fun setSurface(value: Surface?) {
        if (surface === value) return
        surface = value
        releaseCodec()
        // attach 时可能已有积压的关键帧（首帧通常早于 surfaceCreated）
        pendingKey?.let { data ->
            pendingKey = null
            submit(data, key = true, pts = 0)
        }
    }

    @Synchronized
    fun release() {
        surface = null
        pendingKey = null
        releaseCodec()
    }

    /** 提交一帧；[key] 为真时解析 VP8 头拿分辨率并按需重建解码器。 */
    @Synchronized
    fun submit(data: ByteArray, key: Boolean, pts: Long) {
        if (data.isEmpty()) return
        if (key) {
            val size = parseVp8Size(data)
            if (size != null && (size.first != width || size.second != height || codec == null)) {
                if (!createCodec(size.first, size.second)) {
                    // 没有 Surface：暂存最新的关键帧（旧的没必要留）
                    pendingKey = data
                    return
                }
            }
        }
        val active = codec ?: run {
            if (key) pendingKey = data
            return
        }
        feed(active, data, key, pts)
        drain(active)
    }

    private fun createCodec(newWidth: Int, newHeight: Int): Boolean {
        val target = surface ?: return false
        releaseCodec()
        return try {
            val format = MediaFormat.createVideoFormat(MIME, newWidth, newHeight)
            // 桌面画面：解出多少就显示多少，不做额外色彩/低延迟开关（各厂商支持不一）
            val created = MediaCodec.createDecoderByType(MIME)
            created.configure(format, target, null, 0)
            created.start()
            codec = created
            width = newWidth
            height = newHeight
            pendingKey = null
            Log.i(TAG, "解码器就绪 ${newWidth}x${newHeight}")
            onVideoSize?.invoke(newWidth, newHeight)
            true
        } catch (e: Exception) {
            Log.w(TAG, "创建 VP8 解码器失败", e)
            codec = null
            false
        }
    }

    private fun feed(codec: MediaCodec, data: ByteArray, key: Boolean, pts: Long) {
        repeat(4) {
            val index = codec.dequeueInputBuffer(DEQUEUE_TIMEOUT_US)
            if (index < 0) return
            val buffer = codec.getInputBuffer(index) ?: return
            if (buffer.capacity() < data.size) {
                Log.w(TAG, "输入缓冲过小（${buffer.capacity()} < ${data.size}），丢帧")
                codec.queueInputBuffer(index, 0, 0, 0, 0)
                return
            }
            buffer.clear()
            buffer.put(data)
            // pts 用本地递增计数：被控端 pts 可能为 0/重复值，解码器要求单调
            val flags = if (key) MediaCodec.BUFFER_FLAG_KEY_FRAME else 0
            codec.queueInputBuffer(index, 0, data.size, ++frameIndex * 16_666L, flags)
            return
        }
    }

    private fun drain(codec: MediaCodec) {
        while (true) {
            when (val index = codec.dequeueOutputBuffer(info, 0)) {
                MediaCodec.INFO_TRY_AGAIN_LATER -> return
                MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> {
                    val format = codec.outputFormat
                    Log.i(TAG, "输出格式 ${format.getString(MediaFormat.KEY_MIME)} " +
                        "${format.getInteger(MediaFormat.KEY_WIDTH)}x" +
                        format.getInteger(MediaFormat.KEY_HEIGHT))
                }
                else -> {
                    if (index < 0) return
                    val eos = info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0
                    // true = 渲染到 Surface
                    codec.releaseOutputBuffer(index, true)
                    if (eos) return
                }
            }
        }
    }

    private fun releaseCodec() {
        val current = codec ?: return
        codec = null
        try {
            current.stop()
        } catch (_: Exception) {
        }
        try {
            current.release()
        } catch (_: Exception) {
        }
    }

    /** VP8 关键帧头：frame tag(3) + 0x9d 0x01 0x2a + 14bit 宽 + 14bit 高。 */
    private fun parseVp8Size(data: ByteArray): Pair<Int, Int>? {
        if (data.size < 10) return null
        if (data[0].toInt() and 0x01 != 0) return null
        if (data[3] != 0x9d.toByte() || data[4] != 0x01.toByte() || data[5] != 0x2a.toByte()) {
            return null
        }
        val w = (data[6].toInt() and 0xff) or ((data[7].toInt() and 0x3f) shl 8)
        val h = (data[8].toInt() and 0xff) or ((data[9].toInt() and 0x3f) shl 8)
        if (w <= 0 || h <= 0) return null
        return w to h
    }
}
