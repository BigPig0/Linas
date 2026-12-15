package com.linas.client.ui.media

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.FavoriteTag
import com.linas.api.MediaPerson
import com.linas.api.MediaItem
import com.linas.api.MediaLib
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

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
    /** 非空时显示全屏大图，值为起始下标。 */
    val viewerIndex: Int? = null,
    val message: String? = null,
    val error: String? = null,
)

class MediaViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(MediaUiState())
    val state: StateFlow<MediaUiState> = _state.asStateFlow()

    private val api get() = container.api

    private var nextOffset = 0

    init {
        loadLibraries()
        loadPeople()
        load(reset = true)
    }

    fun thumbUrl(item: MediaItem): String? = api.thumbUrl(item)

    fun personThumb(person: MediaPerson): String? = api.personThumbUrl(person)

    /** 播放器复用带令牌的 OkHttp（原文件 /api/media/file 同样需要 Authorization）。 */
    fun httpClient(): okhttp3.OkHttpClient = api.http.okHttp

    fun fileUrl(item: MediaItem): String = api.mediaFileUrl(item)

    fun selectLib(id: Long?) {
        if (_state.value.selectedLib == id) return
        _state.update {
            it.copy(selectedLib = id, selectedPerson = null, items = emptyList(), total = 0)
        }
        nextOffset = 0
        load(reset = true)
    }

    /** 按人物过滤（与图库筛选互斥）；null = 全部。 */
    fun selectPerson(id: Long?) {
        if (_state.value.selectedPerson == id) return
        _state.update {
            it.copy(selectedPerson = id, selectedLib = null, items = emptyList(), total = 0)
        }
        nextOffset = 0
        load(reset = true)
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

    fun refresh() = load(reset = true)

    fun loadMore() {
        val current = _state.value
        if (current.loading || current.loadingMore) return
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

    private fun load(reset: Boolean) {
        val current = _state.value
        // 收藏列表一次拉完（服务端上限 500 条），没有「加载更多」
        if (current.favorites && !reset) return
        val lib = current.selectedLib
        val person = current.selectedPerson
        val kind = current.kind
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
                    val page = api.media(offset, PAGE_SIZE, lib, person, kind)
                    nextOffset = offset + page.items.size
                    _state.update {
                        if (it.favorites || it.selectedLib != lib ||
                            it.selectedPerson != person || it.kind != kind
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
