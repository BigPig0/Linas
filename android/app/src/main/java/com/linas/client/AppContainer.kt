package com.linas.client

import android.content.Context
import com.linas.api.LinasApi
import com.linas.api.TokenStore

/** 进程级单例：令牌存储 + API 客户端（服务器地址与令牌由会话状态驱动）。 */
class AppContainer(context: Context) {
    val tokens = TokenStore(context)
    val api = LinasApi()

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
