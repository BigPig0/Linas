package com.linas.client.rdesk

import android.util.Log

/**
 * 远控原生桥（`liblinasrd.so` = client/core 的 rdesk 会话核心 + JNI）。
 *
 * 只封装信令/中继/消息协议；画面解码、输入映射在 Kotlin 侧完成。
 * 连接后必须由**同一条后台线程**循环调用 [nativePump]（收帧阻塞），
 * [nativeSendMouse] 等输入方法可从 UI 线程直接调用。
 */
object NativeRdesk {
    private const val TAG = "NativeRdesk"

    /** 阶段序号与 C++ `lrd::RdeskSession::Stage` 一致。 */
    enum class Stage(val code: Int) {
        Idle(0),
        WaitHash(1),
        LoggingIn(2),
        LoggedIn(3),
        Failed(4),
        ;

        companion object {
            fun of(code: Int): Stage = entries.firstOrNull { it.code == code } ?: Idle
        }
    }

    /** 回调在 pump 线程触发；实现里不要做耗时操作，也不要同步回调 native（会撞同一把锁）。 */
    interface Listener {
        fun onStage(stage: Int, info: String)

        fun onVideo(data: ByteArray, key: Boolean, pts: Long, display: Int)

        /** 登录成功后上报显示器清单（已格式化的标签）与当前屏序号。 */
        fun onDisplays(labels: Array<String>, current: Int)

        /** 被控端通知当前屏变化（切换完成 / 显示器热插拔）。 */
        fun onDisplayChanged(display: Int, width: Int, height: Int)

        /** 被控端剪贴板文本（UTF-8 字节）。 */
        fun onClipboard(utf8: ByteArray)

        /** 音频参数（来自 Misc.audio_format）：Opus 采样率与声道数。 */
        fun onAudioFormat(sampleRate: Int, channels: Int)

        /** 一个 Opus 音频包（来自 Message.audio_frame）。 */
        fun onAudioFrame(data: ByteArray)
    }

    /**
     * 原生库是否可用。只编了 64 位 ABI（arm64-v8a / x86_64），32 位设备上
     * `loadLibrary` 会失败；用尽最大努力降级，不让远控缺失拖垮整个 App。
     */
    val available: Boolean by lazy {
        runCatching { System.loadLibrary("linasrd") }
            .onFailure { Log.w(TAG, "liblinasrd 加载失败（此 ABI 不支持远控）", it) }
            .isSuccess
    }

    external fun nativeCreate(listener: Listener): Long

    /**
     * 连接中继并启动会话（阻塞，含信令握手）。
     *
     * @param credB64 `/api/rdesk/credentials` 里该设备的免密 hash（base64）；为空则用手输密码
     * @param tls 为真走 wss（当前 Android 原生库未带 TLS，会返回明确的错误文案）
     * @return 失败文案；null = 已挂上中继、等待被控端质询
     */
    external fun nativeConnect(
        handle: Long,
        host: String,
        port: Int,
        prefix: String,
        peerId: String,
        token: String,
        typedPassword: String,
        credB64: String,
        timeoutSec: Int,
        tls: Boolean,
    ): String?

    external fun nativePump(handle: Long, timeoutMs: Int): Boolean

    external fun nativeSendMouse(handle: Long, mask: Int, x: Int, y: Int): Boolean

    external fun nativeSendKeyCtrl(
        handle: Long,
        down: Boolean,
        press: Boolean,
        controlKey: Int,
    ): Boolean

    external fun nativeSendKeyChar(
        handle: Long,
        down: Boolean,
        press: Boolean,
        chr: Int,
    ): Boolean

    external fun nativeSendKeyText(handle: Long, text: String): Boolean

    external fun nativeSendClipboard(handle: Long, text: String): Boolean

    /** 切换被控端显示器（Misc.switch_display，不改远端分辨率）。 */
    external fun nativeSwitchDisplay(handle: Long, display: Int): Boolean

    /** 开关被控端音频推流（Misc.option.disable_audio），关闭后不再收到音轨。 */
    external fun nativeSetAudioEnabled(handle: Long, enabled: Boolean): Boolean

    /** 开关被控端剪贴板同步（Misc.option.disable_clipboard）。 */
    external fun nativeSetClipboardEnabled(handle: Long, enabled: Boolean): Boolean

    external fun nativeClose(handle: Long)

    external fun nativeDestroy(handle: Long)

    /**
     * 鼠标掩码：**低 3 位是事件类型，按钮位左移 3 位**（`type or (button shl 3)`，
     * 与官方 web 客户端 `send_mouse` 一致——注意不是反过来）。
     */
    object Mouse {
        const val MOVE = 0
        const val DOWN = 1
        const val UP = 2
        const val WHEEL = 3
        const val TRACKPAD = 4

        const val LEFT = 1
        const val RIGHT = 2
        const val WHEEL_BTN = 4
        const val BACK = 8
        const val FORWARD = 16

        fun mask(type: Int, button: Int): Int = type or (button shl 3)
    }

    /** 常用键（官方 `hbb_ControlKey` 子集）。 */
    object Key {
        const val BACKSPACE = 2
        const val DELETE = 5
        const val DOWN_ARROW = 6
        const val END = 7
        const val ESCAPE = 8
        const val HOME = 21
        const val LEFT_ARROW = 22
        const val PAGE_DOWN = 25
        const val PAGE_UP = 26
        const val RETURN = 27
        const val RIGHT_ARROW = 28
        const val SPACE = 30
        const val TAB = 31
        const val UP_ARROW = 32
    }

    internal fun log(message: String) = Log.d(TAG, message)
}
