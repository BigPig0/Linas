package com.linas.client.ui.files

import android.app.Application
import android.app.DownloadManager
import android.content.Intent
import android.net.Uri
import android.os.Environment
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.ApiException
import com.linas.api.FavoriteTag
import com.linas.api.FileEntry
import com.linas.api.FileEntryDetail
import com.linas.api.FileFavorite
import com.linas.api.FileRoot
import com.linas.api.FileSearchHit
import com.linas.api.FileVersionList
import com.linas.api.FsChange
import com.linas.api.FsStats
import com.linas.api.FsPaths
import com.linas.api.MountSaveJob
import com.linas.api.MountTask
import com.linas.api.ShareLinkCreated
import com.linas.api.UploadComplete
import com.linas.api.UploadResume
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import com.linas.client.ui.common.readPickedFile
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.filter
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import java.io.FileNotFoundException
import java.io.IOException
import java.io.InputStream

data class FilesUiState(
    val loadingRoots: Boolean = true,
    val roots: List<FileRoot> = emptyList(),
    /** null = 停留在「位置」列表。 */
    val root: FileRoot? = null,
    val path: String = "",
    val entries: List<FileEntry> = emptyList(),
    val writable: Boolean = false,
    val loading: Boolean = false,
    /** 分块上传进行中（大于阈值的新文件才走分块）。 */
    val uploading: Boolean = false,
    val uploadName: String = "",
    val uploadDone: Long = 0,
    val uploadTotal: Long = 0,
    /** 本机未完成的分块上传（可跨进程继续）。 */
    val pendingUpload: PendingUpload? = null,
    val message: String? = null,
    val error: String? = null,
    /** 非空时弹「分享链接已创建」（含口令/有效期）。 */
    val shareLink: ShareLinkCreated? = null,
    // ---- 文件搜索（仅本人网盘 /api/files/search?share=@private）----
    val searchActive: Boolean = false,
    val searchQuery: String = "",
    /** 发起搜索时的网盘目录前缀（空 = 整个网盘）。 */
    val searchPath: String = "",
    val searching: Boolean = false,
    /** 搜索结果分页加载中（仅网盘搜索；挂载点搜索一次返回）。 */
    val searchLoadingMore: Boolean = false,
    val searchHits: List<FileSearchHit> = emptyList(),
    val searchTotal: Long = 0,
    // ---- 文件收藏（统一收藏 kind=file）----
    val favoritesMode: Boolean = false,
    val favorites: List<FileFavorite> = emptyList(),
    val favoriteTags: List<FavoriteTag> = emptyList(),
    /** 收藏标签过滤：null = 全部，`-` = 仅「默认」。 */
    val favoriteTag: String? = null,
    val loadingFavorites: Boolean = false,
    /** 目录排序：name / mtime / size（目录永远在前）。 */
    val sortKey: String = "name",
    val sortDesc: Boolean = false,
    // ---- 目录多选（批量删除）----
    val selectionMode: Boolean = false,
    /** 已选中的文件名（同一目录内唯一）。 */
    val selected: Set<String> = emptySet(),
)

class FilesViewModel(
    application: Application,
    private val container: AppContainer,
) : AndroidViewModel(application) {
    private val uploadStore = UploadSessionStore(application)
    private val _state = MutableStateFlow(
        FilesUiState(pendingUpload = uploadStore.load())
    )
    val state: StateFlow<FilesUiState> = _state.asStateFlow()

    private val api get() = container.api

    init {
        loadRoots()
        observeFsChanges()
    }

    fun loadRoots() {
        _state.update { it.copy(loadingRoots = true, error = null) }
        run {
            val roots = api.roots()
            _state.update {
                it.copy(loadingRoots = false, roots = roots, root = null, path = "", entries = emptyList())
            }
        }
    }

    fun openRoot(root: FileRoot) = load(root, "")

    fun openDir(entry: FileEntry) {
        if (!entry.isDir) return
        val current = _state.value
        val root = current.root ?: return
        load(root, FsPaths.child(current.path, entry.name))
    }

    fun up() {
        val current = _state.value
        val root = current.root ?: return
        if (current.path.isEmpty()) {
            closeRoot()
        } else {
            load(root, FsPaths.parent(current.path))
        }
    }

    fun closeRoot() {
        _state.update { it.copy(root = null, path = "", entries = emptyList(), loading = false) }
    }

    fun refresh() {
        val current = _state.value
        val root = current.root
        if (root == null) {
            loadRoots()
        } else {
            load(root, current.path)
        }
    }

    fun mkdir(name: String) {
        val current = _state.value
        val root = current.root ?: return
        val target = name.trim()
        if (target.isEmpty()) return
        run {
            api.mkdir(root, FsPaths.child(current.path, target))
            _state.update { it.copy(message = "已创建「$target」") }
            refresh()
        }
    }

    fun rename(entry: FileEntry, newName: String) {
        val current = _state.value
        val root = current.root ?: return
        val target = newName.trim()
        if (target.isEmpty() || target == entry.name) return
        run {
            api.rename(root, FsPaths.child(current.path, entry.name), target)
            _state.update { it.copy(message = "已重命名为「$target」") }
            refresh()
        }
    }

    /** 单条目属性（文件或挂载目录；弹窗内调用，不改动列表状态）。 */
    suspend fun entryDetail(entry: FileEntry): FileEntryDetail {
        val current = _state.value
        val root = current.root ?: throw IllegalStateException("位置已关闭")
        return api.entryDetail(root, FsPaths.child(current.path, entry.name))
    }

    /** 目录属性：递归统计（弹窗内调用，不改动列表状态）。 */
    suspend fun fileStats(entry: FileEntry): FsStats {
        val current = _state.value
        val root = current.root ?: throw IllegalStateException("位置已关闭")
        return api.fileStats(root, FsPaths.child(current.path, entry.name))
    }

    /** 目录最近变更。 */
    suspend fun fileActivity(entry: FileEntry): List<FsChange> {
        val current = _state.value
        val root = current.root ?: throw IllegalStateException("位置已关闭")
        return api.fileActivity(root, FsPaths.child(current.path, entry.name), limit = 30)
    }

    // ---------- 目录多选 ----------

    /** 进入多选；[entry] 不为空时顺带勾上它。 */
    fun startSelection(entry: FileEntry? = null) {
        _state.update {
            it.copy(
                selectionMode = true,
                selected = if (entry != null) it.selected + entry.name else it.selected,
            )
        }
    }

    fun exitSelection() {
        _state.update { it.copy(selectionMode = false, selected = emptySet()) }
    }

    fun toggleSelected(name: String) {
        _state.update {
            val next = if (name in it.selected) it.selected - name else it.selected + name
            it.copy(selectionMode = true, selected = next)
        }
    }

    fun selectAll() {
        _state.update { it.copy(selected = it.entries.map { entry -> entry.name }.toSet()) }
    }

    fun clearSelected() {
        _state.update { it.copy(selected = emptySet()) }
    }

    /** 逐个删除选中项（服务端只提供单文件删除）；结束后退出多选并刷新。 */
    fun deleteSelected() {
        val current = _state.value
        val root = current.root ?: return
        val targets = current.entries.filter { it.name in current.selected }
        if (targets.isEmpty()) {
            exitSelection()
            return
        }
        viewModelScope.launch {
            var failed = 0
            var firstError: String? = null
            for (entry in targets) {
                try {
                    api.delete(root, FsPaths.child(current.path, entry.name))
                } catch (e: Exception) {
                    failed++
                    if (firstError == null) firstError = e.message
                }
            }
            val done = targets.size - failed
            _state.update {
                it.copy(
                    selectionMode = false,
                    selected = emptySet(),
                    message = if (failed == 0) {
                        "已删除 $done 项"
                    } else {
                        "已删除 $done 项，$failed 项失败"
                    },
                    error = firstError,
                )
            }
            refresh()
        }
    }

    /** 目录选择器用：只列子目录，不影响当前浏览状态。 */
    suspend fun listDirs(root: FileRoot, path: String): List<FileEntry> =
        api.list(root, path).entries
            .filter { it.isDir }
            .sortedBy { it.name.lowercase() }

    /** 移动到 [targetDir]（同一位置内改名请用 [rename]）。 */
    fun move(entry: FileEntry, targetDir: String) {
        val current = _state.value
        val root = current.root ?: return
        if (root.isMount) {
            _state.update { it.copy(error = "挂载点不支持移动") }
            return
        }
        val from = FsPaths.child(current.path, entry.name)
        val to = FsPaths.child(targetDir, entry.name)
        if (from == to) {
            _state.update { it.copy(message = "已经在该目录") }
            return
        }
        if (entry.isDir && (targetDir == from || targetDir.startsWith("$from/"))) {
            _state.update { it.copy(error = "不能把文件夹移动到它自己内部") }
            return
        }
        run {
            api.move(root, from, to)
            _state.update { it.copy(message = "已移动「${entry.name}」") }
            refresh()
        }
    }

    /** 多选批量移动到 [targetDir]；跳过已在目标目录的项和移入自身/子目录的文件夹。 */
    fun moveSelected(entries: List<FileEntry>, targetDir: String) {
        val current = _state.value
        val root = current.root ?: return
        if (root.isMount) {
            _state.update { it.copy(error = "挂载点不支持移动") }
            return
        }
        if (entries.isEmpty()) return
        val moves = entries.mapNotNull { entry ->
            val from = FsPaths.child(current.path, entry.name)
            val to = FsPaths.child(targetDir, entry.name)
            if (from == to) return@mapNotNull null
            if (entry.isDir && (targetDir == from || targetDir.startsWith("$from/"))) {
                return@mapNotNull null
            }
            from to to
        }
        if (moves.isEmpty()) {
            _state.update { it.copy(message = "所选项目已在目标目录") }
            return
        }
        viewModelScope.launch {
            var failed = 0
            var firstError: String? = null
            for ((from, to) in moves) {
                try {
                    api.move(root, from, to)
                } catch (e: Exception) {
                    failed++
                    if (firstError == null) firstError = e.message
                }
            }
            val done = moves.size - failed
            val skipped = entries.size - moves.size
            _state.update {
                it.copy(
                    selectionMode = false,
                    selected = emptySet(),
                    message = when {
                        failed == 0 && skipped == 0 -> "已移动 $done 项"
                        failed == 0 -> "已移动 $done 项，跳过 $skipped 项"
                        else -> "已移动 $done 项，$failed 项失败"
                    },
                    error = firstError,
                )
            }
            refresh()
        }
    }

    fun delete(entry: FileEntry) {
        val current = _state.value
        val root = current.root ?: return
        run {
            api.delete(root, FsPaths.child(current.path, entry.name))
            _state.update { it.copy(message = "已删除「${entry.name}」") }
            refresh()
        }
    }

    fun upload(uris: List<Uri>) {
        if (uris.isEmpty()) return
        val current = _state.value
        val root = current.root ?: return
        if (current.uploading) {
            _state.update { it.copy(error = "已有文件正在上传，请稍后再试") }
            return
        }
        val resolver = getApplication<Application>().contentResolver
        run {
            _state.update {
                it.copy(
                    uploading = true,
                    uploadName = "",
                    uploadDone = 0,
                    uploadTotal = 0,
                    error = null,
                )
            }
            var ok = 0
            var failed = 0
            var singleName: String? = null
            var lastError: String? = null
            try {
                for (uri in uris) {
                    val meta = readPickedFile(resolver, uri)
                    if (meta == null) {
                        failed++
                        lastError = "无法读取文件信息"
                        continue
                    }
                    _state.update {
                        it.copy(
                            uploadName = meta.name,
                            uploadDone = 0,
                            uploadTotal = 0,
                        )
                    }
                    // 覆盖已有文件仍走整文件 PUT（分块接口以 baseVersion=0 新建，遇到同名会 409）；
                    // 新文件且够大才用分块，失败可按服务端 offset 续传。
                    val exists = current.entries.any { it.name == meta.name && !it.isDir }
                    val targetPath = FsPaths.child(current.path, meta.name)
                    if (!root.isMount && !exists && meta.size >= RESUMABLE_THRESHOLD) {
                        persistUriPermission(uri)
                        val previous = uploadStore.load()
                        if (previous != null) {
                            runCatching { api.cancelUpload(previous.uploadId) }
                            uploadStore.clear()
                            _state.update { it.copy(pendingUpload = null) }
                        }
                        _state.update { it.copy(uploadTotal = meta.size) }
                        try {
                            performResumableUpload(root, targetPath, meta.name, meta.size, uri, null)
                            uploadStore.clear()
                            _state.update { it.copy(pendingUpload = null) }
                            ok++
                            singleName = meta.name
                        } catch (e: ApiException) {
                            if (e.code == 409) {
                                val session = uploadStore.load()
                                if (session != null) runCatching { api.cancelUpload(session.uploadId) }
                                uploadStore.clear(releasePermission = false)
                                _state.update {
                                    it.copy(pendingUpload = null, uploadDone = 0, uploadTotal = 0)
                                }
                                // 目录列表过期：目标其实已存在（新建会话遇到同名会 409），退回整文件覆盖
                                try {
                                    api.upload(root, current.path, meta.name, meta.size) {
                                        openAt(uri, 0)
                                    }
                                    ok++
                                    singleName = meta.name
                                } catch (e2: Exception) {
                                    failed++
                                    lastError = e2.message ?: "上传失败"
                                } finally {
                                    uploadStore.releaseUri(uri.toString())
                                }
                            } else {
                                val kept = handleResumableFailure(e)
                                if (!kept) uploadStore.releaseUri(uri.toString())
                                failed++
                                lastError = e.message ?: "上传失败"
                                if (kept) break
                            }
                        } catch (e: Exception) {
                            val kept = handleResumableFailure(e)
                            if (!kept) uploadStore.releaseUri(uri.toString())
                            failed++
                            lastError = e.message ?: "上传失败"
                            if (kept) break
                        }
                    } else {
                        try {
                            api.upload(root, current.path, meta.name, meta.size) {
                                resolver.openInputStream(uri) ?: throw IllegalStateException("无法打开文件")
                            }
                            ok++
                            singleName = meta.name
                        } catch (e: Exception) {
                            failed++
                            lastError = e.message ?: "上传失败"
                        }
                    }
                }
            } finally {
                _state.update { it.copy(uploading = false, uploadDone = 0, uploadTotal = 0) }
            }
            val notice = when {
                failed == 0 && ok == 1 -> "已上传 ${singleName.orEmpty()}"
                failed == 0 -> "已上传 $ok 个文件"
                ok == 0 -> "上传失败（$failed 个）：${lastError ?: "未知错误"}"
                else -> "已上传 $ok 个，失败 $failed 个"
            }
            _state.update {
                val hint = if (it.pendingUpload != null) "$notice，可点「继续」续传" else notice
                it.copy(message = hint)
            }
            refresh()
        }
    }

    /** 继续上次因退出/网络失败停在半途的分块上传（复用 URI 持久读权限）。 */
    fun resumePending() {
        if (_state.value.uploading) return
        val pending = _state.value.pendingUpload ?: uploadStore.load()
        if (pending == null) {
            _state.update {
                it.copy(pendingUpload = null, error = "上传会话已过期，请重新选择文件上传")
            }
            return
        }
        val uri = Uri.parse(pending.uri)
        viewModelScope.launch {
            var root = _state.value.roots.firstOrNull { it.key == pending.rootKey }
            if (root == null) {
                root = runCatching { api.roots() }.getOrNull()
                    ?.firstOrNull { it.key == pending.rootKey }
            }
            if (root == null) {
                _state.update { it.copy(error = "目标位置已不存在，无法继续上传") }
                return@launch
            }
            _state.update {
                it.copy(
                    uploading = true,
                    uploadName = pending.name,
                    uploadDone = pending.offset,
                    uploadTotal = pending.size,
                    error = null,
                )
            }
            try {
                performResumableUpload(
                    root = root,
                    path = pending.path,
                    name = pending.name,
                    size = pending.size,
                    uri = uri,
                    resume = pending,
                )
                uploadStore.clear()
                _state.update {
                    it.copy(pendingUpload = null, message = "已完成续传「${pending.name}」")
                }
            } catch (e: ApiException) {
                if (e.code == 409) {
                    runCatching { api.cancelUpload(pending.uploadId) }
                    uploadStore.clear(releasePermission = false)
                    _state.update {
                        it.copy(pendingUpload = null, uploadDone = 0, uploadTotal = 0)
                    }
                    // 服务端目标已存在：退回整文件 PUT 覆盖
                    try {
                        api.upload(root, FsPaths.parent(pending.path), pending.name, pending.size) {
                            openAt(uri, 0)
                        }
                        _state.update { it.copy(message = "已上传「${pending.name}」") }
                    } catch (e2: Exception) {
                        _state.update { it.copy(error = e2.message ?: "上传失败") }
                    } finally {
                        uploadStore.releaseUri(pending.uri)
                    }
                } else {
                    handleResumableFailure(e)
                    _state.update { it.copy(error = e.message ?: "续传失败") }
                }
            } catch (e: Exception) {
                handleResumableFailure(e)
                _state.update { it.copy(error = e.message ?: "续传失败") }
            } finally {
                _state.update { it.copy(uploading = false, uploadDone = 0, uploadTotal = 0) }
            }
            refresh()
        }
    }

    /** 放弃未完成上传：尽力取消服务端会话并释放持久 URI 权限。 */
    fun discardPendingUpload() {
        if (_state.value.uploading) return
        val pending = _state.value.pendingUpload ?: uploadStore.load() ?: return
        viewModelScope.launch {
            runCatching { api.cancelUpload(pending.uploadId) }
            uploadStore.clear()
            _state.update { it.copy(pendingUpload = null, message = "已放弃未完成上传") }
        }
    }

    private fun persistUriPermission(uri: Uri) {
        runCatching {
            getApplication<Application>().contentResolver.takePersistableUriPermission(
                uri,
                Intent.FLAG_GRANT_READ_URI_PERMISSION,
            )
        }
    }

    private suspend fun performResumableUpload(
        root: FileRoot,
        path: String,
        name: String,
        size: Long,
        uri: Uri,
        resume: PendingUpload?,
    ): UploadComplete {
        var session = resume
        return api.uploadResumable(
            root = root,
            path = path,
            length = size,
            resume = resume?.let { UploadResume(it.uploadId, it.chunkSize, it.offset) },
            onSession = { init ->
                val now = System.currentTimeMillis() / 1000
                val next = PendingUpload(
                    uploadId = init.uploadId,
                    rootKey = root.key,
                    path = path,
                    name = name,
                    size = size,
                    chunkSize = init.chunkSize.coerceAtLeast(1),
                    offset = init.offset.coerceIn(0, size),
                    expiresAt = if (init.expiresAt > 0) init.expiresAt else now + 24 * 3600,
                    uri = uri.toString(),
                )
                session = next
                uploadStore.save(next)
                _state.update { it.copy(pendingUpload = next) }
            },
            onProgress = { done, total ->
                val base = session
                if (base != null) {
                    val next = base.copy(offset = done.coerceIn(0, size))
                    session = next
                    uploadStore.updateOffset(next.offset)
                    _state.update { it.copy(pendingUpload = next) }
                }
                _state.update { it.copy(uploadDone = done, uploadTotal = total) }
            },
        ) { skip -> openAt(uri, skip) }
    }

    /** 失败时决定保留还是清理待续传会话；返回是否保留以便后续继续上传。 */
    private suspend fun handleResumableFailure(e: Exception): Boolean {
        val session = uploadStore.load()
        if (session == null) {
            _state.update { it.copy(pendingUpload = null) }
            return false
        }
        val retryable = when {
            e is FileNotFoundException || e is SecurityException -> false
            e is ApiException -> e.code >= 500 || e.code == 408 || e.code == 429
            else -> e is IOException
        }
        if (retryable) {
            _state.update { it.copy(pendingUpload = session) }
            return true
        }
        if (e !is ApiException || (e.code != 404 && e.code != 410)) {
            runCatching { api.cancelUpload(session.uploadId) }
        }
        uploadStore.clear()
        _state.update { it.copy(pendingUpload = null) }
        return false
    }

    fun download(entry: FileEntry) {
        val current = _state.value
        val root = current.root ?: return
        enqueueDownload(root, FsPaths.child(current.path, entry.name), entry.name)
    }

    /** 目录打包下载（流式 ZIP；网盘与本地文件夹分别走各自接口）。 */
    fun downloadZip(entry: FileEntry) {
        val current = _state.value
        val root = current.root ?: return
        val path = FsPaths.child(current.path, entry.name)
        enqueueDownload(
            root = root,
            path = path,
            displayName = "${entry.name}.zip",
            url = api.zipUrl(root, path),
            mimeType = "application/zip",
        )
    }

    /** 多选批量下载：文件按原样下载，目录打包为 ZIP；只汇总提示一次。 */
    fun downloadSelected(entries: List<FileEntry>) {
        val current = _state.value
        val root = current.root ?: return
        if (entries.isEmpty()) return
        var started = 0
        for (entry in entries) {
            val path = FsPaths.child(current.path, entry.name)
            val ok = if (entry.isDir) {
                enqueueDownload(
                    root = root,
                    path = path,
                    displayName = "${entry.name}.zip",
                    url = api.zipUrl(root, path),
                    mimeType = "application/zip",
                    notify = false,
                )
            } else {
                enqueueDownload(
                    root = root,
                    path = path,
                    displayName = entry.name,
                    notify = false,
                )
            }
            if (ok) started++
        }
        if (started > 0) {
            _state.update {
                it.copy(
                    selectionMode = false,
                    selected = emptySet(),
                    message = "已开始下载 $started 项",
                )
            }
        }
    }

    private fun enqueueDownload(
        root: FileRoot,
        path: String,
        displayName: String,
        url: String = api.downloadUrl(root, path),
        mimeType: String? = null,
        notify: Boolean = true,
    ): Boolean {
        val token = container.tokens.token
        if (token.isNullOrEmpty()) {
            _state.update { it.copy(error = "登录已失效，请重新登录") }
            return false
        }
        val app = getApplication<Application>()
        val manager = app.getSystemService(DownloadManager::class.java)
        if (manager == null) {
            _state.update { it.copy(error = "系统下载服务不可用") }
            return false
        }
        val request = DownloadManager.Request(Uri.parse(url))
            .addRequestHeader("Authorization", "Bearer $token")
            .setTitle(displayName)
            .setNotificationVisibility(DownloadManager.Request.VISIBILITY_VISIBLE_NOTIFY_COMPLETED)
            .setDestinationInExternalPublicDir(Environment.DIRECTORY_DOWNLOADS, displayName)
        if (mimeType != null) request.setMimeType(mimeType)
        manager.enqueue(request)
        if (notify) _state.update { it.copy(message = "已开始下载 $displayName") }
        return true
    }

    // ---------- 文件历史版本 ----------

    /** 取当前浏览文件的历史版本列表（错误抛给对话框显示）。 */
    suspend fun versions(entry: FileEntry): FileVersionList {
        val current = _state.value
        val root = current.root ?: throw IllegalStateException("当前没有打开的目录")
        return api.fileVersions(root, FsPaths.child(current.path, entry.name))
    }

    /** 恢复为指定历史版本；成功后刷新当前目录并提示。 */
    suspend fun restoreVersion(entry: FileEntry, version: Long) {
        val current = _state.value
        val root = current.root ?: return
        val path = FsPaths.child(current.path, entry.name)
        api.restoreFileVersion(root, path, version)
        _state.update { it.copy(message = "「${entry.name}」已恢复到版本 $version") }
        load(root, current.path, silent = true)
    }

    /** 下载某个历史版本（文件名 `<主名> (vN).<扩展名>`）。 */
    fun downloadVersion(entry: FileEntry, version: Long) {
        val current = _state.value
        val root = current.root ?: return
        val path = FsPaths.child(current.path, entry.name)
        val dot = entry.name.lastIndexOf('.')
        val displayName = if (dot > 0) {
            "${entry.name.substring(0, dot)} (v$version)${entry.name.substring(dot)}"
        } else {
            "${entry.name} (v$version)"
        }
        enqueueDownload(
            root = root,
            path = path,
            displayName = displayName,
            url = api.versionDownloadUrl(root, path, version),
        )
    }

    // ---------- 文件搜索（本人网盘） ----------

    /** 打开搜索页；[path] 非空表示只搜网盘里的这个目录（当前浏览位置）。 */
    fun startSearch(path: String) {
        _state.update {
            it.copy(
                searchActive = true,
                searchQuery = "",
                searchPath = path,
                searching = false,
                searchLoadingMore = false,
                searchHits = emptyList(),
                searchTotal = 0,
                error = null,
            )
        }
    }

    fun updateSearchQuery(text: String) {
        _state.update { it.copy(searchQuery = text) }
    }

    fun submitSearch() {
        val current = _state.value
        val keyword = current.searchQuery.trim()
        if (keyword.isEmpty()) {
            _state.update { it.copy(searchHits = emptyList(), searchTotal = 0, searching = false) }
            return
        }
        val path = current.searchPath
        val root = current.root
        _state.update { it.copy(searching = true, searchLoadingMore = false, error = null) }
        viewModelScope.launch {
            try {
                val hits: List<FileSearchHit>
                val total: Long
                if (root != null && root.isMount) {
                    val mountId = root.mountId?.toInt()
                        ?: root.key.removePrefix("mount:").toIntOrNull() ?: 0
                    val result = api.mountSearch(mountId, path, keyword)
                    val prefix = path.trim('/')
                    hits = result.entries.map { entry ->
                        FileSearchHit(
                            name = entry.name,
                            path = if (prefix.isEmpty()) entry.path else "$prefix/${entry.path}",
                            root = root.key,
                            isDir = entry.isDir,
                            size = entry.size,
                            mtime = entry.mtime,
                        )
                    }
                    total = result.total
                } else {
                    val result = api.searchFiles(keyword, path = path.ifEmpty { null })
                    hits = result.entries
                    total = result.total
                }
                _state.update {
                    if (!it.searchActive || it.searchQuery.trim() != keyword ||
                        it.searchPath != path
                    ) {
                        return@update it
                    }
                    it.copy(
                        searching = false,
                        searchHits = hits,
                        searchTotal = total,
                    )
                }
            } catch (e: Exception) {
                _state.update { it.copy(searching = false, error = e.message ?: "搜索失败") }
            }
        }
    }

    fun closeSearch() {
        _state.update {
            it.copy(
                searchActive = false,
                searchQuery = "",
                searchPath = "",
                searching = false,
                searchLoadingMore = false,
                searchHits = emptyList(),
                searchTotal = 0,
            )
        }
    }

    /** 网盘搜索结果翻页（挂载点搜索接口没有 offset，一次返回）。 */
    fun loadMoreSearch() {
        val current = _state.value
        if (!current.searchActive || current.searching || current.searchLoadingMore) return
        if (current.root?.isMount == true) return
        val keyword = current.searchQuery.trim()
        val path = current.searchPath
        if (keyword.isEmpty() || current.searchHits.size >= current.searchTotal) return
        val offset = current.searchHits.size
        _state.update { it.copy(searchLoadingMore = true, error = null) }
        viewModelScope.launch {
            try {
                val result = api.searchFiles(
                    keyword,
                    path = path.ifEmpty { null },
                    offset = offset,
                )
                _state.update {
                    if (!it.searchActive || it.searchQuery.trim() != keyword ||
                        it.searchPath != path
                    ) {
                        return@update it
                    }
                    it.copy(
                        searchLoadingMore = false,
                        searchHits = it.searchHits + result.entries,
                        searchTotal = result.total,
                    )
                }
            } catch (e: Exception) {
                _state.update {
                    it.copy(searchLoadingMore = false, error = e.message ?: "加载更多失败")
                }
            }
        }
    }

    /** 打开搜索结果：目录跳到该位置，文件开始下载（调用方先处理存储权限）。 */
    fun openSearchHit(hit: FileSearchHit) {
        val root = _state.value.roots.firstOrNull { it.key == hit.root }
        if (root == null) {
            _state.update {
                it.copy(error = "无法打开该位置（${hit.root.ifEmpty { "未知" }}）")
            }
            return
        }
        if (hit.isDir) {
            closeSearch()
            load(root, hit.path)
        } else {
            enqueueDownload(root, hit.path, hit.name)
        }
    }

    // ---------- 文件收藏（统一收藏 kind=file） ----------

    fun openFavorites() {
        _state.update {
            it.copy(
                favoritesMode = true,
                favoriteTag = null,
                favorites = emptyList(),
                favoriteTags = emptyList(),
                loadingFavorites = true,
            )
        }
        loadFavorites()
    }

    fun closeFavorites() {
        _state.update {
            it.copy(
                favoritesMode = false,
                favorites = emptyList(),
                favoriteTags = emptyList(),
                favoriteTag = null,
                loadingFavorites = false,
            )
        }
    }

    fun selectFavoriteTag(tag: String?) {
        if (_state.value.favoriteTag == tag) return
        _state.update { it.copy(favoriteTag = tag) }
        loadFavorites()
    }

    fun loadFavorites() {
        val tag = _state.value.favoriteTag
        _state.update { it.copy(loadingFavorites = true) }
        viewModelScope.launch {
            try {
                val entries = api.fileFavorites(tag)
                val tags = runCatching { api.favoriteTags("file") }
                    .getOrDefault(_state.value.favoriteTags)
                _state.update {
                    if (!it.favoritesMode || it.favoriteTag != tag) return@update it
                    it.copy(loadingFavorites = false, favorites = entries, favoriteTags = tags)
                }
            } catch (e: Exception) {
                _state.update {
                    it.copy(loadingFavorites = false, error = e.message ?: "收藏加载失败")
                }
            }
        }
    }

    /** 在目录菜单里收藏当前条目（标签为空 = 归入「默认」）。 */
    fun favoriteEntry(entry: FileEntry, tags: List<String>) {
        val current = _state.value
        val root = current.root ?: return
        val path = FsPaths.child(current.path, entry.name)
        run {
            api.setFileFavorite(root.key, path, true, tags)
            _state.update { it.copy(message = "已收藏「${entry.name}」") }
        }
    }

    /** 修改收藏条目的标签（tags 为空 = 归入「默认」）。 */
    fun retagFavorite(fav: FileFavorite, tags: List<String>) {
        run {
            api.setFileFavorite(fav.root, fav.path, true, tags)
            _state.update {
                it.copy(message = "已更新「${fav.name}」的标签")
            }
            loadFavorites()
        }
    }

    /** 收藏列表里取消收藏。 */
    fun unfavorite(fav: FileFavorite) {
        run {
            api.setFileFavorite(fav.root, fav.path, false, emptyList())
            _state.update {
                it.copy(
                    favorites = it.favorites.filterNot { f ->
                        f.root == fav.root && f.path == fav.path
                    },
                    message = "已取消收藏「${fav.name}」",
                )
            }
            loadFavorites()
        }
    }

    /** 打开收藏条目：目录跳到对应位置，文件开始下载（调用方先处理存储权限）。 */
    fun openFavorite(fav: FileFavorite) {
        if (!fav.exists) {
            _state.update { it.copy(error = "该条目已不存在") }
            return
        }
        val root = _state.value.roots.firstOrNull { it.key == fav.root }
        if (root == null) {
            _state.update {
                it.copy(error = "无法打开该位置（${fav.root.ifEmpty { "未知" }}）")
            }
            return
        }
        if (fav.isDir) {
            closeFavorites()
            load(root, fav.path)
        } else {
            enqueueDownload(root, fav.path, fav.name.ifEmpty { fav.path.substringAfterLast('/') })
        }
    }

    fun consumeMessage() {
        _state.update { it.copy(message = null) }
    }

    fun consumeError() {
        _state.update { it.copy(error = null) }
    }

    fun consumeShareLink() {
        _state.update { it.copy(shareLink = null) }
    }

    /** 分享页完整地址（服务端只回 `/s/<token>`）。 */
    fun shareUrl(relative: String): String = api.shareUrl(relative)

    /** 为文件/目录创建公开链接；[expiresSec] 为 0 表示永久。 */
    fun createShareLink(entry: FileEntry, password: String, expiresSec: Long) {
        val current = _state.value
        val root = current.root ?: return
        run {
            val link = api.createShareLink(
                share = root.key,
                path = FsPaths.child(current.path, entry.name),
                password = password.trim(),
                expiresSec = expiresSec,
            )
            _state.update { it.copy(shareLink = link) }
        }
    }

    /** 挂载点内的文件/目录创建免登录分享链接（`/api/mounts/links`）。 */
    fun createMountShareLink(
        entry: FileEntry,
        password: String,
        expiresSec: Long,
        maxDownloads: Int,
    ) {
        val current = _state.value
        val root = current.root ?: return
        val mountId = root.mountId
        if (mountId == null) {
            _state.update { it.copy(error = "该位置不支持分享链接") }
            return
        }
        run {
            val created = api.createMountShareLink(
                mountId = mountId,
                path = FsPaths.child(current.path, entry.name),
                password = password.trim(),
                expiresSec = expiresSec,
                maxDownloads = maxDownloads,
            )
            _state.update {
                it.copy(
                    shareLink = ShareLinkCreated(
                        ok = true,
                        token = created.token,
                        url = created.url,
                        hasPassword = password.isNotBlank(),
                    ),
                )
            }
        }
    }

    // ---------- 挂载点离线下载 ----------

    /** 把 [url] 加到当前挂载目录的离线下载队列（只支持 http/https）。 */
    fun createMountTask(url: String) {
        val current = _state.value
        val root = current.root ?: return
        val mountId = root.mountId
        if (mountId == null) {
            _state.update { it.copy(error = "该位置不支持离线下载") }
            return
        }
        val clean = url.trim()
        if (!clean.startsWith("http://") && !clean.startsWith("https://")) {
            _state.update { it.copy(error = "只支持 http/https 链接") }
            return
        }
        run {
            api.createMountTask(mountId, current.path, clean)
            _state.update { it.copy(message = "已加入离线下载队列") }
        }
    }

    /** 把当前挂载目录里的条目转存到 Linas（[rootKey] = @private 或本地文件夹根，[dir] 为目标目录）。 */
    fun saveMountEntry(entry: FileEntry, rootKey: String, dir: String) {
        val current = _state.value
        val root = current.root ?: return
        val mountId = root.mountId
        if (mountId == null) {
            _state.update { it.copy(error = "该位置不支持转存") }
            return
        }
        if (rootKey.isBlank()) {
            _state.update { it.copy(error = "请选择转存目标") }
            return
        }
        val cleanDir = dir.trim().trim('/')
        run {
            val created = api.saveMountToLinas(
                mountId = mountId,
                path = FsPaths.child(current.path, entry.name),
                root = rootKey,
                dir = cleanDir,
            )
            _state.update {
                it.copy(message = "已开始转存「${created.name}」到 ${created.target}")
            }
        }
    }

    /** 从 Linas 的 [sourceRootKey] 上传若干相对路径到当前挂载目录（目录递归，最多 64 项）。 */
    fun pushToMount(sourceRootKey: String, paths: List<String>) {
        val current = _state.value
        val root = current.root ?: return
        val mountId = root.mountId
        if (mountId == null) {
            _state.update { it.copy(error = "该位置不支持上传到挂载点") }
            return
        }
        val clean = paths.map { it.trim().trimStart('/') }.filter { it.isNotEmpty() }.distinct()
        if (clean.isEmpty()) {
            _state.update { it.copy(error = "请填写要上传的相对路径") }
            return
        }
        if (clean.size > 64) {
            _state.update { it.copy(error = "一次最多上传 64 项") }
            return
        }
        run {
            val result = api.pushToMount(mountId, current.path, sourceRootKey, clean)
            _state.update { it.copy(message = "已开始上传 ${result.jobs.size} 项到挂载点") }
        }
    }

    suspend fun mountSaveTasks(): List<MountSaveJob> = api.mountSaveTasks()

    /** 同/跨挂载点复制或移动文件/目录（[from]/[to] 为挂载相对路径）。 */
    fun copyMountEntry(
        entry: FileEntry,
        fromMount: Long,
        toMount: Long,
        toPath: String,
        move: Boolean,
    ) {
        val current = _state.value
        if (current.root?.mountId != fromMount) return
        val from = FsPaths.child(current.path, entry.name)
        val to = FsPaths.child(toPath.trim(), entry.name)
        run {
            api.copyMount(fromMount, from, to, fromMount, toMount, move)
            _state.update {
                it.copy(message = if (move) "已开始移动「${entry.name}」" else "已开始复制「${entry.name}」")
            }
        }
    }

    suspend fun mountTasks(): List<MountTask> = api.mountTasks()

    suspend fun cancelMountTask(id: Long) = api.cancelMountTask(id)

    suspend fun deleteMountTask(id: Long) = api.deleteMountTask(id)

    /** 别的设备/网页改了文件：合并 1 秒内的通知后静默刷新当前目录。 */
    private fun observeFsChanges() {
        viewModelScope.launch {
            container.events
                .filter { it.topic == "fs.change" }
                .collect {
                    delay(1_000)
                    val current = _state.value
                    val root = current.root
                    if (root == null) loadRoots() else load(root, current.path, silent = true)
                }
        }
    }

    private fun load(root: FileRoot, path: String, silent: Boolean = false) {
        _state.update {
            // 换目录时清掉多选；静默刷新（fs.change）保留选择
            val moved = it.root?.key != root.key || it.path != path
            it.copy(
                root = root,
                path = path,
                loading = !silent,
                error = null,
                selectionMode = if (moved) false else it.selectionMode,
                selected = if (moved) emptySet() else it.selected,
            )
        }
        run {
            val listing = api.list(root, path)
            _state.update {
                val sorted = sortEntries(listing.entries, it.sortKey, it.sortDesc)
                it.copy(loading = false, entries = sorted, writable = listing.writable)
            }
        }
    }

    /** 目录排序：同一键再点一次切升降序；换键时「名称」默认升序，时间/大小默认降序。 */
    fun setSort(key: String) {
        val current = _state.value
        val nextDesc = if (current.sortKey == key) !current.sortDesc else key != "name"
        _state.update {
            it.copy(
                sortKey = key,
                sortDesc = nextDesc,
                entries = sortEntries(it.entries, key, nextDesc),
            )
        }
    }

    private fun run(task: suspend () -> Unit) {
        viewModelScope.launch {
            try {
                task()
            } catch (e: Exception) {
                _state.update {
                    it.copy(loading = false, loadingRoots = false, error = e.message ?: "请求失败")
                }
            }
        }
    }

    /** 打开 content:// 并跳到 [skip]（分块重试续传；`skip` 不支持时用 read 兜底）。 */
    private fun openAt(uri: Uri, skip: Long): InputStream {
        val resolver = getApplication<Application>().contentResolver
        val input = resolver.openInputStream(uri) ?: throw IllegalStateException("无法打开文件")
        var remaining = skip
        try {
            while (remaining > 0) {
                val n = input.skip(remaining)
                if (n > 0) {
                    remaining -= n
                } else if (input.read() < 0) {
                    throw IllegalStateException("无法定位上传位置")
                } else {
                    remaining--
                }
            }
        } catch (e: Exception) {
            input.close()
            throw e
        }
        return input
    }

    companion object {
        /** 小于这个大小的新文件仍走一次性 PUT，省掉 init/complete 两次往返。 */
        private const val RESUMABLE_THRESHOLD = 4L * 1024 * 1024

        /** 目录永远在前；同名按名称兜底，保证稳定。 */
        private fun sortEntries(
            entries: List<FileEntry>,
            key: String = "name",
            desc: Boolean = false,
        ): List<FileEntry> {
            val base: Comparator<FileEntry> = when (key) {
                "mtime" -> compareBy { it.mtime }
                "size" -> compareBy { it.size }
                else -> compareBy { it.name.lowercase() }
            }
            val ordered = if (desc) base.reversed() else base
            return entries.sortedWith(
                compareByDescending<FileEntry> { it.isDir }
                    .then(ordered)
                    .thenBy { it.name.lowercase() }
            )
        }

        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                FilesViewModel(app, app.container)
            }
        }
    }
}
