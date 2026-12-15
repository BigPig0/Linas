package com.linas.client.ui.files

import android.app.Application
import android.app.DownloadManager
import android.net.Uri
import android.os.Environment
import android.provider.OpenableColumns
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.ApiException
import com.linas.api.FileEntry
import com.linas.api.FileRoot
import com.linas.api.FsPaths
import com.linas.api.ShareLinkCreated
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.filter
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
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
    val message: String? = null,
    val error: String? = null,
    /** 非空时弹「分享链接已创建」（含口令/有效期）。 */
    val shareLink: ShareLinkCreated? = null,
)

class FilesViewModel(
    application: Application,
    private val container: AppContainer,
) : AndroidViewModel(application) {
    private val _state = MutableStateFlow(FilesUiState())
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

    fun delete(entry: FileEntry) {
        val current = _state.value
        val root = current.root ?: return
        run {
            api.delete(root, FsPaths.child(current.path, entry.name))
            _state.update { it.copy(message = "已删除「${entry.name}」") }
            refresh()
        }
    }

    fun upload(uri: Uri) {
        val current = _state.value
        val root = current.root ?: return
        if (current.uploading) {
            _state.update { it.copy(error = "已有文件正在上传，请稍后再试") }
            return
        }
        run {
            val meta = readMeta(uri) ?: throw IllegalStateException("无法读取文件信息")
            val resolver = getApplication<Application>().contentResolver
            // 覆盖已有文件仍走整文件 PUT（分块接口以 baseVersion=0 新建，遇到同名会 409）；
            // 新文件且够大才用分块，失败可按服务端 offset 续传。
            val exists = current.entries.any { it.name == meta.name && !it.isDir }
            if (!root.isMount && !exists && meta.size >= RESUMABLE_THRESHOLD) {
                _state.update {
                    it.copy(
                        uploading = true,
                        uploadName = meta.name,
                        uploadDone = 0,
                        uploadTotal = meta.size,
                    )
                }
                try {
                    try {
                        api.uploadResumable(
                            root = root,
                            path = FsPaths.child(current.path, meta.name),
                            length = meta.size,
                            onProgress = { done, total ->
                                _state.update { it.copy(uploadDone = done, uploadTotal = total) }
                            },
                        ) { skip -> openAt(uri, skip) }
                        _state.update { it.copy(message = "已上传 ${meta.name}") }
                    } catch (e: ApiException) {
                        if (e.code != 409) throw e
                        // 目录列表过期：目标其实已存在（新建会话遇到同名会 409），退回整文件覆盖
                        _state.update { it.copy(uploadDone = 0, message = "正在覆盖 ${meta.name}") }
                        api.upload(root, current.path, meta.name, meta.size) { openAt(uri, 0) }
                        _state.update { it.copy(message = "已上传 ${meta.name}") }
                    }
                } finally {
                    _state.update { it.copy(uploading = false) }
                }
            } else {
                _state.update { it.copy(message = "正在上传 ${meta.name}") }
                api.upload(root, current.path, meta.name, meta.size) {
                    resolver.openInputStream(uri) ?: throw IllegalStateException("无法打开文件")
                }
                _state.update { it.copy(message = "已上传 ${meta.name}") }
            }
            refresh()
        }
    }

    fun download(entry: FileEntry) {
        val current = _state.value
        val root = current.root ?: return
        val token = container.tokens.token
        if (token.isNullOrEmpty()) {
            _state.update { it.copy(error = "登录已失效，请重新登录") }
            return
        }
        val app = getApplication<Application>()
        val manager = app.getSystemService(DownloadManager::class.java)
        if (manager == null) {
            _state.update { it.copy(error = "系统下载服务不可用") }
            return
        }
        val url = api.downloadUrl(root, FsPaths.child(current.path, entry.name))
        val request = DownloadManager.Request(Uri.parse(url))
            .addRequestHeader("Authorization", "Bearer $token")
            .setTitle(entry.name)
            .setNotificationVisibility(DownloadManager.Request.VISIBILITY_VISIBLE_NOTIFY_COMPLETED)
            .setDestinationInExternalPublicDir(Environment.DIRECTORY_DOWNLOADS, entry.name)
        manager.enqueue(request)
        _state.update { it.copy(message = "已开始下载 ${entry.name}") }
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
        _state.update { it.copy(root = root, path = path, loading = !silent, error = null) }
        run {
            val listing = api.list(root, path)
            _state.update {
                it.copy(loading = false, entries = sortEntries(listing.entries), writable = listing.writable)
            }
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

    private data class DocMeta(val name: String, val size: Long)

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

    private suspend fun readMeta(uri: Uri): DocMeta? = withContext(Dispatchers.IO) {
        val resolver = getApplication<Application>().contentResolver
        var name = "upload.bin"
        var size = -1L
        resolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE), null, null, null)
            ?.use { cursor ->
                if (cursor.moveToFirst()) {
                    val nameIndex = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                    if (nameIndex >= 0 && !cursor.isNull(nameIndex)) {
                        name = cursor.getString(nameIndex) ?: name
                    }
                    val sizeIndex = cursor.getColumnIndex(OpenableColumns.SIZE)
                    if (sizeIndex >= 0 && !cursor.isNull(sizeIndex)) {
                        size = cursor.getLong(sizeIndex)
                    }
                }
            }
        if (size < 0) null else DocMeta(name, size)
    }

    companion object {
        /** 小于这个大小的新文件仍走一次性 PUT，省掉 init/complete 两次往返。 */
        private const val RESUMABLE_THRESHOLD = 4L * 1024 * 1024

        private fun sortEntries(entries: List<FileEntry>): List<FileEntry> =
            entries.sortedWith(
                compareByDescending<FileEntry> { it.isDir }.thenBy { it.name.lowercase() }
            )

        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                FilesViewModel(app, app.container)
            }
        }
    }
}
