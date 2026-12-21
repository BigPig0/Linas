package com.linas.client.ui

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.ApiException
import com.linas.api.CertTrust
import com.linas.api.TokenStore
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import java.security.cert.CertificateException
import javax.net.ssl.SSLException

data class AppUiState(
    val loading: Boolean = true,
    val loggedIn: Boolean = false,
    val username: String = "",
    val role: String = "",
    val server: String = "",
    val error: String? = null,
    /** 非空时登录页切到两步验证输入。 */
    val pending2fa: String? = null,
    /** 上次失败是证书问题（多为自签）：登录页给出「信任服务器证书」入口。 */
    val certError: Boolean = false,
    /** 已取到的服务器证书指纹，非空时弹确认框。 */
    val certFingerprint: String? = null,
)

class AppViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(AppUiState())
    val state: StateFlow<AppUiState> = _state.asStateFlow()
    private var refreshing = false

    init {
        restore()
    }

    private fun restore() {
        if (!container.restoreSession()) {
            _state.value = AppUiState(loading = false, server = container.tokens.baseUrl)
            return
        }
        viewModelScope.launch {
            // 先续期再探测：令牌已过期（401）直接清会话；网络临时不可用时保留令牌，下次再试。
            val refreshResult = runCatching { container.api.refresh() }
            if ((refreshResult.exceptionOrNull() as? ApiException)?.code == 401) {
                container.clearSession()
                _state.value = AppUiState(loading = false, server = container.tokens.baseUrl)
                return@launch
            }
            val result = runCatching { container.api.profile() }
            val profile = result.getOrNull()
            if (profile == null && (result.exceptionOrNull() as? ApiException)?.code == 401) {
                container.clearSession()
            }
            val failure = result.exceptionOrNull()
            _state.value = AppUiState(
                loading = false,
                loggedIn = profile != null,
                username = profile?.username.orEmpty(),
                role = profile?.role.orEmpty(),
                server = container.api.http.baseUrl,
                certError = profile == null && failure != null && isCertificateFailure(failure),
            )
        }
    }

    /** 应用回到前台时续期；令牌已失效则退回登录页，网络失败静默保留会话。 */
    fun refreshSession() {
        if (!_state.value.loggedIn || refreshing) return
        refreshing = true
        viewModelScope.launch {
            try {
                container.api.refresh()
            } catch (e: ApiException) {
                if (e.code == 401 && _state.value.loggedIn) {
                    container.clearSession()
                    _state.value = AppUiState(
                        loading = false,
                        server = container.tokens.baseUrl,
                        error = "会话已过期，请重新登录",
                    )
                }
            } catch (e: Exception) {
                // 网络/服务端暂时不可用：保留会话，下次回前台再试
            } finally {
                refreshing = false
            }
        }
    }

    fun login(server: String, username: String, password: String) {
        val base = TokenStore.normalizeBaseUrl(server)
        if (base.isEmpty()) {
            _state.update { it.copy(error = "请输入服务器地址") }
            return
        }
        _state.update { it.copy(loading = true, error = null) }
        viewModelScope.launch {
            try {
                container.configure(base, null)
                val result = container.api.login(username, password)
                val token = result.token
                when {
                    result.need2fa -> _state.update {
                        it.copy(loading = false, pending2fa = result.challenge.orEmpty())
                    }
                    !token.isNullOrEmpty() -> {
                        container.saveSession(base, token)
                        val profile = runCatching { container.api.profile() }.getOrNull()
                        container.tokens.username = profile?.username ?: result.username ?: username
                        _state.value = AppUiState(
                            loading = false,
                            loggedIn = true,
                            username = profile?.username ?: result.username ?: username,
                            role = profile?.role ?: result.role.orEmpty(),
                            server = container.api.http.baseUrl,
                        )
                    }
                    else -> _state.update { it.copy(loading = false, error = "服务器未返回令牌") }
                }
            } catch (e: Exception) {
                val cert = isCertificateFailure(e)
                _state.update {
                    it.copy(
                        loading = false,
                        error = e.message ?: "登录失败",
                        certError = cert,
                    )
                }
            }
        }
    }

    /** 读一次服务器证书指纹，供登录页确认（自签证书的 TOFU 流程）。 */
    fun inspectCertificate(server: String) {
        val base = TokenStore.normalizeBaseUrl(server)
        if (!base.startsWith("https://")) {
            _state.update { it.copy(error = "只有 https 地址需要信任证书") }
            return
        }
        _state.update { it.copy(loading = true, error = null) }
        viewModelScope.launch {
            val fingerprint = CertTrust.fetchFingerprint(base)
            _state.update {
                it.copy(
                    loading = false,
                    certFingerprint = fingerprint,
                    error = if (fingerprint == null) {
                        "无法读取服务器证书：请检查地址/端口与网络"
                    } else {
                        it.error
                    },
                )
            }
        }
    }

    /** 信任刚确认的证书；登录页随后会用同一地址重试登录。 */
    fun trustCertificate(server: String, fingerprint: String) {
        container.trustCertificate(TokenStore.normalizeBaseUrl(server), fingerprint)
        _state.update { it.copy(certFingerprint = null, certError = false, error = null) }
    }

    fun dismissCertificate() {
        _state.update { it.copy(certFingerprint = null) }
    }

    fun verify2fa(code: String) {
        val challenge = _state.value.pending2fa ?: return
        if (code.isBlank()) {
            _state.update { it.copy(error = "请输入验证码") }
            return
        }
        _state.update { it.copy(loading = true, error = null) }
        viewModelScope.launch {
            try {
                val result = container.api.login2fa(challenge, code)
                val token = result.token ?: throw IllegalStateException("服务器未返回令牌")
                container.saveSession(container.api.http.baseUrl, token)
                val profile = runCatching { container.api.profile() }.getOrNull()
                profile?.username?.let { container.tokens.username = it }
                _state.value = AppUiState(
                    loading = false,
                    loggedIn = true,
                    username = profile?.username ?: container.tokens.username,
                    role = profile?.role.orEmpty(),
                    server = container.api.http.baseUrl,
                )
            } catch (e: Exception) {
                _state.update { it.copy(loading = false, error = e.message ?: "验证失败") }
            }
        }
    }

    fun cancel2fa() {
        _state.update { it.copy(pending2fa = null, error = null) }
    }

    fun logout() {
        viewModelScope.launch {
            runCatching { container.api.logout() }
            container.clearSession()
            _state.value = AppUiState(loading = false, server = container.tokens.baseUrl)
        }
    }

    fun clearError() {
        _state.update { it.copy(error = null) }
    }

    /** 证书链/握手失败：OkHttp 会把自签错误包成 SSLHandshakeException。 */
    private fun isCertificateFailure(error: Throwable): Boolean {
        var cause: Throwable? = error
        var depth = 0
        while (cause != null && depth < 8) {
            if (cause is SSLException || cause is CertificateException) return true
            cause = cause.cause.takeIf { it !== cause }
            depth++
        }
        return false
    }

    companion object {
        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                AppViewModel(app.container)
            }
        }
    }
}
