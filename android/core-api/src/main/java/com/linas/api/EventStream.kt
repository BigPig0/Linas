package com.linas.api

import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.channels.awaitClose
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.callbackFlow
import kotlinx.coroutines.flow.emitAll
import kotlinx.coroutines.flow.flow
import kotlinx.coroutines.flow.flowOn
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.json.Json
import okhttp3.Request
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener

/**
 * `/ws` 事件流（服务端把事件总线里的话题原样广播，如 `download.task`、`fs.change`）。
 *
 * 鉴权走请求头：浏览器不能给 WebSocket 设头，服务端因此才支持 `?token=`；
 * 客户端能设头，就用复用 [HttpEngine] 令牌拦截器的同一份 OkHttp 客户端，
 * 令牌刷新后下一个连接自动生效。断线后固定间隔重连，直到收集方取消。
 */
class EventStream(private val http: HttpEngine) {

    fun events(): Flow<WsEvent> = flow {
        while (true) {
            try {
                emitAll(connectOnce())
            } catch (e: CancellationException) {
                throw e
            } catch (_: Exception) {
                // 鉴权失败/网络中断：等一会再连，避免空转
            }
            delay(RECONNECT_DELAY_MS)
        }
    }.flowOn(Dispatchers.IO)

    private fun connectOnce(): Flow<WsEvent> = callbackFlow {
        val url = wsUrl()
        if (url.isEmpty()) {
            close(ApiException(0, "服务器地址为空"))
            return@callbackFlow
        }
        val listener = object : WebSocketListener() {
            override fun onMessage(webSocket: WebSocket, text: String) {
                val event = runCatching { JSON.decodeFromString<WsEvent>(text) }.getOrNull()
                if (event != null) trySend(event)
            }

            override fun onFailure(webSocket: WebSocket, t: Throwable, response: Response?) {
                close(t)
            }

            override fun onClosed(webSocket: WebSocket, code: Int, reason: String) {
                close(ApiException(code, reason.ifEmpty { "连接已关闭" }))
            }
        }
        val socket = http.okHttp.newWebSocket(Request.Builder().url(url).build(), listener)
        awaitClose { socket.cancel() }
    }

    /** `http://host:port` → `ws://host:port/ws`。 */
    private fun wsUrl(): String {
        val base = http.baseUrl.trimEnd('/')
        if (base.isEmpty()) return ""
        val root = when {
            base.startsWith("https://") -> "wss://" + base.removePrefix("https://")
            base.startsWith("http://") -> "ws://" + base.removePrefix("http://")
            else -> "ws://$base"
        }
        return "$root/ws"
    }

    private companion object {
        const val RECONNECT_DELAY_MS = 3_000L
        val JSON = Json { ignoreUnknownKeys = true }
    }
}
