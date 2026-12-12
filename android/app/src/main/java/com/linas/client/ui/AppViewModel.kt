package com.linas.client.ui

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.ApiException
import com.linas.api.TokenStore
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

data class AppUiState(
    val loading: Boolean = true,
    val loggedIn: Boolean = false,
    val username: String = "",
    val role: String = "",
    val server: String = "",
    val error: String? = null,
    /** 非空时登录页切到两步验证输入。 */
    val pending2fa: String? = null,
)

class AppViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(AppUiState())
    val state: StateFlow<AppUiState> = _state.asStateFlow()

    init {
        restore()
    }

    private fun restore() {
        if (!container.restoreSession()) {
            _state.value = AppUiState(loading = false, server = container.tokens.baseUrl)
            return
        }
        viewModelScope.launch {
            // 令牌可能已过期：探测 /api/profile。网络临时不可用时保留令牌，下次再试。
            val result = runCatching { container.api.profile() }
            val profile = result.getOrNull()
            if (profile == null && (result.exceptionOrNull() as? ApiException)?.code == 401) {
                container.clearSession()
            }
            _state.value = AppUiState(
                loading = false,
                loggedIn = profile != null,
                username = profile?.username.orEmpty(),
                role = profile?.role.orEmpty(),
                server = container.api.http.baseUrl,
            )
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
                container.api.configure(base, null)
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
                _state.update { it.copy(loading = false, error = e.message ?: "登录失败") }
            }
        }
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

    companion object {
        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                AppViewModel(app.container)
            }
        }
    }
}
