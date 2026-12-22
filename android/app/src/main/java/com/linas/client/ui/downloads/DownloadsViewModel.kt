package com.linas.client.ui.downloads

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.DownloadDetail
import com.linas.api.DownloadRootInfo
import com.linas.api.DownloadTask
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
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock

internal const val DOWNLOAD_PAGE_SIZE = 100

internal fun downloadSortParams(key: String): Pair<String, String> = when (key) {
    "oldest" -> "" to "asc"
    "name" -> "name" to "asc"
    "size" -> "size" to "desc"
    "progress" -> "progress" to "desc"
    "rate" -> "rate" to "desc"
    else -> "" to ""
}

internal fun downloadSortLabel(key: String): String = when (key) {
    "oldest" -> "最早"
    "name" -> "名称"
    "size" -> "大小"
    "progress" -> "进度"
    "rate" -> "速度"
    else -> "最新"
}

/** 新建下载的高级选项（限速在 UI 已转成字节/秒，字符串已去除首尾空白）。 */
internal data class DownloadExtraOptions(
    val sequential: Boolean = false,
    val downloadLimit: Long = 0,
    val uploadLimit: Long = 0,
    val seedAfterComplete: Boolean = false,
    /** null = 沿用全局；0 = 不按该维度限制。 */
    val seedRatioLimit: Double? = null,
    val seedTimeLimit: Int? = null,
    val userAgent: String = "",
    val referer: String = "",
    val sha256: String = "",
)

/** 将 KB/s 输入转成字节/秒；空串按不限（0），非法或溢出返回 null。 */
internal fun kbpsToBytes(text: String): Long? {
    val trimmed = text.trim()
    if (trimmed.isEmpty()) return 0L
    if (!trimmed.all { it in '0'..'9' }) return null
    val kbps = trimmed.toLongOrNull() ?: return null
    if (kbps > Long.MAX_VALUE / 1024) return null
    return kbps * 1024
}

/** 校验 SHA-256：留空表示不校验，非空必须是 64 位十六进制，返回小写形式或 null。 */
internal fun normalizeSha256(text: String): String? {
    val value = text.trim().lowercase()
    if (value.isEmpty()) return ""
    if (value.length != 64 || value.any { it !in '0'..'9' && it !in 'a'..'f' }) return null
    return value
}

/** 解析做种分享率上限：非负小数（0 = 不限）；空串由调用方当作沿用全局；非法返回 null。 */
internal fun parseSeedRatio(text: String): Double? {
    val value = text.trim()
    if (value.isEmpty() || value == "." || value.count { it == '.' } > 1) return null
    if (value.any { it !in '0'..'9' && it != '.' }) return null
    val parsed = value.toDoubleOrNull() ?: return null
    if (!parsed.isFinite() || parsed < 0.0) return null
    return parsed
}

/** 解析做种时长上限（秒）：小时/分钟留空按 0，非法或溢出返回 null；两栏都空由调用方当作沿用全局。 */
internal fun parseSeedTimeLimit(hoursText: String, minutesText: String): Int? {
    val h = hoursText.trim()
    val m = minutesText.trim()
    if (h.any { it !in '0'..'9' } || m.any { it !in '0'..'9' }) return null
    val hours = if (h.isEmpty()) 0L else h.toLongOrNull() ?: return null
    val minutes = if (m.isEmpty()) 0L else m.toLongOrNull() ?: return null
    if (hours > Int.MAX_VALUE / 3600L) return null
    val base = hours * 3600L
    if (minutes > (Int.MAX_VALUE - base) / 60L) return null
    return (base + minutes * 60L).toInt()
}

data class DownloadsUiState(
    val loading: Boolean = true,
    val enabled: Boolean = true,
    val bt: Boolean = false,
    val engineReady: Boolean = true,
    val roots: List<DownloadRootInfo> = emptyList(),
    val tasks: List<DownloadTask> = emptyList(),
    val status: String = "",
    val sort: String = "latest",
    val total: Int = 0,
    val loadingMore: Boolean = false,
    val error: String? = null,
    val message: String? = null,
    /** 详情弹窗对应的任务 id；null 表示弹窗关闭。 */
    val detailId: Long? = null,
    val detail: DownloadDetail? = null,
    val detailLoading: Boolean = false,
)

/**
 * 离线下载（HTTP 直链 / 磁力）。任务进度靠 `/ws` 的 `download.*` 事件实时刷新，
 * WS 不可用时由 3 秒轮询兜底。
 */
class DownloadsViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(DownloadsUiState())
    val state: StateFlow<DownloadsUiState> = _state.asStateFlow()

    private val api get() = container.api
    private var refreshJob: Job? = null
    private var rootsLoaded = false
    private val listMutex = Mutex()

    init {
        reload()
        observeEvents()
        pollActive()
    }

    fun reload() {
        viewModelScope.launch { load(silent = false, reset = true) }
    }

    fun setStatus(status: String) {
        if (_state.value.status == status) return
        requery { it.copy(status = status) }
    }

    fun setSort(sort: String) {
        if (_state.value.sort == sort) return
        requery { it.copy(sort = sort) }
    }

    private fun requery(update: (DownloadsUiState) -> DownloadsUiState) {
        _state.update {
            update(it).copy(
                tasks = emptyList(),
                total = 0,
                loading = true,
                loadingMore = false,
                error = null,
            )
        }
        viewModelScope.launch { load(silent = false, reset = true) }
    }

    fun loadMore() {
        val snapshot = _state.value
        if (snapshot.loading || snapshot.loadingMore || snapshot.tasks.size >= snapshot.total) return
        _state.update { it.copy(loadingMore = true) }
        viewModelScope.launch {
            try {
                listMutex.withLock {
                    val current = _state.value
                    if (current.status != snapshot.status || current.sort != snapshot.sort) {
                        return@withLock
                    }
                    if (current.tasks.size >= current.total) {
                        _state.update { it.copy(loadingMore = false) }
                        return@withLock
                    }
                    val (sort, order) = downloadSortParams(current.sort)
                    val page = api.downloads(
                        offset = current.tasks.size,
                        limit = DOWNLOAD_PAGE_SIZE,
                        status = current.status,
                        sort = sort,
                        order = order,
                    )
                    _state.update { latest ->
                        if (latest.status != current.status || latest.sort != current.sort) {
                            latest
                        } else {
                            val seen = latest.tasks.mapTo(HashSet<Long>()) { it.id }
                            latest.copy(
                                tasks = latest.tasks + page.tasks.filter { it.id !in seen },
                                total = page.total,
                                loadingMore = false,
                                error = null,
                            )
                        }
                    }
                }
            } catch (e: Exception) {
                _state.update {
                    if (it.status != snapshot.status || it.sort != snapshot.sort) it
                    else it.copy(loadingMore = false, error = e.message ?: "加载更多失败")
                }
            }
        }
    }

    fun consumeMessage() {
        _state.update { it.copy(message = null) }
    }

    fun consumeError() {
        _state.update { it.copy(error = null) }
    }

    fun pause(task: DownloadTask) = act("已暂停「${task.name}」") {
        api.downloadAction(task.id, "pause")
    }

    fun resume(task: DownloadTask) = act("已继续「${task.name}」") {
        api.downloadAction(task.id, "resume")
    }

    fun retry(task: DownloadTask) = act("已重新排队「${task.name}」") {
        api.downloadAction(task.id, "retry")
    }

    fun cancel(task: DownloadTask) = act("已取消「${task.name}」") {
        api.downloadAction(task.id, "cancel")
    }

    fun remove(task: DownloadTask, deleteData: Boolean) = act(
        if (deleteData) "已删除任务与文件" else "已删除任务"
    ) {
        api.deleteDownload(task.id, deleteData)
    }

    /** 全部暂停 / 全部继续（服务端只处理对应状态的任务）。 */
    fun pauseAll() = act("已暂停全部活动任务") {
        api.downloadsBatch("pause")
    }

    fun resumeAll() = act("已继续全部任务") {
        api.downloadsBatch("resume")
    }

    /** 清理已完成/已取消/失败的任务；[deleteData] 时连同磁盘文件一起删。 */
    fun clearFinished(deleteData: Boolean) = act(
        if (deleteData) "已清理终态任务与文件" else "已清理终态任务"
    ) {
        api.downloadsBatch("clear", deleteData = deleteData)
    }

    // ---------- 任务详情 ----------

    fun openDetail(task: DownloadTask) {
        _state.update {
            it.copy(detailId = task.id, detail = null, detailLoading = true)
        }
        viewModelScope.launch { loadDetail(task.id, silent = false) }
    }

    fun closeDetail() {
        _state.update { it.copy(detailId = null, detail = null, detailLoading = false) }
    }

    /** 详情弹窗打开期间跟列表一起刷新（进度/速度/peer 会变）。 */
    fun refreshDetail() {
        val id = _state.value.detailId ?: return
        viewModelScope.launch { loadDetail(id, silent = true) }
    }

    /** 单任务限速；入参是字节/秒（0 = 回落到全局）。 */
    fun setLimits(downloadLimit: Long, uploadLimit: Long) {
        val id = _state.value.detailId ?: return
        if (downloadLimit < 0 || uploadLimit < 0) {
            _state.update { it.copy(error = "限速不能为负数") }
            return
        }
        viewModelScope.launch {
            try {
                api.setDownloadLimits(id, downloadLimit, uploadLimit)
                _state.update { it.copy(message = "已更新限速") }
                load(silent = true)
                loadDetail(id, silent = true)
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "保存限速失败") }
            }
        }
    }

    /** BT 文件勾选：服务端只下载选中的索引，切换后重新下载缺失部分。 */
    fun toggleFile(index: Int) {
        val detail = _state.value.detail ?: return
        if (detail.kind != "bt" || detail.files.isEmpty()) return
        val selected = detail.files.filter { it.selected }.map { it.index }.toMutableList()
        if (index in selected) {
            // 至少留一个文件，否则任务没有内容可下
            if (selected.size == 1) {
                _state.update { it.copy(error = "至少要选择一个文件") }
                return
            }
            selected.remove(index)
        } else {
            selected.add(index)
        }
        viewModelScope.launch {
            try {
                api.setDownloadFiles(detail.id, selected.sorted())
                _state.update { it.copy(message = "已更新文件选择") }
                load(silent = true)
                loadDetail(detail.id, silent = true)
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "更新文件选择失败") }
            }
        }
    }

    private suspend fun loadDetail(id: Long, silent: Boolean) {
        if (!silent) _state.update { it.copy(detailLoading = true) }
        try {
            val detail = api.downloadDetail(id)
            _state.update {
                // 请求期间用户已关掉弹窗或换了任务，丢弃这次结果
                if (it.detailId != id) it
                else it.copy(detail = detail, detailLoading = false)
            }
        } catch (e: Exception) {
            _state.update {
                if (it.detailId != id) {
                    it
                } else {
                    it.copy(
                        detailLoading = false,
                        error = if (silent) it.error else e.message ?: "加载任务详情失败",
                    )
                }
            }
        }
    }

    /** [kind] 为 `http` 或 `bt`；创建成功后刷新列表。 */
    fun create(
        kind: String,
        source: String,
        destRoot: String,
        destPath: String,
        paused: Boolean,
        extra: DownloadExtraOptions = DownloadExtraOptions(),
    ) {
        viewModelScope.launch {
            try {
                api.createDownload(
                    kind = kind,
                    source = source.trim(),
                    destRoot = destRoot,
                    destPath = destPath.trim(),
                    paused = paused,
                    sequential = kind == "bt" && extra.sequential,
                    downloadLimit = extra.downloadLimit,
                    uploadLimit = if (kind == "bt") extra.uploadLimit else 0,
                    seedAfterComplete = kind == "bt" && extra.seedAfterComplete,
                    seedRatioLimit = if (kind == "bt") extra.seedRatioLimit else null,
                    seedTimeLimit = if (kind == "bt") extra.seedTimeLimit else null,
                    userAgent = if (kind == "http") extra.userAgent else "",
                    referer = if (kind == "http") extra.referer else "",
                    sha256 = if (kind == "http") extra.sha256 else "",
                )
                _state.update { it.copy(message = "已添加下载任务") }
                load(silent = true)
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "创建任务失败") }
            }
        }
    }

    private suspend fun load(silent: Boolean, reset: Boolean = false) {
        val statusAtStart = _state.value.status
        val sortAtStart = _state.value.sort
        if (!silent) _state.update { it.copy(loading = true, error = null) }
        try {
            val detailId = listMutex.withLock {
                // 目标位置基本不变，只在首次成功拉取后不再重复请求
                if (!rootsLoaded) {
                    val roots = runCatching { api.downloadRoots() }.getOrNull()
                    if (roots != null) {
                        rootsLoaded = true
                        _state.update {
                            it.copy(
                                enabled = roots.enabled,
                                bt = roots.bt,
                                engineReady = roots.engineReady,
                                roots = roots.roots,
                            )
                        }
                    }
                }
                // 服务端未启用时列任务会返回 400，直接停在「未启用」提示上
                if (!_state.value.enabled) {
                    _state.update { it.copy(loading = false, tasks = emptyList(), total = 0) }
                    return@withLock null
                }
                val current = _state.value
                val status = current.status
                val sortKey = current.sort
                val (sort, order) = downloadSortParams(sortKey)
                val limit = if (reset) {
                    DOWNLOAD_PAGE_SIZE
                } else {
                    current.tasks.size.coerceIn(DOWNLOAD_PAGE_SIZE, 500)
                }
                val page = api.downloads(
                    offset = 0,
                    limit = limit,
                    status = status,
                    sort = sort,
                    order = order,
                )
                // 请求期间筛选/排序已变化，丢弃旧结果
                if (_state.value.status != status || _state.value.sort != sortKey) {
                    return@withLock null
                }
                _state.update {
                    if (it.status != status || it.sort != sortKey) {
                        it
                    } else {
                        it.copy(
                            loading = false,
                            enabled = page.enabled,
                            bt = page.bt,
                            engineReady = page.engineReady,
                            tasks = page.tasks,
                            total = page.total,
                            error = null,
                        )
                    }
                }
                _state.value.detailId
            }
            // 详情弹窗开着时同步刷新，避免看到的进度停在打开那一刻
            detailId?.let { loadDetail(it, silent = true) }
        } catch (e: Exception) {
            _state.update {
                if (it.status != statusAtStart || it.sort != sortAtStart) {
                    it
                } else {
                    it.copy(
                        loading = false,
                        error = if (silent) it.error else e.message ?: "加载失败",
                    )
                }
            }
        }
    }

    private fun observeEvents() {
        viewModelScope.launch {
            container.events
                .filter { it.topic.startsWith("download.") }
                .collect { event ->
                    when (event.topic) {
                        "download.done" -> {
                            val name = event.string("name").orEmpty()
                            _state.update {
                                it.copy(
                                    message = if (name.isEmpty()) "下载完成" else "下载完成：$name",
                                )
                            }
                        }
                        "download.error" -> {
                            val name = event.string("name").orEmpty()
                            val reason = event.string("error").orEmpty()
                            val prefix = if (name.isEmpty()) "下载失败" else "「$name」下载失败"
                            val suffix = if (reason.isEmpty()) "" else "：$reason"
                            _state.update { it.copy(error = prefix + suffix) }
                        }
                    }
                    refreshSoon()
                }
        }
    }

    private fun pollActive() {
        viewModelScope.launch {
            while (true) {
                delay(3_000)
                if (_state.value.tasks.any { it.active }) load(silent = true)
            }
        }
    }

    /** 合并同一批事件：300ms 内的多次通知只刷新一次。 */
    private fun refreshSoon() {
        if (refreshJob?.isActive == true) return
        refreshJob = viewModelScope.launch {
            delay(300)
            load(silent = true)
        }
    }

    private fun act(message: String, block: suspend () -> Unit) {
        viewModelScope.launch {
            try {
                block()
                _state.update { it.copy(message = message) }
                load(silent = true)
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "操作失败") }
            }
        }
    }

    companion object {
        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                DownloadsViewModel(app.container)
            }
        }
    }
}
