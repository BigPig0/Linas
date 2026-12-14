package com.linas.client

import android.content.Context
import com.linas.api.EventStream
import com.linas.api.LinasApi
import com.linas.api.TokenStore
import com.linas.api.WsEvent
import com.linas.client.backup.BackupPrefs
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.shareIn

/** 进程级单例：令牌存储 + API 客户端（服务器地址与令牌由会话状态驱动）。 */
class AppContainer(context: Context) {
    val tokens = TokenStore(context)
    val api = LinasApi()
    /** 照片备份设置（本地偏好，不涉密）。 */
    val backup = BackupPrefs(context)

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Default)

    /**
     * 服务端事件广播。只在有订阅者时保持连接（`WhileSubscribed`），
     * 因此退到后台/退出界面后不会占用长连接。
     */
    val events: SharedFlow<WsEvent> = EventStream(api.http).events()
        .shareIn(scope, SharingStarted.WhileSubscribed(5_000), replay = 0)

    init {
        if (tokens.baseUrl.isNotEmpty()) {
            api.configure(tokens.baseUrl, tokens.token)
        }
    }

    fun saveSession(baseUrl: String, token: String) {
        tokens.baseUrl = baseUrl
        tokens.token = token
        api.configure(tokens.baseUrl, token)
    }

    fun clearSession() {
        tokens.token = null
        api.configure(tokens.baseUrl, null)
    }

    /** 有可用令牌时恢复 API 配置；返回是否已登录（令牌是否解出）。 */
    fun restoreSession(): Boolean {
        val token = tokens.token ?: return false
        api.configure(tokens.baseUrl, token)
        return true
    }
}
