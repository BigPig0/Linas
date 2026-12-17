package com.linas.client.ui.backup

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.BackupHistoryItem
import com.linas.api.BackupTaskItem
import com.linas.api.BackupVerifyStatus
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

data class ServerBackupUiState(
    val loading: Boolean = false,
    val busy: Boolean = false,
    val error: String? = null,
    val message: String? = null,
    val tasks: List<BackupTaskItem> = emptyList(),
    /** 历史记录弹窗（非空 = 打开，值为任务名；"" = 全部任务）。 */
    val historyTask: String? = null,
    val historyLoading: Boolean = false,
    val history: List<BackupHistoryItem> = emptyList(),
    /** 校验结果弹窗（非空 = 打开，值为任务名）。 */
    val verifyTask: String? = null,
    val verifyLoading: Boolean = false,
    val verify: BackupVerifyStatus? = null,
)

/** 服务器备份：查看任务与进度，立即执行/取消/完整校验与历史（普通用户可用的只读/操作子集）。 */
class ServerBackupViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(ServerBackupUiState())
    val state: StateFlow<ServerBackupUiState> = _state.asStateFlow()

    private val api get() = container.api
    private var pollJob: Job? = null

    init {
        refresh()
    }

    fun consumeError() {
        _state.update { it.copy(error = null) }
    }

    fun consumeMessage() {
        _state.update { it.copy(message = null) }
    }

    /** 读取任务列表；有任务运行/校验中时每 2 秒再拉一次（最多 5 分钟）。 */
    fun refresh() {
        pollJob?.cancel()
        pollJob = viewModelScope.launch {
            _state.update { it.copy(loading = true, error = null) }
            for (round in 0 until 150) {
                val tasks = runCatching { api.backupTasks() }.getOrNull()
                if (tasks == null) {
                    _state.update { it.copy(loading = false, error = "加载备份任务失败") }
                    return@launch
                }
                _state.update { it.copy(tasks = tasks, loading = false) }
                val active = tasks.any { it.running || it.verifying }
                if (!active) break
                delay(2000)
            }
        }
    }

    private fun act(action: suspend () -> Unit, done: String? = null) {
        if (_state.value.busy) return
        _state.update { it.copy(busy = true, error = null) }
        viewModelScope.launch {
            try {
                action()
                _state.update {
                    it.copy(busy = false, message = done?.takeIf { msg -> msg.isNotEmpty() })
                }
                refresh()
            } catch (e: Exception) {
                _state.update { it.copy(busy = false, error = e.message ?: "操作失败") }
            }
        }
    }

    fun runTask(task: BackupTaskItem) = act(
        action = { api.runBackup(task.name) },
        done = "已开始备份：${task.name}",
    )

    fun cancelTask(task: BackupTaskItem) = act(
        action = { api.cancelBackup(task.name) },
        done = "已请求取消：${task.name}",
    )

    fun verifyTask(task: BackupTaskItem) = act(
        action = { api.startBackupVerify(task.name) },
        done = "已开始校验：${task.name}",
    )

    fun openHistory(task: BackupTaskItem) {
        val name = task.name
        _state.update {
            it.copy(historyTask = name, historyLoading = true, history = emptyList())
        }
        viewModelScope.launch {
            try {
                val items = api.backupHistory(task = name, limit = 100)
                _state.update { it.copy(history = items, historyLoading = false) }
            } catch (e: Exception) {
                _state.update {
                    it.copy(historyLoading = false, error = e.message ?: "加载备份历史失败")
                }
            }
        }
    }

    fun closeHistory() {
        _state.update { it.copy(historyTask = null, history = emptyList()) }
    }

    fun openVerify(task: BackupTaskItem) {
        _state.update { it.copy(verifyTask = task.name, verify = null, verifyLoading = true) }
        viewModelScope.launch {
            try {
                val info = api.backupVerify(task.name)
                _state.update { it.copy(verify = info, verifyLoading = false) }
            } catch (e: Exception) {
                _state.update {
                    it.copy(verifyLoading = false, error = e.message ?: "读取校验结果失败")
                }
            }
        }
    }

    fun closeVerify() {
        _state.update { it.copy(verifyTask = null, verify = null, verifyLoading = false) }
    }

    companion object {
        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                ServerBackupViewModel(app.container)
            }
        }
    }
}
