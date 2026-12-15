package com.linas.client.rdesk

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import android.media.MediaCodec
import android.media.MediaFormat
import android.util.Log
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger

/**
 * 远控远端音频播放：被控端推 Opus 包（10ms/包、采样率 8k–48k、单/双声道），
 * 用 MediaCodec 的 `audio/opus` 解成 PCM 16bit，再写 AudioTrack 播放。
 *
 * 线程模型：泵线程只调用 [submit]（非阻塞入队）；解码在独立线程里同步跑，
 * 队列满时丢最旧帧，避免积压导致声音越来越滞后。
 * 被控端在订阅音频服务/音频格式变化时会重发 `Misc.audio_format` → [configure]。
 */
class RdeskAudioPlayer {
    private companion object {
        const val TAG = "RdeskAudio"
        const val MIME = "audio/opus"
        const val FRAME_PTS_US = 10_000L   // 10ms/包（被控端抓帧节拍）
        const val MAX_QUEUED = 120         // 约 1.2 秒
        const val DEQUEUE_TIMEOUT_US = 10_000L
    }

    private data class StreamFormat(
        val generation: Int,
        val sampleRate: Int,
        val channels: Int,
    )

    @Volatile private var format: StreamFormat? = null
    @Volatile private var enabled = true
    @Volatile private var running = true
    private val nextGeneration = AtomicInteger(1)
    private val frames = ArrayBlockingQueue<ByteArray>(MAX_QUEUED)

    private val thread = Thread(::run, "rdesk-audio").apply {
        isDaemon = true
        start()
    }

    /** 被控端下发音频参数（Misc.audio_format）。非法值忽略。 */
    fun configure(sampleRate: Int, channels: Int) {
        if (!running || sampleRate <= 0 || channels !in 1..2) return
        frames.clear()
        format = StreamFormat(nextGeneration.getAndIncrement(), sampleRate, channels)
    }

    /** 入队一个 Opus 包（来自泵线程）。关闭或异常数据直接丢弃。 */
    fun submit(packet: ByteArray) {
        if (!enabled || packet.isEmpty()) return
        if (!frames.offer(packet)) {
            frames.poll()
            frames.offer(packet)
        }
    }

    /** 开关播放；关闭后释放解码器/音轨，重新打开等下一次 audio_format 重建。 */
    fun setEnabled(value: Boolean) {
        enabled = value
        if (!value) {
            frames.clear()
            format = null
        }
    }

    fun release() {
        if (!running) return
        running = false
        frames.clear()
        format = null
        thread.interrupt()
        runCatching { thread.join(500) }
    }

    private fun run() {
        var codec: MediaCodec? = null
        var track: AudioTrack? = null
        var activeGeneration = -1
        var trackRate = 0
        var trackChannels = 0
        var framePtsUs = 0L
        val info = MediaCodec.BufferInfo()
        try {
            while (running) {
                val current = format
                if (current == null) {
                    releaseAudio(codec, track)
                    codec = null
                    track = null
                    activeGeneration = -1
                    try {
                        frames.poll(50, TimeUnit.MILLISECONDS)
                    } catch (_: InterruptedException) {
                        // release() 打断
                    }
                    continue
                }
                if (current.generation != activeGeneration) {
                    releaseAudio(codec, track)
                    codec = null
                    track = null
                    activeGeneration = current.generation
                    framePtsUs = 0L
                    trackRate = current.sampleRate
                    trackChannels = current.channels
                    val created = createCodec(current)
                    codec = created
                    if (codec != null) {
                        track = createTrack(trackRate, trackChannels)
                    }
                }
                val c = codec ?: continue
                val packet = try {
                    frames.poll(20, TimeUnit.MILLISECONDS)
                } catch (_: InterruptedException) {
                    null
                } ?: continue
                if (format?.generation != activeGeneration) continue

                // 送一个包进解码器
                var fed = false
                for (attempt in 0 until 4) {
                    val inIndex = c.dequeueInputBuffer(DEQUEUE_TIMEOUT_US)
                    if (inIndex < 0) break
                    val buffer = c.getInputBuffer(inIndex)
                    if (buffer == null) {
                        c.queueInputBuffer(inIndex, 0, 0, 0, 0)
                        break
                    }
                    if (buffer.capacity() < packet.size) {
                        Log.w(TAG, "Opus 包过大（${packet.size} > ${buffer.capacity()}），丢弃")
                        c.queueInputBuffer(inIndex, 0, 0, 0, 0)
                        fed = true
                        break
                    }
                    buffer.clear()
                    buffer.put(packet)
                    c.queueInputBuffer(inIndex, 0, packet.size, framePtsUs, 0)
                    framePtsUs += FRAME_PTS_US
                    fed = true
                    break
                }
                if (!fed) continue

                // 取解码输出写音轨（阻塞写自然控制节奏）
                while (true) {
                    val outIndex = c.dequeueOutputBuffer(info, 0)
                    if (outIndex == MediaCodec.INFO_TRY_AGAIN_LATER) break
                    if (outIndex == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                        // Opus 解码输出固定 48k 的场景：以解码器实际输出格式为准重建音轨
                        val outFormat = c.outputFormat
                        val rate = outFormat.getInteger(MediaFormat.KEY_SAMPLE_RATE, trackRate)
                        val channels = outFormat.getInteger(MediaFormat.KEY_CHANNEL_COUNT, trackChannels)
                        if (rate > 0 && channels in 1..2 &&
                            (rate != trackRate || channels != trackChannels)
                        ) {
                            runCatching { track?.stop() }
                            runCatching { track?.release() }
                            trackRate = rate
                            trackChannels = channels
                            track = createTrack(rate, channels)
                        }
                        continue
                    }
                    if (outIndex < 0) break
                    val t = track
                    val out = c.getOutputBuffer(outIndex)
                    if (t != null && out != null && info.size > 0 && info.offset >= 0) {
                        val size = info.size.coerceAtMost(out.capacity() - info.offset)
                        out.position(info.offset)
                        out.limit(info.offset + size)
                        val written = t.write(out, size, AudioTrack.WRITE_BLOCKING)
                        if (written < 0) Log.w(TAG, "AudioTrack.write 失败: $written")
                    }
                    c.releaseOutputBuffer(outIndex, false)
                }
            }
        } catch (e: Exception) {
            Log.w(TAG, "音频线程异常退出", e)
        } finally {
            releaseAudio(codec, track)
        }
    }

    private fun createCodec(fmt: StreamFormat): MediaCodec? {
        var codec: MediaCodec? = null
        try {
            val mediaFormat = MediaFormat.createAudioFormat(MIME, fmt.sampleRate, fmt.channels)
            // MediaCodec 的 Opus 解码器要求 csd-0 带 19 字节 OpusHead
            mediaFormat.setByteBuffer("csd-0", opusHead(fmt.sampleRate, fmt.channels))
            mediaFormat.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 16384)
            mediaFormat.setInteger(MediaFormat.KEY_PCM_ENCODING, AudioFormat.ENCODING_PCM_16BIT)
            codec = MediaCodec.createDecoderByType(MIME).apply {
                configure(mediaFormat, null, null, 0)
                start()
            }
            return codec
        } catch (e: Exception) {
            Log.w(TAG, "创建 Opus 解码器失败", e)
            runCatching { codec?.release() }
            return null
        }
    }

    private fun createTrack(sampleRate: Int, channels: Int): AudioTrack? {
        var track: AudioTrack? = null
        try {
            val channelMask = if (channels == 1) {
                AudioFormat.CHANNEL_OUT_MONO
            } else {
                AudioFormat.CHANNEL_OUT_STEREO
            }
            val minBuffer = AudioTrack.getMinBufferSize(
                sampleRate,
                channelMask,
                AudioFormat.ENCODING_PCM_16BIT,
            )
            // 约 200ms 缓冲；厂商返回负值时用兜底值
            val bufferBytes = maxOf(minBuffer, sampleRate * channels * 2 / 5, 4096)
            track = AudioTrack.Builder()
                .setAudioAttributes(
                    AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .build()
                )
                .setAudioFormat(
                    AudioFormat.Builder()
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                        .setSampleRate(sampleRate)
                        .setChannelMask(channelMask)
                        .build()
                )
                .setBufferSizeInBytes(bufferBytes)
                .setTransferMode(AudioTrack.MODE_STREAM)
                .build()
            track.play()
            Log.i(TAG, "Opus 播放就绪 ${sampleRate}Hz/${channels}ch")
            return track
        } catch (e: Exception) {
            Log.w(TAG, "创建音轨失败", e)
            runCatching { track?.release() }
            return null
        }
    }

    private fun releaseAudio(codec: MediaCodec?, track: AudioTrack?) {
        if (codec != null) {
            runCatching { codec.stop() }
            runCatching { codec.release() }
        }
        if (track != null) {
            runCatching { track.stop() }
            runCatching { track.release() }
        }
    }

    /** 19 字节 OpusHead（RFC 7845，小端）。 */
    private fun opusHead(sampleRate: Int, channels: Int): ByteBuffer {
        val head = ByteBuffer.allocate(19).order(ByteOrder.LITTLE_ENDIAN)
        head.put("OpusHead".toByteArray(Charsets.US_ASCII))
        head.put(1)                 // version
        head.put(channels.toByte()) // channel count
        head.putShort(0)            // pre-skip
        head.putInt(sampleRate)     // input sample rate
        head.putShort(0)            // output gain
        head.put(0)                 // channel mapping family
        head.flip()
        return head
    }
}
