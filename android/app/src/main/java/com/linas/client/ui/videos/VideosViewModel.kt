package com.linas.client.ui.videos

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.SubtitleTrack
import com.linas.api.VideoDetail
import com.linas.api.VideoItem
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

data class VideosUiState(
    /** "" = 影视（电影/剧集）；"audio" = 音乐。 */
    val kind: String = "",
    val items: List<VideoItem> = emptyList(),
    val total: Long = 0,
    val loading: Boolean = true,
    val loadingMore: Boolean = false,
    val playing: VideoItem? = null,
    val error: String? = null,
)

class VideosViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(VideosUiState())
    val state: StateFlow<VideosUiState> = _state.asStateFlow()

    private val api get() = container.api

    private var nextOffset = 0

    init {
        load(reset = true)
    }

    fun streamUrl(item: VideoItem): String = api.streamUrl(item)

    /** 播放器复用 REST 客户端（带令牌）的 OkHttp，Range/鉴权都由它处理。 */
    fun httpClient(): okhttp3.OkHttpClient = api.http.okHttp

    fun transcodeUrl(
        item: VideoItem,
        videoCopy: Boolean = false,
        audioStream: Int? = null,
        startSec: Long = 0,
    ): String = api.transcodeUrl(
        item,
        videoCopy = videoCopy,
        audioStream = audioStream,
        startSec = startSec,
    )

    fun subtitleUrl(sub: SubtitleTrack, offsetSec: Long = 0L): String =
        api.subtitleUrl(sub, offsetSec)

    /** 播放器详情：字幕清单与容器音轨。 */
    suspend fun detail(item: VideoItem): VideoDetail = api.videoDetail(item)

    fun posterUrl(item: VideoItem): String? = api.posterUrl(item)

    fun setKind(kind: String) {
        if (_state.value.kind == kind) return
        _state.update { it.copy(kind = kind, items = emptyList(), total = 0, playing = null) }
        nextOffset = 0
        load(reset = true)
    }

    fun refresh() = load(reset = true)

    fun loadMore() {
        val current = _state.value
        if (current.loading || current.loadingMore) return
        if (current.items.size.toLong() >= current.total) return
        load(reset = false)
    }

    fun play(item: VideoItem) {
        _state.update { it.copy(playing = item) }
    }

    fun stop() {
        _state.update { it.copy(playing = null) }
    }

    /** 后台写进度；同时更新列表里的续播位置。 */
    fun reportProgress(item: VideoItem, positionMs: Long, durationMs: Long) {
        if (positionMs <= 0) return
        viewModelScope.launch {
            runCatching { api.saveProgress(item, positionMs, durationMs) }
            _state.update { state ->
                state.copy(
                    items = state.items.map {
                        if (it.id == item.id && it.kind == item.kind) {
                            it.copy(positionMs = positionMs)
                        } else {
                            it
                        }
                    },
                )
            }
        }
    }

    fun consumeError() {
        _state.update { it.copy(error = null) }
    }

    private fun load(reset: Boolean) {
        val kind = _state.value.kind
        val offset = if (reset) 0 else nextOffset
        _state.update { it.copy(loading = reset, loadingMore = !reset, error = null) }
        viewModelScope.launch {
            try {
                val page = api.videos(kind, offset, PAGE_SIZE)
                nextOffset = offset + page.items.size
                _state.update {
                    if (it.kind != kind) return@update it
                    it.copy(
                        loading = false,
                        loadingMore = false,
                        items = if (reset) page.items else it.items + page.items,
                        total = page.total,
                    )
                }
            } catch (e: Exception) {
                _state.update {
                    it.copy(loading = false, loadingMore = false, error = e.message ?: "媒体库加载失败")
                }
            }
        }
    }

    companion object {
        private const val PAGE_SIZE = 60

        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                VideosViewModel(app.container)
            }
        }
    }
}
