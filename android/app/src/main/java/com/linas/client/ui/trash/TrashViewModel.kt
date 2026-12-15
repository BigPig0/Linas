package com.linas.client.ui.trash

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.TrashEntry
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

data class TrashUiState(
    val loading: Boolean = true,
    val enabled: Boolean = true,
    val entries: List<TrashEntry> = emptyList(),
    val error: String? = null,
    val message: String? = null,
)

/**
 * 回收站：条目来自 `GET /api/trash/all`（网盘 + 可读共享，时间倒序）。
 * 还原/彻底删除都要带 `share` 与批次 `id`，所以列表里保留服务端返回的 `share`。
 */
class TrashViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(TrashUiState())
    val state: StateFlow<TrashUiState> = _state.asStateFlow()

    private val api get() = container.api

    init {
        load()
    }

    fun load() {
        _state.update { it.copy(loading = true, error = null) }
        viewModelScope.launch {
            try {
                val body = api.trashAll()
                _state.update {
                    it.copy(loading = false, enabled = body.enabled, entries = body.entries)
                }
            } catch (e: Exception) {
                _state.update { it.copy(loading = false, error = e.message ?: "加载失败") }
            }
        }
    }

    fun restore(entry: TrashEntry) {
        viewModelScope.launch {
            try {
                api.restoreTrash(entry.share, entry.id)
                _state.update { it.copy(message = "已还原：${entry.path.ifEmpty { "/" }}") }
                load()
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "还原失败") }
            }
        }
    }

    fun purge(entry: TrashEntry) {
        viewModelScope.launch {
            try {
                api.purgeTrash(entry.share, entry.id)
                _state.update { it.copy(message = "已彻底删除") }
                load()
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "删除失败") }
            }
        }
    }

    /** 清空一个根（同一个 [share] 下的所有批次）。 */
    fun clear(share: String) {
        viewModelScope.launch {
            try {
                api.purgeTrash(share, "")
                _state.update { it.copy(message = "已清空回收站") }
                load()
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "清空失败") }
            }
        }
    }

    fun consumeMessage() {
        _state.update { it.copy(message = null) }
    }

    fun consumeError() {
        _state.update { it.copy(error = null) }
    }

    companion object {
        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                TrashViewModel(app.container)
            }
        }
    }
}
