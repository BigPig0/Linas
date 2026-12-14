package com.linas.client.ui.rdesk

import android.app.Application
import android.net.Uri
import android.view.Surface
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.RdeskPeer
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import com.linas.client.rdesk.NativeRdesk
import com.linas.client.rdesk.Vp8Decoder
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch

data class RdeskUiState(
    val connecting: Boolean = true,
    val connected: Boolean = false,
    /** `NativeRdesk.Stage` 序号。 */
    val stage: Int = 0,
    /** 阶段文案（被控端主机名/平台或错误原因）。 */
    val info: String = "正在连接…",
    val failed: Boolean = false,
    val videoWidth: Int = 0,
    val videoHeight: Int = 0,
    val message: String? = null,
)

/** 信令/中继地址：从 `http(s)://host[:port][/prefix]` 拆出 WS 连接参数。 */
internal data class ServerEndpoint(
    val host: String,
    val port: Int,
    val prefix: String,
    val tls: Boolean,
) {
    companion object {
        fun parse(baseUrl: String): ServerEndpoint? {
            val uri = runCatching { Uri.parse(baseUrl) }.getOrNull() ?: return null
            val host = uri.host ?: return null
            val tls = uri.scheme == "https"
            val port = when {
                uri.port > 0 -> uri.port
                tls -> 443
                else -> 80
            }
            return ServerEndpoint(host, port, uri.path.orEmpty().trimEnd('/'), tls)
        }
    }
}

/**
 * 一次远控会话：原生连接/收帧泵 + VP8 解码 + 触摸映射。
 *
 * pump 必须独占一条后台线程（阻塞收帧），输入方法从 UI 线程调用；
 * 因此 `connect` 在同一个协程里跑完连接再进入循环。
 */
class RdeskViewModel(
    application: Application,
    private val container: AppContainer,
    private val peer: RdeskPeer,
    private val password: String,
) : AndroidViewModel(application) {
    private companion object {
        /** 收帧泵的单次阻塞上限：小一点让 UI 输入的锁等待可忽略。 */
        const val PUMP_TIMEOUT_MS = 20
        const val CONNECT_TIMEOUT_SEC = 12
    }

    private val _state = MutableStateFlow(RdeskUiState())
    val state: StateFlow<RdeskUiState> = _state.asStateFlow()

    /** 当前画面的解码器（每次连接一个，重连时换新）。 */
    @Volatile private var decoder: Vp8Decoder? = null

    /** 界面绑定的 Surface；解码器晚于 Surface 就绪时要补上。 */
    @Volatile private var surface: Surface? = null

    /** 连接代号：旧协程的迟到回调（分辨率/画面）不能污染新会话。 */
    @Volatile private var generation = 0

    private var pumpJob: Job? = null

    /** 原生会话句柄；0 表示未创建。 */
    @Volatile private var handle = 0L

    /** 最近一次鼠标位置（远端像素），拖动/右键时复用。 */
    private var pointerX = 0
    private var pointerY = 0
    private var dragging = false

    private val listener = object : NativeRdesk.Listener {
        override fun onStage(stage: Int, info: String) {
            val parsed = NativeRdesk.Stage.of(stage)
            _state.update {
                it.copy(
                    stage = stage,
                    info = info.ifEmpty { it.info },
                    connecting = parsed == NativeRdesk.Stage.WaitHash ||
                        parsed == NativeRdesk.Stage.LoggingIn,
                    connected = parsed == NativeRdesk.Stage.LoggedIn,
                    failed = parsed == NativeRdesk.Stage.Failed || it.failed,
                )
            }
        }

        override fun onVideo(data: ByteArray, key: Boolean, pts: Long, display: Int) {
            // 解码在 pump 线程上同步做（MediaCodec 同步模式不要求 Looper）
            decoder?.submit(data, key, pts)
        }
    }

    init {
        connect()
    }

    private fun connect() {
        val gen = ++generation
        pumpJob = viewModelScope.launch(Dispatchers.IO) {
            val dec = Vp8Decoder()
            dec.onVideoSize = { width, height ->
                if (gen == generation) {
                    _state.update { it.copy(videoWidth = width, videoHeight = height) }
                }
            }
            surface?.let(dec::setSurface)
            decoder = dec
            var native = 0L
            try {
                if (!NativeRdesk.available) {
                    fail("当前设备的 ABI 不支持远程桌面（需要 64 位）")
                    return@launch
                }
                val endpoint = ServerEndpoint.parse(container.api.http.baseUrl)
                if (endpoint == null) {
                    fail("服务器地址无效，请重新登录")
                    return@launch
                }
                native = NativeRdesk.nativeCreate(listener)
                if (native == 0L) {
                    fail("原生远控库初始化失败")
                    return@launch
                }
                handle = native
                val cred = runCatching {
                    container.api.rdeskCredentials()[peer.id]
                }.getOrNull().orEmpty()
                val error = NativeRdesk.nativeConnect(
                    native,
                    endpoint.host,
                    endpoint.port,
                    endpoint.prefix,
                    peer.id,
                    container.api.http.token,
                    password,
                    cred,
                    CONNECT_TIMEOUT_SEC,
                    endpoint.tls,
                )
                if (error != null) {
                    fail(error)
                    return@launch
                }
                while (isActive) {
                    if (!NativeRdesk.nativePump(native, PUMP_TIMEOUT_MS)) break
                }
                // 泵退出：被控端断开、鉴权失败或本端主动关闭
                if (isActive) _state.update {
                    it.copy(
                        connecting = false,
                        connected = false,
                        failed = true,
                        info = "连接已断开",
                    )
                }
            } catch (e: Exception) {
                fail(e.message ?: "远控会话异常")
            } finally {
                if (native != 0L) {
                    NativeRdesk.nativeClose(native)
                    NativeRdesk.nativeDestroy(native)
                    if (handle == native) handle = 0
                }
                dec.release()
                if (decoder === dec) decoder = null
            }
        }
    }

    private fun fail(message: String) {
        _state.update {
            it.copy(connecting = false, connected = false, failed = true, info = message)
        }
    }

    fun consumeMessage() {
        _state.update { it.copy(message = null) }
    }

    // ---------- 画面 ----------

    fun attachSurface(value: Surface) {
        surface = value
        decoder?.setSurface(value)
    }

    fun detachSurface() {
        surface = null
        decoder?.setSurface(null)
    }

    // ---------- 输入 ----------

    /** [nx]/[ny] 为 0..1 的归一化坐标（界面已按显示区域换算）。 */
    fun pointerDown(nx: Float, ny: Float) {
        if (!mapToRemote(nx, ny)) return
        dragging = true
        send(NativeRdesk.Mouse.mask(NativeRdesk.Mouse.DOWN, NativeRdesk.Mouse.LEFT))
    }

    fun pointerMove(nx: Float, ny: Float) {
        if (!dragging) return
        if (!mapToRemote(nx, ny)) return
        // 按住左键拖动：每次移动都带 DOWN|LEFT（与官方鼠标拖动语义一致）
        send(NativeRdesk.Mouse.mask(NativeRdesk.Mouse.DOWN, NativeRdesk.Mouse.LEFT))
    }

    fun pointerUp() {
        if (!dragging) return
        dragging = false
        send(NativeRdesk.Mouse.mask(NativeRdesk.Mouse.UP, NativeRdesk.Mouse.LEFT))
    }

    /** 轻点：远端点一下左键。 */
    fun tap(nx: Float, ny: Float) {
        if (!mapToRemote(nx, ny)) return
        send(NativeRdesk.Mouse.mask(NativeRdesk.Mouse.DOWN, NativeRdesk.Mouse.LEFT))
        send(NativeRdesk.Mouse.mask(NativeRdesk.Mouse.UP, NativeRdesk.Mouse.LEFT))
    }

    /** 长按：右键单击（打开上下文菜单）。 */
    fun rightClick(nx: Float, ny: Float) {
        if (!mapToRemote(nx, ny)) return
        send(NativeRdesk.Mouse.mask(NativeRdesk.Mouse.DOWN, NativeRdesk.Mouse.RIGHT))
        send(NativeRdesk.Mouse.mask(NativeRdesk.Mouse.UP, NativeRdesk.Mouse.RIGHT))
    }

    /**
     * 滚动：[delta] 正数向上、负数向下。官方把滚轮当作 `mask=3` 的鼠标事件，
     * 增量放在 `y` 轴（见 web 端 `send_mouse` 的 `{"type":"wheel","y":...}`）。
     */
    fun wheel(delta: Int) {
        if (delta == 0) return
        val h = handle
        if (h == 0L) return
        NativeRdesk.nativeSendMouse(h, NativeRdesk.Mouse.WHEEL, 0, delta)
    }

    /** 文本输入（`seq` 通道，支持中文/emoji）。 */
    fun sendText(text: String) {
        if (text.isEmpty()) return
        val h = handle
        if (h == 0L) return
        NativeRdesk.nativeSendKeyText(h, text)
    }

    fun sendKey(controlKey: Int) {
        val h = handle
        if (h == 0L) return
        NativeRdesk.nativeSendKeyCtrl(h, true, true, controlKey)
    }

    fun sendClipboard(text: String) {
        val h = handle
        if (h == 0L || text.isEmpty()) return
        NativeRdesk.nativeSendClipboard(h, text)
    }

    fun reconnect() {
        pumpJob?.cancel()
        handle = 0
        _state.value = RdeskUiState()
        connect()
    }

    /** 主动断开（退出会话页时调用）；句柄由泵协程的 finally 销毁。 */
    fun stop() {
        pumpJob?.cancel()
        val h = handle
        if (h != 0L) NativeRdesk.nativeClose(h)
    }

    private fun mapToRemote(nx: Float, ny: Float): Boolean {
        val width = _state.value.videoWidth
        val height = _state.value.videoHeight
        if (width <= 0 || height <= 0) {
            _state.update { it.copy(message = "尚未收到画面，稍候再操作") }
            return false
        }
        pointerX = (nx.coerceIn(0f, 1f) * width).toInt().coerceIn(0, width - 1)
        pointerY = (ny.coerceIn(0f, 1f) * height).toInt().coerceIn(0, height - 1)
        return true
    }

    private fun send(mask: Int) {
        val h = handle
        if (h == 0L) return
        NativeRdesk.nativeSendMouse(h, mask, pointerX, pointerY)
    }

    override fun onCleared() {
        // 关掉 socket 让阻塞中的 pump 立刻返回；句柄由协程 finally 销毁
        stop()
        super.onCleared()
    }

    companion object {
        fun factory(peer: RdeskPeer, password: String) = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                RdeskViewModel(app, app.container, peer, password)
            }
        }
    }
}
