package com.linas.client.ui.account

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.ApiTokenCreated
import com.linas.api.ApiTokenInfo
import com.linas.api.SessionInfo
import com.linas.api.TwoFactorSetup
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

data class SecurityUiState(
    val busy: Boolean = false,
    val error: String? = null,
    val message: String? = null,
    // ---- 登录设备（/api/sessions）----
    val loadingSessions: Boolean = false,
    val sessions: List<SessionInfo> = emptyList(),
    // ---- 两步验证（/api/2fa/*）----
    val loadingTwoFactor: Boolean = false,
    val twoFactorEnabled: Boolean = false,
    /** 非空 = 正在确认设置（展示密钥/otpauth 并等待验证码） */
    val twoFactorSetup: TwoFactorSetup? = null,
    /** 启用成功后一次性展示的恢复码 */
    val recoveryCodes: List<String> = emptyList(),
    // ---- API 令牌（/api/api-tokens）----
    val loadingTokens: Boolean = false,
    val apiTokens: List<ApiTokenInfo> = emptyList(),
    /** 创建成功返回的完整令牌（只显示一次，关闭后丢弃） */
    val createdToken: ApiTokenCreated? = null,
)

/** 账号安全：自助改密、在线登录设备管理、两步验证（TOTP）开关。 */
class SecurityViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(SecurityUiState())
    val state: StateFlow<SecurityUiState> = _state.asStateFlow()

    private val api get() = container.api

    fun consumeMessage() {
        _state.update { it.copy(message = null) }
    }

    fun consumeError() {
        _state.update { it.copy(error = null) }
    }

    fun changePassword(oldPassword: String, newPassword: String) {
        if (_state.value.busy) return
        _state.update { it.copy(busy = true, error = null) }
        viewModelScope.launch {
            try {
                api.changePassword(oldPassword, newPassword)
                _state.update {
                    it.copy(busy = false, message = "密码已修改，其它设备上的会话已下线")
                }
            } catch (e: Exception) {
                _state.update { it.copy(busy = false, error = e.message ?: "修改密码失败") }
            }
        }
    }

    // ---------- 登录设备 ----------

    fun loadSessions() {
        _state.update { it.copy(loadingSessions = true, error = null) }
        viewModelScope.launch {
            try {
                val sessions = api.sessions()
                _state.update { it.copy(loadingSessions = false, sessions = sessions) }
            } catch (e: Exception) {
                _state.update {
                    it.copy(loadingSessions = false, error = e.message ?: "加载登录设备失败")
                }
            }
        }
    }

    fun kickSession(session: SessionInfo) {
        val id = session.id
        if (id.isEmpty()) return
        viewModelScope.launch {
            try {
                api.kickSession(id)
                _state.update {
                    it.copy(
                        sessions = it.sessions.filterNot { s -> s.id == id },
                        message = "已下线该设备",
                    )
                }
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "下线失败") }
            }
        }
    }

    // ---------- API 令牌 ----------

    fun loadApiTokens() {
        _state.update { it.copy(loadingTokens = true, error = null) }
        viewModelScope.launch {
            try {
                val tokens = api.apiTokens()
                _state.update { it.copy(loadingTokens = false, apiTokens = tokens) }
            } catch (e: Exception) {
                _state.update {
                    it.copy(loadingTokens = false, error = e.message ?: "加载 API 令牌失败")
                }
            }
        }
    }

    fun createApiToken(name: String, scope: String, expiresSec: Long) {
        val trimmed = name.trim()
        if (trimmed.isEmpty()) {
            _state.update { it.copy(error = "请输入令牌名称") }
            return
        }
        if (_state.value.loadingTokens) return
        _state.update { it.copy(loadingTokens = true, error = null) }
        viewModelScope.launch {
            try {
                val created = api.createApiToken(trimmed, scope, expiresSec)
                _state.update { it.copy(loadingTokens = false, createdToken = created) }
                loadApiTokens()
            } catch (e: Exception) {
                _state.update { it.copy(loadingTokens = false, error = e.message ?: "创建令牌失败") }
            }
        }
    }

    fun revokeApiToken(token: ApiTokenInfo) {
        viewModelScope.launch {
            try {
                api.revokeApiToken(token.id)
                _state.update {
                    it.copy(
                        apiTokens = it.apiTokens.filterNot { t -> t.id == token.id },
                        message = "已撤销「${token.name}」",
                    )
                }
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "撤销失败") }
            }
        }
    }

    fun consumeCreatedToken() {
        _state.update { it.copy(createdToken = null) }
    }

    // ---------- 两步验证 ----------

    fun loadTwoFactor() {
        _state.update { it.copy(loadingTwoFactor = true, error = null) }
        viewModelScope.launch {
            try {
                val enabled = api.twoFactorStatus()
                _state.update { it.copy(loadingTwoFactor = false, twoFactorEnabled = enabled) }
            } catch (e: Exception) {
                _state.update {
                    it.copy(loadingTwoFactor = false, error = e.message ?: "读取两步验证状态失败")
                }
            }
        }
    }

    fun startTwoFactorSetup() {
        if (_state.value.loadingTwoFactor) return
        _state.update { it.copy(loadingTwoFactor = true, error = null) }
        viewModelScope.launch {
            try {
                val setup = api.twoFactorSetup()
                _state.update {
                    it.copy(
                        loadingTwoFactor = false,
                        twoFactorSetup = setup,
                        recoveryCodes = emptyList(),
                    )
                }
            } catch (e: Exception) {
                _state.update {
                    it.copy(loadingTwoFactor = false, error = e.message ?: "生成两步验证密钥失败")
                }
            }
        }
    }

    fun cancelTwoFactorSetup() {
        _state.update { it.copy(twoFactorSetup = null) }
    }

    fun enableTwoFactor(code: String) {
        if (_state.value.loadingTwoFactor) return
        val trimmed = code.trim()
        if (trimmed.isEmpty()) {
            _state.update { it.copy(error = "请输入验证码") }
            return
        }
        _state.update { it.copy(loadingTwoFactor = true, error = null) }
        viewModelScope.launch {
            try {
                val recovery = api.twoFactorEnable(trimmed)
                _state.update {
                    it.copy(
                        loadingTwoFactor = false,
                        twoFactorEnabled = true,
                        twoFactorSetup = null,
                        recoveryCodes = recovery,
                        message = "两步验证已启用，请保存恢复码",
                    )
                }
            } catch (e: Exception) {
                _state.update {
                    it.copy(loadingTwoFactor = false, error = e.message ?: "启用两步验证失败")
                }
            }
        }
    }

    fun disableTwoFactor(password: String, code: String) {
        if (_state.value.loadingTwoFactor) return
        if (password.isEmpty() || code.trim().isEmpty()) {
            _state.update { it.copy(error = "关闭两步验证需要当前密码与验证码") }
            return
        }
        _state.update { it.copy(loadingTwoFactor = true, error = null) }
        viewModelScope.launch {
            try {
                api.twoFactorDisable(password, code.trim())
                _state.update {
                    it.copy(
                        loadingTwoFactor = false,
                        twoFactorEnabled = false,
                        twoFactorSetup = null,
                        recoveryCodes = emptyList(),
                        message = "两步验证已关闭",
                    )
                }
            } catch (e: Exception) {
                _state.update {
                    it.copy(loadingTwoFactor = false, error = e.message ?: "关闭两步验证失败")
                }
            }
        }
    }

    fun clearRecoveryCodes() {
        _state.update { it.copy(recoveryCodes = emptyList()) }
    }

    companion object {
        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                SecurityViewModel(app.container)
            }
        }
    }
}
