package com.linas.client.ui.account

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.MediaConfig
import com.linas.api.ServerHealth
import com.linas.api.SystemInfo
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

data class ServerInfoUiState(
    val loading: Boolean = false,
    val error: String? = null,
    val health: ServerHealth? = null,
    val system: SystemInfo? = null,
    val media: MediaConfig? = null,
)

/** 服务器信息：健康状态（issues/warnings/数据库检查）与基本信息（版本/运行时长/地址）。 */
class ServerInfoViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(ServerInfoUiState())
    val state: StateFlow<ServerInfoUiState> = _state.asStateFlow()

    private val api get() = container.api

    fun consumeError() {
        _state.update { it.copy(error = null) }
    }

    fun load() {
        if (_state.value.loading) return
        _state.update { it.copy(loading = true, error = null) }
        viewModelScope.launch {
            val health = runCatching { api.health() }
            val system = runCatching { api.systemInfo() }
            val media = runCatching { api.mediaConfig() }
            val failure = listOf(health, system)
                .firstOrNull { it.isFailure }?.exceptionOrNull()?.message
            _state.update { current ->
                current.copy(
                    loading = false,
                    health = health.getOrNull() ?: current.health,
                    system = system.getOrNull() ?: current.system,
                    media = media.getOrNull() ?: current.media,
                    error = failure,
                )
            }
        }
    }

    companion object {
        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                ServerInfoViewModel(app.container)
            }
        }
    }
}
