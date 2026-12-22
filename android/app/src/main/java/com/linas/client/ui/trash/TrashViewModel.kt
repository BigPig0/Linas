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
    val selecting: Boolean = false,
    /** 已选条目 key（`share/id`，同一批次 id 在不同根下可能重复）。 */
    val selected: Set<String> = emptySet(),
)

/** 回收站条目的唯一 key。 */
fun trashKey(entry: TrashEntry): String = "${entry.share}/${entry.id}"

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

    fun startSelecting() {
        _state.update { it.copy(selecting = true, selected = emptySet()) }
    }

    fun exitSelecting() {
        _state.update { it.copy(selecting = false, selected = emptySet()) }
    }

    fun toggleSelected(entry: TrashEntry) {
        val key = trashKey(entry)
        _state.update {
            val next = if (key in it.selected) it.selected - key else it.selected + key
            it.copy(selected = next)
        }
    }

    /** 全选/取消全选可操作条目 [keys]。 */
    fun selectAll(keys: Collection<String>) {
        _state.update { state ->
            val all = keys.toSet()
            val next = if (all.isNotEmpty() && state.selected.containsAll(all)) {
                emptySet()
            } else {
                all
            }
            state.copy(selected = next)
        }
    }

    /** 多选批量还原；逐项调用，汇总成功/失败数量。 */
    fun restoreSelected(entries: List<TrashEntry>) {
        if (entries.isEmpty()) return
        viewModelScope.launch {
            var failed = 0
            var firstError: String? = null
            for (entry in entries) {
                try {
                    api.restoreTrash(entry.share, entry.id)
                } catch (e: Exception) {
                    failed++
                    if (firstError == null) firstError = e.message
                }
            }
            val done = entries.size - failed
            load()
            _state.update {
                it.copy(
                    selecting = false,
                    selected = emptySet(),
                    message = if (failed == 0) "已还原 $done 项" else "已还原 $done 项，$failed 项失败",
                    error = firstError,
                )
            }
        }
    }

    /** 多选批量彻底删除；逐项调用，汇总成功/失败数量。 */
    fun purgeSelected(entries: List<TrashEntry>) {
        if (entries.isEmpty()) return
        viewModelScope.launch {
            var failed = 0
            var firstError: String? = null
            for (entry in entries) {
                try {
                    api.purgeTrash(entry.share, entry.id)
                } catch (e: Exception) {
                    failed++
                    if (firstError == null) firstError = e.message
                }
            }
            val done = entries.size - failed
            load()
            _state.update {
                it.copy(
                    selecting = false,
                    selected = emptySet(),
                    message = if (failed == 0) "已彻底删除 $done 项" else "已删除 $done 项，$failed 项失败",
                    error = firstError,
                )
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
