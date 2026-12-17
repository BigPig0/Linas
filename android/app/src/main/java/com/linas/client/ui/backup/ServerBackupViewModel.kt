package com.linas.client.ui.backup

import android.app.Application
import android.app.DownloadManager
import android.net.Uri
import android.os.Environment
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.BackupBrowseResult
import com.linas.api.BackupHistoryItem
import com.linas.api.BackupTaskItem
import com.linas.api.BackupVerifyStatus
import com.linas.api.FileEntry
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.filter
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
    val verifyHistory: List<BackupVerifyStatus> = emptyList(),
    val verifyHistoryLoading: Boolean = false,
    // ---- 备份内容浏览 / 恢复 / 下载 ----
    /** 非空 = 正在浏览该任务的备份内容（覆盖任务列表页）。 */
    val browseTask: BackupTaskItem? = null,
    val browseVersion: String = "",
    val browsePath: String = "",
    val browseTargetIndex: Int = 0,
    val browse: BackupBrowseResult? = null,
    val browseLoading: Boolean = false,
)

/** 服务器备份：查看任务与进度，立即执行/取消/完整校验、历史与浏览/恢复/下载。 */
class ServerBackupViewModel(
    application: Application,
    private val container: AppContainer,
) : AndroidViewModel(application) {
    private val _state = MutableStateFlow(ServerBackupUiState())
    val state: StateFlow<ServerBackupUiState> = _state.asStateFlow()

    private val api get() = container.api
    private var pollJob: Job? = null

    init {
        refresh()
        observeRestoreEvents()
        observeBackupEvents()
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
        _state.update {
            it.copy(
                verifyTask = task.name,
                verify = null,
                verifyLoading = true,
                verifyHistory = emptyList(),
                verifyHistoryLoading = true,
            )
        }
        viewModelScope.launch {
            try {
                val info = api.backupVerify(task.name)
                _state.update { it.copy(verify = info, verifyLoading = false) }
            } catch (e: Exception) {
                _state.update {
                    it.copy(verifyLoading = false, error = e.message ?: "读取校验结果失败")
                }
            }
            val history = runCatching { api.backupVerifyHistory(task.name, limit = 30) }
            _state.update {
                it.copy(
                    verifyHistory = history.getOrDefault(emptyList()),
                    verifyHistoryLoading = false,
                )
            }
        }
    }

    fun closeVerify() {
        _state.update {
            it.copy(
                verifyTask = null,
                verify = null,
                verifyLoading = false,
                verifyHistory = emptyList(),
                verifyHistoryLoading = false,
            )
        }
    }

    // ---------- 备份内容浏览 / 恢复 / 下载 ----------

    fun openBrowse(task: BackupTaskItem) {
        _state.update {
            it.copy(
                browseTask = task,
                browseVersion = "",
                browsePath = "",
                browseTargetIndex = 0,
                browse = null,
                browseLoading = true,
            )
        }
        loadBrowse()
    }

    fun closeBrowse() {
        _state.update {
            it.copy(
                browseTask = null,
                browseVersion = "",
                browsePath = "",
                browseTargetIndex = 0,
                browse = null,
                browseLoading = false,
            )
        }
    }

    fun browseUp() {
        val path = _state.value.browsePath
        if (path.isEmpty()) {
            closeBrowse()
            return
        }
        val parent = if (path.contains('/')) path.substringBeforeLast('/') else ""
        _state.update { it.copy(browsePath = parent) }
        loadBrowse()
    }

    fun browseOpenDir(entry: FileEntry) {
        if (!entry.isDir) return
        val current = _state.value.browsePath
        _state.update {
            it.copy(browsePath = if (current.isEmpty()) entry.name else "$current/${entry.name}")
        }
        loadBrowse()
    }

    fun browseSelectVersion(version: String) {
        if (_state.value.browseVersion == version) return
        _state.update { it.copy(browseVersion = version, browsePath = "") }
        loadBrowse()
    }

    fun reloadBrowse() = loadBrowse()

    private fun loadBrowse() {
        val current = _state.value
        val task = current.browseTask ?: return
        _state.update { it.copy(browseLoading = true, error = null) }
        viewModelScope.launch {
            try {
                var result = api.backupBrowse(
                    task = task.name,
                    version = current.browseVersion,
                    path = current.browsePath,
                    targetIndex = current.browseTargetIndex,
                )
                // 版本化任务未指定版本时服务端先返回 versions；自动选最新版本重查
                if (result.needsVersion && current.browseVersion.isEmpty() &&
                    result.versions.isNotEmpty()
                ) {
                    val version = result.versions.first()
                    result = api.backupBrowse(
                        task = task.name,
                        version = version,
                        path = current.browsePath,
                        targetIndex = current.browseTargetIndex,
                    )
                    _state.update { it.copy(browseVersion = version) }
                }
                val latest = _state.value
                if (latest.browseTask?.name != task.name) return@launch
                _state.update { it.copy(browse = result, browseLoading = false) }
            } catch (e: Exception) {
                _state.update {
                    it.copy(browseLoading = false, error = e.message ?: "读取备份内容失败")
                }
            }
        }
    }

    /** 从备份恢复（[paths] 为空列表 = 整个备份）。 */
    fun restore(
        paths: List<String>,
        target: String,
        overwrite: Boolean,
        onDone: () -> Unit,
    ) {
        val current = _state.value
        val task = current.browseTask ?: return
        val clean = target.trim()
        if (clean.isEmpty() || current.busy) return
        _state.update { it.copy(busy = true, error = null) }
        viewModelScope.launch {
            try {
                api.backupRestore(
                    task = task.name,
                    version = current.browseVersion,
                    paths = paths,
                    target = clean,
                    overwrite = overwrite,
                    targetIndex = current.browseTargetIndex,
                )
                _state.update { it.copy(busy = false, message = "已开始恢复（后台执行）") }
                onDone()
            } catch (e: Exception) {
                _state.update { it.copy(busy = false, error = e.message ?: "启动恢复失败") }
            }
        }
    }

    /** 下载备份里的单个文件到系统「下载」目录。 */
    fun downloadFile(entry: FileEntry) {
        val current = _state.value
        val task = current.browseTask ?: return
        val token = container.tokens.token
        if (token.isNullOrEmpty()) {
            _state.update { it.copy(error = "登录已失效，请重新登录") }
            return
        }
        val manager = getApplication<Application>().getSystemService(DownloadManager::class.java)
        if (manager == null) {
            _state.update { it.copy(error = "系统下载服务不可用") }
            return
        }
        val path = if (current.browsePath.isEmpty()) {
            entry.name
        } else {
            "${current.browsePath}/${entry.name}"
        }
        val url = api.backupDownloadUrl(
            task = task.name,
            version = current.browseVersion,
            path = path,
            targetIndex = current.browseTargetIndex,
        )
        val request = DownloadManager.Request(Uri.parse(url))
            .addRequestHeader("Authorization", "Bearer $token")
            .setTitle(entry.name)
            .setNotificationVisibility(DownloadManager.Request.VISIBILITY_VISIBLE_NOTIFY_COMPLETED)
            .setDestinationInExternalPublicDir(Environment.DIRECTORY_DOWNLOADS, entry.name)
        manager.enqueue(request)
        _state.update { it.copy(message = "已开始下载 ${entry.name}") }
    }

    private fun observeRestoreEvents() {
        viewModelScope.launch {
            container.events
                .filter { it.topic == "backup.restore" }
                .collect { event ->
                    val state = event.string("state").orEmpty()
                    val task = event.string("task").orEmpty()
                    val restored = event.long("restored") ?: 0
                    val skipped = event.long("skipped") ?: 0
                    val failed = event.long("failed") ?: 0
                    val summary = "恢复 $restored · 跳过 $skipped" +
                        if (failed > 0) " · 失败 $failed" else ""
                    _state.update { current ->
                        if (state == "done") {
                            current.copy(message = "备份恢复完成（$task）：$summary")
                        } else {
                            current.copy(error = "备份恢复失败（$task）：$summary")
                        }
                    }
                }
        }
    }

    /** 订阅 `backup.task`（执行/取消完成）与 `backup.verify`（校验进度与结果）。 */
    private fun observeBackupEvents() {
        viewModelScope.launch {
            container.events
                .filter { it.topic == "backup.task" || it.topic == "backup.verify" }
                .collect { event ->
                    if (event.topic == "backup.verify") {
                        applyVerifyEvent(event)
                        return@collect
                    }
                    val state = event.string("state").orEmpty()
                    val name = event.string("task").orEmpty()
                    when (state) {
                        "start", "retry" -> {
                            _state.update { current ->
                                current.copy(
                                    tasks = current.tasks.map { task ->
                                        if (task.name == name) task.copy(running = true)
                                        else task
                                    },
                                )
                            }
                            refresh()
                        }
                        "done" -> {
                            val copied = event.long("copied") ?: 0
                            val deleted = event.long("deleted") ?: 0
                            _state.update {
                                it.copy(
                                    message = "备份完成：$name（复制 $copied · 删除 $deleted）",
                                )
                            }
                            refresh()
                        }
                        "cancelled" -> {
                            _state.update { it.copy(message = "备份已取消：$name") }
                            refresh()
                        }
                        "error" -> {
                            val detail = event.string("error").orEmpty()
                            _state.update {
                                it.copy(
                                    error = "备份失败：$name" +
                                        if (detail.isNotEmpty()) "（$detail）" else "",
                                )
                            }
                            refresh()
                        }
                    }
                }
        }
    }

    private fun applyVerifyEvent(event: com.linas.api.WsEvent) {
        val state = event.string("state").orEmpty()
        val name = event.string("task").orEmpty()
        if (name.isEmpty()) return
        val current = _state.value
        if (current.verifyTask != name) return
        val base = current.verify?.takeIf { it.task == name }
            ?: BackupVerifyStatus(task = name, found = true)
        val running = if (state == "done" || state == "error") {
            false
        } else {
            event.bool("running") ?: true
        }
        val updated = base.copy(
            task = name,
            found = true,
            running = running,
            okAll = if (state == "done") true else if (state == "error") false else base.okAll,
            total = event.long("total") ?: base.total,
            checked = event.long("checked") ?: base.checked,
            ok = event.long("ok") ?: base.ok,
            mismatch = event.long("mismatch") ?: base.mismatch,
            missing = event.long("missing") ?: base.missing,
            sizeMismatch = event.long("sizeMismatch") ?: base.sizeMismatch,
            noDigest = event.long("noDigest") ?: base.noDigest,
            unreadable = event.long("unreadable") ?: base.unreadable,
            extra = event.long("extra") ?: base.extra,
            badBlocks = event.long("badBlocks") ?: base.badBlocks,
            blockChecked = event.long("blockChecked") ?: base.blockChecked,
            blockNoDigest = event.long("blockNoDigest") ?: base.blockNoDigest,
            blockSize = event.long("blockSize") ?: base.blockSize,
            bytes = event.long("bytes") ?: base.bytes,
            durationMs = event.long("durationMs") ?: base.durationMs,
            error = event.string("error") ?: base.error,
        )
        val finished = if (state == "done" || state == "error") {
            System.currentTimeMillis() / 1000
        } else {
            updated.finished
        }
        _state.update {
            it.copy(
                verify = updated.copy(finished = finished),
                verifyLoading = false,
            )
        }
        if (state == "done" || state == "error") {
            refresh()
            viewModelScope.launch {
                val history = runCatching { api.backupVerifyHistory(name, limit = 30) }
                _state.update { latest ->
                    if (latest.verifyTask != name) latest
                    else latest.copy(
                        verifyHistory = history.getOrDefault(latest.verifyHistory),
                        verifyHistoryLoading = false,
                    )
                }
            }
        }
    }

    companion object {
        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                ServerBackupViewModel(app, app.container)
            }
        }
    }
}
