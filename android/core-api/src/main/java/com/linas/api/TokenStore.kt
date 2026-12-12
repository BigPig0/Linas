package com.linas.api

import android.content.Context

/**
 * 会话持久化：服务器地址、用户名、令牌。
 * 令牌经 Keystore AES-GCM 加密后再写入 SharedPreferences。
 */
class TokenStore(context: Context) {
    private val prefs = context.applicationContext
        .getSharedPreferences(PREFS, Context.MODE_PRIVATE)
    private val box = SecretBox(KEY_ALIAS)

    var baseUrl: String
        get() = prefs.getString(KEY_BASE_URL, "").orEmpty()
        set(value) {
            prefs.edit().putString(KEY_BASE_URL, normalizeBaseUrl(value)).apply()
        }

    var username: String
        get() = prefs.getString(KEY_USERNAME, "").orEmpty()
        set(value) {
            prefs.edit().putString(KEY_USERNAME, value).apply()
        }

    var token: String?
        get() {
            val stored = prefs.getString(KEY_TOKEN, null) ?: return null
            return box.decrypt(stored)
        }
        set(value) {
            val editor = prefs.edit()
            val encrypted = value?.takeIf { it.isNotEmpty() }?.let { box.encrypt(it) }
            if (encrypted == null) editor.remove(KEY_TOKEN) else editor.putString(KEY_TOKEN, encrypted)
            editor.apply()
        }

    fun clearToken() {
        prefs.edit().remove(KEY_TOKEN).apply()
    }

    companion object {
        private const val PREFS = "linas_session"
        private const val KEY_BASE_URL = "base_url"
        private const val KEY_USERNAME = "username"
        private const val KEY_TOKEN = "token"
        private const val KEY_ALIAS = "linas_token_key"

        /** 用户可只填 `192.168.1.10:8080`，补默认 http://；带协议的原样保留。 */
        fun normalizeBaseUrl(raw: String): String {
            val trimmed = raw.trim().trimEnd('/')
            if (trimmed.isEmpty()) return ""
            return if (trimmed.startsWith("http://") || trimmed.startsWith("https://")) {
                trimmed
            } else {
                "http://$trimmed"
            }
        }
    }
}
