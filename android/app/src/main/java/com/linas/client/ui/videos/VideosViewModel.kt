package com.linas.client.ui.videos

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.AudioAlbum
import com.linas.api.AudioLyrics
import com.linas.api.SeriesDetail
import com.linas.api.SeriesItem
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
    /** 音乐页分组："" = 歌曲列表，"album" = 专辑，"artist" = 歌手。 */
    val audioGroupBy: String = "",
    val albums: List<AudioAlbum> = emptyList(),
    /** 非空 = 正在看该专辑/歌手的曲目（配合 [audioGroupBy]）。 */
    val groupKey: String? = null,
    val groupTitle: String = "",
    /** 影视页快捷筛选：all / series（剧集）/ continue / played / watchlist（后几项不分页）。 */
    val videoFilter: String = "all",
    /** 剧集列表（videoFilter=="series" 且 seriesKey==null 时展示）。 */
    val series: List<SeriesItem> = emptyList(),
    /** 音乐快捷视图：all / continue（继续收听）/ played（最近播放）。 */
    val audioFilter: String = "all",
    /** 非空 = 正在看某部剧的详情/选集。 */
    val seriesKey: String? = null,
    val seriesDetail: SeriesDetail? = null,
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

    fun albumCoverUrl(album: AudioAlbum): String? = api.albumPosterUrl(album)

    fun seriesPosterUrl(item: SeriesItem): String? = api.seriesPosterUrl(item)

    /** 打开剧集详情（全部集，按季/集排序）。 */
    fun openSeries(item: SeriesItem) {
        if (_state.value.kind.isNotEmpty()) return
        _state.update {
            it.copy(seriesKey = item.key, seriesDetail = null, loading = true, error = null)
        }
        viewModelScope.launch {
            try {
                val detail = api.seriesDetail(item.key)
                _state.update {
                    if (it.seriesKey != item.key) return@update it
                    it.copy(loading = false, seriesDetail = detail)
                }
            } catch (e: Exception) {
                _state.update { it.copy(loading = false, error = e.message ?: "剧集加载失败") }
            }
        }
    }

    fun closeSeries() {
        _state.update { it.copy(seriesKey = null, seriesDetail = null, loading = false) }
    }

    /** 加入/移出剧集片单（按 seriesKey）。 */
    fun setSeriesWatchlist(key: String, add: Boolean) {
        viewModelScope.launch {
            try {
                api.setSeriesWatchlist(key, add)
                _state.update { state ->
                    val detail = state.seriesDetail
                    if (detail != null && detail.key == key) {
                        state.copy(seriesDetail = detail.copy(watchlisted = add))
                    } else {
                        state
                    }
                }
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "保存剧集片单失败") }
            }
        }
    }

    /** 音乐快捷视图：全部歌曲 / 继续收听 / 最近播放（只在「歌曲」分组下生效）。 */
    fun setAudioFilter(filter: String) {
        if (_state.value.kind != "audio") return
        if (_state.value.audioFilter == filter) return
        _state.update {
            it.copy(
                audioFilter = filter,
                audioGroupBy = "",
                albums = emptyList(),
                groupKey = null,
                groupTitle = "",
                items = emptyList(),
                total = 0,
            )
        }
        nextOffset = 0
        load(reset = true)
    }

    /** 音乐页切分组：歌曲 / 专辑 / 歌手（会退出正在看的专辑/歌手与快捷视图）。 */
    fun setAudioGroup(by: String) {
        if (_state.value.kind != "audio") return
        val current = _state.value
        if (current.audioGroupBy == by && current.groupKey == null &&
            current.audioFilter == "all"
        ) {
            return
        }
        _state.update {
            it.copy(
                audioGroupBy = by,
                audioFilter = "all",
                groupKey = null,
                groupTitle = "",
                items = emptyList(),
                total = 0,
            )
        }
        nextOffset = 0
        load(reset = true)
    }

    /** 打开某张专辑/某个歌手的曲目列表。 */
    fun openAudioGroup(key: String, title: String) {
        val current = _state.value
        if (current.kind != "audio" || current.audioGroupBy.isEmpty()) return
        _state.update {
            it.copy(
                groupKey = key,
                groupTitle = title,
                albums = emptyList(),
                items = emptyList(),
                total = 0,
            )
        }
        nextOffset = 0
        load(reset = true)
    }

    /** 从专辑/歌手详情回到分组列表。 */
    fun closeAudioGroup() {
        if (_state.value.groupKey == null) return
        _state.update {
            it.copy(groupKey = null, groupTitle = "", items = emptyList(), total = 0)
        }
        nextOffset = 0
        load(reset = true)
    }

    /** 影视快捷筛选：全部 / 剧集 / 继续观看 / 最近播放 / 片单。 */
    fun setVideoFilter(filter: String) {
        if (_state.value.kind.isNotEmpty()) return
        if (_state.value.videoFilter == filter) return
        _state.update {
            it.copy(
                videoFilter = filter,
                items = emptyList(),
                total = 0,
                series = emptyList(),
                seriesKey = null,
                seriesDetail = null,
            )
        }
        nextOffset = 0
        load(reset = true)
    }

    /** 加入/移出片单；在片单视图里移出时同步从当前列表移除。 */
    suspend fun setWatchlist(id: Long, add: Boolean) {
        api.setWatchlist(id, add)
        _state.update { state ->
            val inWatchlist = state.kind.isEmpty() && state.videoFilter == "watchlist"
            if (inWatchlist && !add && state.items.any { it.id == id }) {
                state.copy(
                    items = state.items.filterNot { it.id == id },
                    total = (state.total - 1).coerceAtLeast(0),
                )
            } else {
                state
            }
        }
    }

    /** 取下一集条目（服务端按季/集排序计算出的 nextEpisodeId）。 */
    suspend fun nextEpisode(id: Long): VideoItem = api.videoItem(id)

    /** 播放器切到下一集（state.playing 变化后 PlayerScreen 按 item.id 重建）。 */
    fun replacePlaying(next: VideoItem) {
        _state.update { it.copy(playing = next) }
    }

    /** 当前列表里的相邻曲目下标（只认同 kind），-1 = 不在列表里。 */
    fun playingIndex(): Int {
        val current = _state.value
        val playing = current.playing ?: return -1
        return current.items.indexOfFirst { it.id == playing.id && it.kind == playing.kind }
    }

    /** 上一首 / 下一首（delta = -1 / +1）；到头返回 false。单曲结束自动续下一首也用它。 */
    fun playNeighbor(delta: Int): Boolean {
        val current = _state.value
        val playing = current.playing ?: return false
        val songs = current.items.filter { it.kind == playing.kind }
        val index = songs.indexOfFirst { it.id == playing.id }
        if (index < 0) return false
        val next = songs.getOrNull(index + delta) ?: return false
        _state.update { it.copy(playing = next) }
        return true
    }

    /** 某首歌的歌词（空串 = 没有）；LRC 或纯文本。 */
    suspend fun lyrics(item: VideoItem): AudioLyrics = api.audioLyrics(item.id)

    /** 在线搜歌词（服务端刮网易云并落库）；失败抛异常带原因。 */
    suspend fun scrapeLyrics(item: VideoItem): AudioLyrics = api.scrapeLyrics(item.id)

    fun setKind(kind: String) {
        if (_state.value.kind == kind) return
        _state.update {
            it.copy(
                kind = kind,
                items = emptyList(),
                total = 0,
                playing = null,
                audioGroupBy = "",
                audioFilter = "all",
                albums = emptyList(),
                groupKey = null,
                groupTitle = "",
                videoFilter = "all",
                series = emptyList(),
                seriesKey = null,
                seriesDetail = null,
            )
        }
        nextOffset = 0
        load(reset = true)
    }

    fun refresh() = load(reset = true)

    fun loadMore() {
        val current = _state.value
        if (current.loading || current.loadingMore) return
        // 专辑/歌手卡片列表与影视快捷视图都不分页
        if (current.kind == "audio" && current.audioGroupBy.isNotEmpty() && current.groupKey == null) return
        if (current.kind == "audio" && current.audioFilter != "all") return
        if (current.kind.isEmpty() && current.videoFilter != "all") return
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
        val current = _state.value
        val kind = current.kind
        val groupBy = current.audioGroupBy
        val groupKey = current.groupKey
        val videoFilter = current.videoFilter
        val audioFilter = current.audioFilter
        val albumsMode = kind == "audio" && groupBy.isNotEmpty() && groupKey == null
        val audioShortcutMode = kind == "audio" && audioFilter != "all" && groupKey == null
        val seriesMode = kind.isEmpty() && videoFilter == "series" && current.seriesKey == null
        val shortcutMode = kind.isEmpty() && videoFilter != "all" && videoFilter != "series"
        if ((albumsMode || audioShortcutMode || seriesMode || shortcutMode) && !reset) return
        val offset = if (reset) 0 else nextOffset
        _state.update { it.copy(loading = reset, loadingMore = !reset, error = null) }
        viewModelScope.launch {
            try {
                if (seriesMode) {
                    val list = api.videoSeries()
                    _state.update {
                        if (it.kind.isNotEmpty() || it.videoFilter != "series" ||
                            it.seriesKey != null
                        ) {
                            return@update it
                        }
                        it.copy(loading = false, loadingMore = false, series = list)
                    }
                } else if (audioShortcutMode) {
                    val items = when (audioFilter) {
                        "continue" -> api.videosContinue("audio")
                        "played" -> api.videosPlayed("audio")
                        else -> emptyList()
                    }
                    _state.update {
                        if (it.kind != "audio" || it.audioFilter != audioFilter) return@update it
                        it.copy(
                            loading = false,
                            loadingMore = false,
                            items = items,
                            total = items.size.toLong(),
                        )
                    }
                } else if (shortcutMode) {
                    val items = when (videoFilter) {
                        "continue" -> api.videosContinue("")
                        "played" -> api.videosPlayed("")
                        "watchlist" -> api.videosWatchlist()
                        else -> emptyList()
                    }
                    _state.update {
                        if (it.kind.isNotEmpty() || it.videoFilter != videoFilter) return@update it
                        it.copy(
                            loading = false,
                            loadingMore = false,
                            items = items,
                            total = items.size.toLong(),
                        )
                    }
                } else if (albumsMode) {
                    val albums = api.audioAlbums(groupBy)
                    _state.update {
                        if (it.kind != "audio" || it.audioGroupBy != groupBy || it.groupKey != null) {
                            return@update it
                        }
                        it.copy(
                            loading = false,
                            loadingMore = false,
                            albums = albums,
                            items = emptyList(),
                            total = albums.size.toLong(),
                        )
                    }
                } else {
                    val album = if (kind == "audio" && groupBy == "album") groupKey else null
                    val artist = if (kind == "audio" && groupBy == "artist") groupKey else null
                    val page = api.videos(kind, offset, PAGE_SIZE, album = album, artist = artist)
                    nextOffset = offset + page.items.size
                    _state.update {
                        if (it.kind != kind || it.audioGroupBy != groupBy ||
                            it.groupKey != groupKey || it.audioFilter != audioFilter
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
                    it.copy(
                        loading = false,
                        loadingMore = false,
                        error = e.message ?: "媒体库加载失败",
                    )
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
