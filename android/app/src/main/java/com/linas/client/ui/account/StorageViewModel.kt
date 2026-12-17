package com.linas.client.ui.account

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.DiskInfo
import com.linas.api.RaidStatus
import com.linas.api.SmartInfo
import com.linas.api.StorageHealth
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

data class StorageUiState(
    val loading: Boolean = false,
    val error: String? = null,
    val disks: List<DiskInfo> = emptyList(),
    val health: List<StorageHealth> = emptyList(),
    val raid: RaidStatus? = null,
    val smart: SmartInfo? = null,
    val smartLoading: Boolean = false,
    val smartError: String? = null,
)

/** 存储与磁盘：容量、SMART 健康（按需明细）与 RAID 只读状态。 */
class StorageViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(StorageUiState())
    val state: StateFlow<StorageUiState> = _state.asStateFlow()

    private val api get() = container.api

    fun consumeError() {
        _state.update { it.copy(error = null) }
    }

    fun load() {
        if (_state.value.loading) return
        _state.update { it.copy(loading = true, error = null) }
        viewModelScope.launch {
            val disks = runCatching { api.disks() }
            val health = runCatching { api.storageHealth() }
            val raid = runCatching { api.raidStatus() }
            val failure = listOf(disks, health, raid)
                .firstOrNull { it.isFailure }?.exceptionOrNull()?.message
            _state.update { current ->
                current.copy(
                    loading = false,
                    disks = disks.getOrElse { current.disks },
                    health = health.getOrElse { current.health },
                    raid = raid.getOrNull() ?: current.raid,
                    error = failure,
                )
            }
        }
    }

    /** 打开 SMART 明细弹窗：按需向服务端采样单盘信息。 */
    fun loadSmart(device: String) {
        _state.update { it.copy(smart = null, smartLoading = true, smartError = null) }
        viewModelScope.launch {
            try {
                val info = api.storageSmart(device)
                _state.update { it.copy(smart = info, smartLoading = false) }
            } catch (e: Exception) {
                _state.update {
                    it.copy(smartLoading = false, smartError = e.message ?: "读取 SMART 失败")
                }
            }
        }
    }

    fun closeSmart() {
        _state.update { it.copy(smart = null, smartLoading = false, smartError = null) }
    }

    companion object {
        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                StorageViewModel(app.container)
            }
        }
    }
}
