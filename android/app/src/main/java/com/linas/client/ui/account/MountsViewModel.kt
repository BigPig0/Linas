package com.linas.client.ui.account

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.MountBody
import com.linas.api.MountEntry
import com.linas.api.MountTestResult
import com.linas.api.MountTokenResult
import com.linas.api.QuarkAgentPollResult
import com.linas.api.QuarkAgentStartResult
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

/** 连接测试结束后的结果（与挂载名称一起展示）。 */
data class MountTestUi(val name: String, val result: MountTestResult)

data class MountsUiState(
    val loading: Boolean = false,
    val saving: Boolean = false,
    val error: String? = null,
    val message: String? = null,
    val mounts: List<MountEntry> = emptyList(),
    /** 非空 = 正在测试该挂载连接。 */
    val testingName: String? = null,
    val testResult: MountTestUi? = null,
)

/** 挂载点管理：列出自己的网盘挂载，新增/编辑/删除与连接测试。 */
class MountsViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(MountsUiState())
    val state: StateFlow<MountsUiState> = _state.asStateFlow()

    private val api get() = container.api

    init {
        load()
    }

    fun consumeError() {
        _state.update { it.copy(error = null) }
    }

    fun consumeMessage() {
        _state.update { it.copy(message = null) }
    }

    fun clearTest() {
        _state.update { it.copy(testResult = null) }
    }

    fun load() {
        _state.update { it.copy(loading = true, error = null) }
        viewModelScope.launch {
            try {
                val list = api.mounts()
                _state.update { it.copy(mounts = list, loading = false) }
            } catch (e: Exception) {
                _state.update { it.copy(loading = false, error = e.message ?: "加载挂载点失败") }
            }
        }
    }

    /** 用授权码换取刷新/访问令牌（阿里云盘/百度网盘/夸克；[form] 为弹窗当前字段值）。 */
    suspend fun exchangeToken(
        driver: String,
        form: Map<String, String>,
        code: String,
    ): MountTokenResult {
        val authCode = code.trim()
        return when (driver) {
            "aliyun" -> {
                val clientId = form["clientId"].orEmpty().trim()
                val secret = form["clientSecret"].orEmpty().trim()
                val redirect = form["redirectUri"].orEmpty().trim()
                require(
                    clientId.isNotEmpty() && secret.isNotEmpty() &&
                        redirect.isNotEmpty() && authCode.isNotEmpty()
                ) { "需先填 client_id、client_secret、回调地址和授权码" }
                api.mountAliyunToken(clientId, secret, authCode, redirect)
            }
            "baidu" -> {
                val appKey = form["clientId"].orEmpty().trim()
                val secret = form["clientSecret"].orEmpty().trim()
                require(
                    appKey.isNotEmpty() && secret.isNotEmpty() && authCode.isNotEmpty()
                ) { "需先填 AppKey、SecretKey 和授权码" }
                api.mountBaiduToken(appKey, secret, authCode)
            }
            "quark" -> {
                val appId = form["appId"].orEmpty().trim()
                val signKey = form["signKey"].orEmpty().trim()
                require(
                    appId.isNotEmpty() && signKey.isNotEmpty() && authCode.isNotEmpty()
                ) { "需先填 AppID、SignKey 和授权码" }
                api.mountQuarkToken(appId, signKey, authCode, form["redirectUri"].orEmpty().trim())
            }
            else -> throw IllegalArgumentException("该驱动不支持授权码换取令牌")
        }
    }

    suspend fun startQuarkAgent(): QuarkAgentStartResult = api.mountQuarkAgentStart()

    suspend fun pollQuarkAgent(session: String): QuarkAgentPollResult =
        api.mountQuarkAgentPoll(session)

    /** 新增或修改（[MountBody.id] 为 0 = 新增）；成功后回调关闭编辑弹窗并刷新列表。 */
    fun saveMount(body: MountBody, onSaved: () -> Unit) {
        if (_state.value.saving) return
        _state.update { it.copy(saving = true, error = null) }
        viewModelScope.launch {
            try {
                if (body.id == 0) api.createMount(body) else api.updateMount(body)
                _state.update {
                    it.copy(saving = false, message = "已保存挂载：${body.name}")
                }
                onSaved()
                load()
            } catch (e: Exception) {
                _state.update { it.copy(saving = false, error = e.message ?: "保存挂载失败") }
            }
        }
    }

    fun deleteMount(mount: MountEntry) {
        if (_state.value.saving) return
        _state.update { it.copy(saving = true, error = null) }
        viewModelScope.launch {
            try {
                api.deleteMount(mount.id)
                _state.update {
                    it.copy(
                        saving = false,
                        mounts = it.mounts.filterNot { item -> item.id == mount.id },
                        message = "已删除挂载：${mount.name}",
                    )
                }
                load()
            } catch (e: Exception) {
                _state.update { it.copy(saving = false, error = e.message ?: "删除挂载失败") }
            }
        }
    }

    fun testMount(mount: MountEntry) {
        if (_state.value.testingName != null) return
        _state.update { it.copy(testingName = mount.name, error = null) }
        viewModelScope.launch {
            try {
                val result = api.testMount(mount.id)
                _state.update {
                    it.copy(
                        testingName = null,
                        testResult = MountTestUi(mount.name, result),
                    )
                }
            } catch (e: Exception) {
                _state.update {
                    it.copy(testingName = null, error = e.message ?: "连接测试失败")
                }
            }
        }
    }

    companion object {
        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                MountsViewModel(app.container)
            }
        }
    }
}
