package com.linas.client.ui.media

import android.app.DownloadManager
import android.net.Uri
import android.os.Environment
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.FavoriteTag
import com.linas.api.FileRoot
import com.linas.api.MediaAlbum
import com.linas.api.MediaPerson
import com.linas.api.MediaItem
import com.linas.api.MediaLib
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import com.linas.client.ui.common.readPickedFile
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.flow.filter
import kotlinx.coroutines.launch

/**
 * 相册筛选（与图库/人物互斥）：`by` 决定服务端过滤参数——
 * date/day → `album=`；place → `place=`/`city=`；path → `dir=`；
 * object/scene/label/person → `ai=by:key`。
 */
data class AlbumFilter(val by: String, val key: String, val label: String)

data class MediaUiState(
    val libs: List<MediaLib> = emptyList(),
    val selectedLib: Long? = null,
    val items: List<MediaItem> = emptyList(),
    val total: Long = 0,
    val loading: Boolean = true,
    val loadingMore: Boolean = false,
    /** 收藏视图（替代图库筛选，不能分页）。 */
    val favorites: Boolean = false,
    /** 收藏标签过滤：null = 全部，`-` = 仅「默认」。 */
    val tag: String? = null,
    val tags: List<FavoriteTag> = emptyList(),
    /** 人脸聚类出的人物，按人物过滤与图库筛选互斥。 */
    val people: List<MediaPerson> = emptyList(),
    val selectedPerson: Long? = null,
    /** 网格按月份分组（优先拍摄时间）。 */
    val groupByMonth: Boolean = true,
    /** 列表类型：`image` 照片 / `video` 录像（收藏视图不受它影响）。 */
    val kind: String = "image",
    /** 文件名搜索（服务端 `q`，LIKE）。 */
    val query: String = "",
    /** 扩展名过滤：null = 全部。 */
    val format: String? = null,
    /** 只看带 GPS 的照片（服务端 `geo=1`）。 */
    val geoOnly: Boolean = false,
    /** 选中的相册（null = 不限）。 */
    val albumFilter: AlbumFilter? = null,
    /** 相册面板里正在浏览的分组方式：date / day / place / path / object / scene。 */
    val albumBy: String = "date",
    /** 列表排序：time_desc / time_asc / name / size_desc（服务端 `order`，收藏视图不生效）。 */
    val order: String = "time_desc",
    val albums: List<MediaAlbum> = emptyList(),
    val albumsLoading: Boolean = false,
    /** 筛选面板是否展开。 */
    val filterOpen: Boolean = false,
    /** 多选模式（批量收藏/取消收藏）。 */
    val selecting: Boolean = false,
    /** 已选中的路径。 */
    val selected: Set<String> = emptySet(),
    /** 批量操作进行中（按钮禁用）。 */
    val batchBusy: Boolean = false,
    /** 非空时显示全屏大图，值为起始下标。 */
    val viewerIndex: Int? = null,
    /** 正在转封装/压缩的视频源路径（`GET /api/media/remux` + `media.remux` 事件维护）。 */
    val remuxActive: Set<String> = emptySet(),
    /** 媒体库扫描中（`media.scan` 事件维护）与最近一次进度计数。 */
    val scanning: Boolean = false,
    val scanIndexed: Int = 0,
    val scanSkipped: Int = 0,
    val scanRemoved: Int = 0,
    /** 手动上传到相册收件箱：进行中与「已完成/总数」进度。 */
    val uploading: Boolean = false,
    val uploadProgress: String = "",
    val message: String? = null,
    val error: String? = null,
)

class MediaViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(MediaUiState())
    val state: StateFlow<MediaUiState> = _state.asStateFlow()

    private val api get() = container.api

    private var nextOffset = 0

    /** 列表当前对应的关键字（输入框改字但没提交时 loadMore 不能拿新关键字续页）。 */
    private var loadedQuery = ""

    init {
        loadLibraries()
        loadPeople()
        load(reset = true)
        refreshRemuxActive()
        observeEvents()
    }

    fun thumbUrl(item: MediaItem): String? = api.thumbUrl(item)

    fun personThumb(person: MediaPerson): String? = api.personThumbUrl(person)

    /** 播放器复用带令牌的 OkHttp（原文件 /api/media/file 同样需要 Authorization）。 */
    fun httpClient(): okhttp3.OkHttpClient = api.http.okHttp

    fun fileUrl(item: MediaItem): String = api.mediaFileUrl(item)

    fun previewUrl(item: MediaItem): String = api.mediaPreviewUrl(item)

    /** 下载相册原文件到系统「下载」目录（复用长期令牌的 Bearer 头）。 */
    fun download(item: MediaItem) {
        val token = container.tokens.token
        if (token.isNullOrEmpty()) {
            _state.update { it.copy(error = "登录已失效，请重新登录") }
            return
        }
        val manager = container.appContext.getSystemService(DownloadManager::class.java)
        if (manager == null) {
            _state.update { it.copy(error = "系统下载服务不可用") }
            return
        }
        enqueueMediaDownload(item, token, manager)
        _state.update { it.copy(message = "已开始下载 ${item.name.ifEmpty { "media" }}") }
    }

    /** 多选批量下载原文件；入队成功后退出多选并汇总提示。 */
    fun batchDownload() {
        val current = _state.value
        if (current.selected.isEmpty() || current.batchBusy) return
        val token = container.tokens.token
        if (token.isNullOrEmpty()) {
            _state.update { it.copy(error = "登录已失效，请重新登录") }
            return
        }
        val manager = container.appContext.getSystemService(DownloadManager::class.java)
        if (manager == null) {
            _state.update { it.copy(error = "系统下载服务不可用") }
            return
        }
        val targets = current.items.filter { it.path in current.selected }
        if (targets.isEmpty()) {
            _state.update { it.copy(error = "所选条目已不在当前列表") }
            return
        }
        targets.forEach { enqueueMediaDownload(it, token, manager) }
        _state.update {
            it.copy(
                selecting = false,
                selected = emptySet(),
                message = "已开始下载 ${targets.size} 项",
            )
        }
    }

    private fun enqueueMediaDownload(item: MediaItem, token: String, manager: DownloadManager) {
        val name = item.name.ifEmpty { "media" }
        val request = DownloadManager.Request(Uri.parse(api.mediaFileUrl(item)))
            .addRequestHeader("Authorization", "Bearer $token")
            .setTitle(name)
            .setNotificationVisibility(DownloadManager.Request.VISIBILITY_VISIBLE_NOTIFY_COMPLETED)
            .setDestinationInExternalPublicDir(Environment.DIRECTORY_DOWNLOADS, name)
        manager.enqueue(request)
    }

    /** 上传所选图片/视频到相册收件箱（`/api/media/config` 的 inboxShare），由服务端归档。 */
    fun uploadToInbox(uris: List<Uri>) {
        if (uris.isEmpty()) return
        if (_state.value.uploading) {
            _state.update { it.copy(error = "已有文件正在上传，请稍后再试") }
            return
        }
        _state.update {
            it.copy(uploading = true, uploadProgress = "0/${uris.size}", error = null)
        }
        viewModelScope.launch {
            var ok = 0
            var failed = 0
            try {
                val config = api.mediaConfig()
                if (config.inboxShare.isBlank()) {
                    _state.update {
                        it.copy(
                            uploading = false,
                            uploadProgress = "",
                            error = "未配置相册收件箱，无法上传",
                        )
                    }
                    return@launch
                }
                val root = FileRoot(key = config.inboxShare, label = config.inboxShare)
                val resolver = container.appContext.contentResolver
                uris.forEachIndexed { index, uri ->
                    _state.update { it.copy(uploadProgress = "${index + 1}/${uris.size}") }
                    try {
                        val meta = readPickedFile(resolver, uri)
                            ?: throw IllegalStateException("无法读取文件信息")
                        api.upload(root, "", meta.name, meta.size) {
                            resolver.openInputStream(uri)
                                ?: throw IllegalStateException("无法打开文件")
                        }
                        ok++
                    } catch (_: Exception) {
                        failed++
                    }
                }
                val notice = when {
                    failed == 0 -> "已上传 $ok 个文件到收件箱，系统正在按拍摄时间归档"
                    ok == 0 -> "上传失败（$failed 个）"
                    else -> "已上传 $ok 个，失败 $failed 个"
                }
                _state.update {
                    it.copy(uploading = false, uploadProgress = "", message = notice)
                }
            } catch (e: Exception) {
                _state.update {
                    it.copy(
                        uploading = false,
                        uploadProgress = "",
                        error = e.message ?: "上传失败",
                    )
                }
            }
        }
    }

    fun selectLib(id: Long?) {
        if (_state.value.selectedLib == id) return
        _state.update {
            it.copy(
                selectedLib = id,
                selectedPerson = null,
                albumFilter = null,
                items = emptyList(),
                total = 0,
                selecting = false,
                selected = emptySet(),
            )
        }
        nextOffset = 0
        load(reset = true)
    }

    /** 按人物过滤（与图库筛选互斥）；null = 全部。 */
    fun selectPerson(id: Long?) {
        if (_state.value.selectedPerson == id) return
        _state.update {
            it.copy(
                selectedPerson = id,
                selectedLib = null,
                albumFilter = null,
                items = emptyList(),
                total = 0,
                selecting = false,
                selected = emptySet(),
            )
        }
        nextOffset = 0
        load(reset = true)
    }

    // ---------- 搜索与筛选（q / format / geo / 相册） ----------

    fun setQuery(text: String) {
        if (_state.value.query == text) return
        _state.update { it.copy(query = text) }
    }

    /** 提交搜索（键盘搜索键/回车）：只改列表，不重新拉相册分组。 */
    fun applyQuery() {
        nextOffset = 0
        load(reset = true)
    }

    fun selectFormat(format: String?) {
        if (_state.value.format == format) return
        _state.update { it.copy(format = format, items = emptyList(), total = 0) }
        nextOffset = 0
        load(reset = true)
    }

    fun toggleGeo() {
        _state.update { it.copy(geoOnly = !it.geoOnly, items = emptyList(), total = 0) }
        nextOffset = 0
        load(reset = true)
    }

    /** 切换列表排序（最新/最早/名称/大小），重新拉取第一页。 */
    fun selectOrder(order: String) {
        if (_state.value.order == order) return
        _state.update { it.copy(order = order, items = emptyList(), total = 0) }
        nextOffset = 0
        load(reset = true)
    }

    /** 相册面板切换到 date / day / place / path / object / scene 分组并拉取该分组列表。 */
    fun selectAlbumBy(by: String) {
        if (_state.value.albumBy == by && _state.value.albums.isNotEmpty()) return
        _state.update { it.copy(albumBy = by, albums = emptyList()) }
        loadAlbums()
    }

    /** 选中/取消相册：再点一次同一相册 = 取消筛选。 */
    fun selectAlbum(filter: AlbumFilter?) {
        val current = _state.value.albumFilter
        val next = if (current != null && filter != null && current.by == filter.by &&
            current.key == filter.key
        ) {
            null
        } else {
            filter
        }
        if (next == current) return
        _state.update {
            it.copy(
                albumFilter = next,
                selectedLib = null,
                selectedPerson = null,
                items = emptyList(),
                total = 0,
                selecting = false,
                selected = emptySet(),
            )
        }
        nextOffset = 0
        load(reset = true)
    }

    fun openFilter() {
        _state.update { it.copy(filterOpen = true) }
        if (_state.value.albums.isEmpty()) loadAlbums()
    }

    fun closeFilter() {
        _state.update { it.copy(filterOpen = false) }
    }

    /** 清空搜索外的全部筛选（保留关键字）。 */
    fun clearFilters() {
        val current = _state.value
        if (current.format == null && !current.geoOnly && current.albumFilter == null) return
        _state.update {
            it.copy(
                format = null,
                geoOnly = false,
                albumFilter = null,
                items = emptyList(),
                total = 0,
            )
        }
        nextOffset = 0
        load(reset = true)
    }

    fun albumThumb(album: MediaAlbum): String? = api.albumThumbUrl(album)

    // ---------- 多选与批量收藏 ----------

    fun toggleSelecting() {
        _state.update {
            if (it.selecting) {
                it.copy(selecting = false, selected = emptySet())
            } else {
                it.copy(selecting = true, selected = emptySet(), filterOpen = false)
            }
        }
    }

    fun toggleSelected(path: String) {
        if (!_state.value.selecting) return
        _state.update {
            val next = if (path in it.selected) it.selected - path else it.selected + path
            it.copy(selected = next)
        }
    }

    /** 全选当前已加载的条目（服务端批量上限 500）。 */
    fun selectAllLoaded() {
        if (!_state.value.selecting) return
        _state.update {
            it.copy(selected = it.items.map { item -> item.path }.take(500).toSet())
        }
    }

    fun clearSelected() {
        _state.update { it.copy(selected = emptySet()) }
    }

    /** 批量收藏/取消收藏，成功后回填列表并退出多选；收藏时 [tags] 为空则归入服务端「默认」标签。 */
    fun batchFavorite(favorite: Boolean, tags: List<String>? = null) {
        val current = _state.value
        val paths = current.selected.toList()
        if (paths.isEmpty() || current.batchBusy) return
        _state.update { it.copy(batchBusy = true, error = null) }
        viewModelScope.launch {
            try {
                val result = api.mediaBatch(
                    action = if (favorite) "favorite" else "unfavorite",
                    paths = paths,
                    tags = if (favorite) tags else null,
                )
                val done = paths.toSet() - result.failed.toSet()
                _state.update { state ->
                    val updated = state.items.map { item ->
                        if (item.path in done) item.copy(favorite = favorite) else item
                    }
                    state.copy(
                        batchBusy = false,
                        selecting = false,
                        selected = emptySet(),
                        // 收藏视图里取消收藏 → 直接从列表移除
                        items = if (state.favorites && !favorite) {
                            updated.filterNot { it.path in done }
                        } else {
                            updated
                        },
                        total = if (state.favorites && !favorite) {
                            (state.total - done.size).coerceAtLeast(0)
                        } else {
                            state.total
                        },
                        message = if (result.failed.isEmpty()) {
                            if (favorite) "已收藏 ${result.updated} 张" else "已取消收藏 ${result.updated} 张"
                        } else {
                            "完成 ${result.updated} 张，失败 ${result.failed.size} 张"
                        },
                    )
                }
                if (_state.value.favorites) loadTags()
            } catch (e: Exception) {
                _state.update {
                    it.copy(batchBusy = false, error = e.message ?: "批量操作失败")
                }
            }
        }
    }

    /** 网格是否按月份分组。 */
    fun toggleGroup() {
        _state.update { it.copy(groupByMonth = !it.groupByMonth) }
    }

    /** 切换照片/录像列表（退出收藏视图）。 */
    fun selectKind(kind: String) {
        if (_state.value.kind == kind && !_state.value.favorites) return
        _state.update {
            it.copy(
                kind = kind,
                favorites = false,
                tag = null,
                items = emptyList(),
                total = 0,
                selecting = false,
                selected = emptySet(),
            )
        }
        nextOffset = 0
        load(reset = true)
    }

    /** 进入/退出收藏视图；进入时清掉图库筛选，退出回到「全部」。 */
    fun toggleFavorites() {
        val enabling = !_state.value.favorites
        _state.update {
            it.copy(
                favorites = enabling,
                tag = null,
                selectedLib = if (enabling) null else it.selectedLib,
                selectedPerson = null,
                // 收藏列表不吃搜索/相册筛选，进入时一并清掉避免「看着有筛选但无效」
                query = if (enabling) "" else it.query,
                format = if (enabling) null else it.format,
                geoOnly = if (enabling) false else it.geoOnly,
                albumFilter = if (enabling) null else it.albumFilter,
                items = emptyList(),
                total = 0,
            )
        }
        if (enabling) loadTags()
        nextOffset = 0
        load(reset = true)
    }

    /** 收藏视图里按标签过滤（null = 全部，`-` = 仅「默认」）。 */
    fun selectTag(tag: String?) {
        if (!_state.value.favorites || _state.value.tag == tag) return
        _state.update { it.copy(tag = tag, items = emptyList(), total = 0) }
        nextOffset = 0
        load(reset = true)
    }

    /**
     * 收藏/取消收藏。当前正按某个标签过滤时，新收藏归入该标签；
     * 否则传 null，让服务端沿用已有标签（新收藏 = 「默认」）。
     */
    fun toggleFavorite(item: MediaItem) {
        val target = !item.favorite
        val tag = _state.value.tag?.takeIf { it.isNotEmpty() && it != "-" }
        viewModelScope.launch {
            try {
                api.setMediaFavorite(
                    path = item.path,
                    favorite = target,
                    tags = if (target && tag != null) listOf(tag) else null,
                )
                _state.update { current ->
                    val updated = current.items.map {
                        if (it.path != item.path) {
                            it
                        } else {
                            it.copy(
                                favorite = target,
                                tags = if (target && tag != null) listOf(tag) else it.tags,
                            )
                        }
                    }
                    current.copy(
                        items = if (current.favorites && !target) {
                            updated.filterNot { it.path == item.path }
                        } else {
                            updated
                        },
                        total = if (current.favorites && !target) {
                            (current.total - 1).coerceAtLeast(0)
                        } else {
                            current.total
                        },
                        message = if (target) "已收藏" else "已取消收藏",
                    )
                }
                if (_state.value.favorites) loadTags()
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "操作失败") }
            }
        }
    }

    /** 修改已收藏条目的标签（tags 为空 = 归入「默认」）。 */
    fun setFavoriteTags(item: MediaItem, tags: List<String>) {
        viewModelScope.launch {
            try {
                api.setMediaFavorite(path = item.path, favorite = true, tags = tags)
                _state.update { current ->
                    current.copy(
                        items = current.items.map {
                            if (it.path == item.path) {
                                it.copy(favorite = true, tags = tags)
                            } else {
                                it
                            }
                        },
                        message = if (tags.isEmpty()) "已收藏（默认标签）" else "已更新收藏标签",
                    )
                }
                if (_state.value.favorites) {
                    loadTags()
                    load(reset = true)
                }
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "更新标签失败") }
            }
        }
    }

    // ---------- 人物管理（改名 / 合并） ----------

    fun renamePerson(person: MediaPerson, name: String) {
        val clean = name.trim()
        if (clean.isEmpty()) return
        viewModelScope.launch {
            try {
                api.renamePerson(person.id, clean)
                _state.update { it.copy(message = "已改名为「$clean」") }
                loadPeople()
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "改名失败") }
            }
        }
    }

    fun mergePeople(source: MediaPerson, target: MediaPerson) {
        if (source.id == target.id) return
        viewModelScope.launch {
            try {
                api.mergePerson(source.id, target.id)
                _state.update {
                    it.copy(message = "已把「${source.name.ifEmpty { "未命名" }}」合并到「${target.name.ifEmpty { "未命名" }}」")
                }
                when (_state.value.selectedPerson) {
                    source.id -> selectPerson(target.id)
                    target.id -> {
                        load(reset = true)
                        loadPeople()
                    }
                    else -> loadPeople()
                }
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "合并失败") }
            }
        }
    }

    // ---------- 转封装 / 压缩（/api/media/remux） ----------

    /** 刷新进行中的转封装/压缩任务（打开录像播放器时也调用一次，防 WS 漏事件）。 */
    fun refreshRemuxActive() {
        viewModelScope.launch {
            runCatching { api.remuxActive() }.onSuccess { active ->
                _state.update { it.copy(remuxActive = active.toSet()) }
            }
        }
    }

    /** 启动转封装（[compress]=false 只重排为 mp4）或压缩重编码（H.264+AAC）。 */
    fun requestRemux(
        item: MediaItem,
        compress: Boolean,
        maxHeight: Int = 720,
        videoKbps: Int = 2000,
        audioKbps: Int = 128,
    ) {
        viewModelScope.launch {
            try {
                api.mediaRemux(item.path, compress, maxHeight, videoKbps, audioKbps)
                _state.update {
                    it.copy(
                        remuxActive = it.remuxActive + item.path,
                        message = if (compress) "已开始压缩为 MP4（后台执行）" else "已开始转封装为 MP4（后台执行）",
                    )
                }
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "启动失败") }
            }
        }
    }

    /** 在选中的外部图库内创建文件夹，成功后触发一次媒体库扫描。 */
    fun createLibFolder(name: String) {
        val lib = _state.value.selectedLib ?: return
        val clean = name.trim()
        if (clean.isEmpty()) return
        viewModelScope.launch {
            try {
                api.mediaLibMkdir(lib, clean)
                if (_state.value.scanning) {
                    _state.update { it.copy(message = "文件夹已创建：$clean") }
                } else {
                    requestScan("文件夹已创建：$clean，正在扫描媒体库")
                }
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "创建文件夹失败") }
            }
        }
    }

    /** 手动触发媒体库扫描（`POST /api/media/scan`；进度与结果走 `media.scan` 事件）。 */
    fun scan() = requestScan("已开始扫描媒体库")

    private fun requestScan(notice: String) {
        if (_state.value.scanning) return
        viewModelScope.launch {
            try {
                api.mediaScan()
                _state.update {
                    it.copy(
                        scanning = true,
                        scanIndexed = 0,
                        scanSkipped = 0,
                        scanRemoved = 0,
                        message = notice,
                    )
                }
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "启动扫描失败") }
            }
        }
    }

    private fun observeEvents() {
        viewModelScope.launch {
            container.events
                .filter { it.topic == "media.remux" || it.topic == "media.scan" }
                .collect { event ->
                    if (event.topic == "media.scan") {
                        val scanState = event.string("state").orEmpty()
                        val indexed = event.long("indexed")?.toInt() ?: 0
                        val skipped = event.long("skipped")?.toInt() ?: 0
                        val removed = event.long("removed")?.toInt() ?: 0
                        when (scanState) {
                            "start" -> _state.update {
                                it.copy(
                                    scanning = true,
                                    scanIndexed = 0,
                                    scanSkipped = 0,
                                    scanRemoved = 0,
                                )
                            }
                            "progress" -> _state.update {
                                it.copy(
                                    scanning = true,
                                    scanIndexed = indexed,
                                    scanSkipped = skipped,
                                    scanRemoved = removed,
                                )
                            }
                            "organized" -> if (indexed > 0) {
                                _state.update { it.copy(message = "已自动整理 $indexed 个文件") }
                            }
                            "done" -> {
                                _state.update {
                                    it.copy(
                                        scanning = false,
                                        scanIndexed = indexed,
                                        scanSkipped = skipped,
                                        scanRemoved = removed,
                                        message = "扫描完成：新增 $indexed · 跳过 $skipped · 移除 $removed",
                                    )
                                }
                                loadLibraries()
                                loadPeople()
                                load(reset = true)
                            }
                        }
                        return@collect
                    }
                    val path = event.string("path").orEmpty()
                    val state = event.string("state").orEmpty()
                    val output = event.string("output").orEmpty()
                    val error = event.string("error").orEmpty()
                    _state.update { current ->
                        val name = output.substringAfterLast('/')
                        if (state == "done") {
                            current.copy(
                                remuxActive = current.remuxActive - path,
                                message = "转封装/压缩完成：${name.ifEmpty { "已生成 MP4" }}",
                            )
                        } else {
                            current.copy(
                                remuxActive = current.remuxActive - path,
                                error = "转封装/压缩失败" + if (error.isNotEmpty()) "：$error" else "",
                            )
                        }
                    }
                }
        }
    }

    fun refresh() = load(reset = true)

    fun loadMore() {
        val current = _state.value
        if (current.loading || current.loadingMore) return
        if (current.query.trim() != loadedQuery) return
        if (current.items.size.toLong() >= current.total) return
        load(reset = false)
    }

    fun openViewer(index: Int) {
        _state.update { it.copy(viewerIndex = index) }
    }

    fun closeViewer() {
        _state.update { it.copy(viewerIndex = null) }
    }

    fun consumeError() {
        _state.update { it.copy(error = null) }
    }

    fun consumeMessage() {
        _state.update { it.copy(message = null) }
    }

    private fun loadLibraries() {
        viewModelScope.launch {
            runCatching { api.mediaLibs() }.onSuccess { libs ->
                _state.update { it.copy(libs = libs) }
            }
        }
    }

    private fun loadPeople() {
        viewModelScope.launch {
            runCatching { api.mediaPeople() }.onSuccess { people ->
                _state.update { it.copy(people = people) }
            }
        }
    }

    private fun loadTags() {
        viewModelScope.launch {
            runCatching { api.favoriteTags("media") }.onSuccess { tags ->
                _state.update { it.copy(tags = tags) }
            }
        }
    }

    private fun loadAlbums() {
        val by = _state.value.albumBy
        _state.update { it.copy(albumsLoading = true) }
        viewModelScope.launch {
            try {
                val albums = api.mediaAlbums(by, limit = if (by == "date") 60 else 200)
                _state.update {
                    if (it.albumBy != by) return@update it
                    it.copy(albumsLoading = false, albums = albums)
                }
            } catch (e: Exception) {
                _state.update {
                    it.copy(albumsLoading = false, error = e.message ?: "相册分组加载失败")
                }
            }
        }
    }

    private fun load(reset: Boolean) {
        val current = _state.value
        // 收藏列表一次拉完（服务端上限 500 条），没有「加载更多」
        if (current.favorites && !reset) return
        val lib = current.selectedLib
        val person = current.selectedPerson
        val kind = current.kind
        val query = current.query.trim()
        val format = current.format
        val geoOnly = current.geoOnly
        val album = current.albumFilter
        val order = current.order
        val offset = if (reset) 0 else nextOffset
        _state.update {
            it.copy(loading = reset, loadingMore = !reset, error = null)
        }
        viewModelScope.launch {
            try {
                if (current.favorites) {
                    val items = api.mediaFavorites(current.tag)
                    nextOffset = items.size
                    _state.update {
                        if (!it.favorites || it.tag != current.tag) return@update it
                        it.copy(
                            loading = false,
                            loadingMore = false,
                            items = items,
                            total = items.size.toLong(),
                        )
                    }
                } else {
                    val placeFilter = album?.takeIf { it.by == "place" }?.key
                        ?.let { placeFilterOf(it) }
                    val page = api.media(
                        offset = offset,
                        limit = PAGE_SIZE,
                        lib = lib,
                        person = person,
                        kind = kind,
                        query = query,
                        format = format,
                        geo = if (geoOnly) true else null,
                        album = album?.takeIf { it.by == "date" || it.by == "day" }?.key,
                        ai = album?.takeIf { it.by != "date" && it.by != "day" && it.by != "place" }
                            ?.let { "${it.by}:${it.key}" },
                        place = placeFilter?.first,
                        city = placeFilter?.second,
                        dir = album?.takeIf { it.by == "path" }?.key,
                        order = order,
                    )
                    nextOffset = offset + page.items.size
                    loadedQuery = query
                    _state.update {
                        if (it.favorites || it.selectedLib != lib ||
                            it.selectedPerson != person || it.kind != kind ||
                            it.query.trim() != query || it.format != format ||
                            it.geoOnly != geoOnly || it.albumFilter != album ||
                            it.order != order
                        ) {
                            return@update it
                        }
                        it.copy(
                            loading = false,
                            loadingMore = false,
                            items = if (reset) page.items else it.items + page.items,
                            total = page.total,
                        )
                    }
                }
            } catch (e: Exception) {
                _state.update {
                    it.copy(loading = false, loadingMore = false, error = e.message ?: "相册加载失败")
                }
            }
        }
    }

    companion object {
        private const val PAGE_SIZE = 60

        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                MediaViewModel(app.container)
            }
        }
    }
}
