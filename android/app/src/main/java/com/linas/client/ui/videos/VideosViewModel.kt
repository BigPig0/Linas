package com.linas.client.ui.videos

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.AudioAlbum
import com.linas.api.AudioLyrics
import com.linas.api.SeriesDetail
import com.linas.api.ScrapeApplyResult
import com.linas.api.ScrapeCandidate
import com.linas.api.SeriesItem
import com.linas.api.VideoDiscover
import com.linas.api.VideoFacets
import com.linas.api.SubtitleTrack
import com.linas.api.VideoDetail
import com.linas.api.VideoItem
import com.linas.api.VideoPath
import com.linas.api.VideoScrapeStatus
import com.linas.api.VideoStatus
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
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
    /** 影视页快捷筛选：all / series（剧集）/ recent / continue / played / watchlist（后几项不分页）。 */
    val videoFilter: String = "all",
    /** 剧集列表（videoFilter=="series" 且 seriesKey==null 时展示）。 */
    val series: List<SeriesItem> = emptyList(),
    /** 音乐快捷视图：all / recent（最近添加）/ continue（继续收听）/ played（最近播放）。 */
    val audioFilter: String = "all",
    /** 影视搜索关键字（服务端 `q`）。 */
    val videoQuery: String = "",
    /** 影视排序：""（默认）/ added_desc / rating_desc / year_desc / title。 */
    val videoSort: String = "",
    /** 影视类型 / 年份筛选（来自 facets，0/null = 不限）。 */
    val videoGenre: String? = null,
    val videoYear: Int = 0,
    /** 类型/年份分面 + 筛选面板开关。 */
    val facets: VideoFacets = VideoFacets(),
    val filterOpen: Boolean = false,
    /** 音乐搜索关键字。 */
    val audioQuery: String = "",
    /** 剧集视图的搜索关键字与排序：""（最新）/ name_asc / rating_desc / episodes_desc。 */
    val seriesQuery: String = "",
    val seriesSort: String = "",
    /** 非空 = 正在看某部剧的详情/选集。 */
    val seriesKey: String? = null,
    val seriesDetail: SeriesDetail? = null,
    /** 库扫描状态（null = 未取到；扫描中每 3 秒刷新一次）。 */
    val library: VideoStatus? = null,
    /** 在线刮削状态（进行中同样每 3 秒刷新一次）。 */
    val scrape: VideoScrapeStatus? = null,
    /** 当前用户可见的影视库路径（「按路径筛选」chips）。 */
    val paths: List<VideoPath> = emptyList(),
    /** 非空 = 只看该库路径（`/api/videos?root=`）；首页刷新会重新拉路径。 */
    val rootFilter: String? = null,
)

class VideosViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(VideosUiState())
    val state: StateFlow<VideosUiState> = _state.asStateFlow()

    private val api get() = container.api

    private var nextOffset = 0

    /** 列表当前对应的关键字（输入框改字但未提交时 loadMore 不能拿新关键字续页）。 */
    private var loadedVideoQuery = ""
    private var loadedAudioQuery = ""

    init {
        load(reset = true)
        loadFacets()
        refreshLibrary()
        loadPaths("")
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

    /** 演职员 / 预告片 / 相似推荐（TMDB）。 */
    suspend fun discover(item: VideoItem): VideoDiscover = api.videoDiscover(item.id)

    /** 重新刮削当前条目（后台任务）。 */
    suspend fun scrapeItem(item: VideoItem) {
        api.scrapeItem(item.id)
    }

    /** 手动匹配：按名称搜索候选。 */
    suspend fun scrapeSearch(
        item: VideoItem,
        query: String,
        year: Int,
    ): List<ScrapeCandidate> = api.scrapeSearch(item.id, query, year)

    /** 应用选中的候选（剧集=整剧所有集）。 */
    suspend fun scrapeApply(item: VideoItem, tmdbId: Long): ScrapeApplyResult =
        api.scrapeApply(item.id, tmdbId)

    fun posterUrl(item: VideoItem): String? = api.posterUrl(item)

    fun albumCoverUrl(album: AudioAlbum): String? = api.albumPosterUrl(album)

    fun seriesPosterUrl(item: SeriesItem): String? = api.seriesPosterUrl(item)

    fun episodeThumbUrl(item: VideoItem): String? = api.episodeThumbUrl(item)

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

    // ---------- 影视搜索与筛选 ----------

    fun setVideoQuery(text: String) {
        if (_state.value.videoQuery == text) return
        _state.update { it.copy(videoQuery = text) }
    }

    /** 提交搜索（键盘搜索键）：搜索会退出快捷视图/剧集详情（它们不吃关键字）。 */
    fun applyVideoSearch() {
        leaveShortcut()
        nextOffset = 0
        load(reset = true)
    }

    /** 快捷视图（最近添加/继续观看/最近播放/片单）与剧集详情不吃搜索/筛选参数，先退回全部。 */
    private fun leaveShortcut() {
        val current = _state.value
        if (current.videoFilter == "all" && current.seriesKey == null) return
        _state.update {
            it.copy(
                videoFilter = "all",
                series = emptyList(),
                seriesKey = null,
                seriesDetail = null,
            )
        }
    }

    fun setVideoSort(sort: String) {
        if (_state.value.videoSort == sort) return
        leaveShortcut()
        _state.update { it.copy(videoSort = sort, items = emptyList(), total = 0) }
        nextOffset = 0
        load(reset = true)
    }

    fun setVideoGenre(genre: String?) {
        val next = genre?.takeIf { it.isNotEmpty() }
        if (_state.value.videoGenre == next) return
        leaveShortcut()
        _state.update { it.copy(videoGenre = next, items = emptyList(), total = 0) }
        nextOffset = 0
        load(reset = true)
    }

    fun setVideoYear(year: Int) {
        if (_state.value.videoYear == year) return
        leaveShortcut()
        _state.update { it.copy(videoYear = year, items = emptyList(), total = 0) }
        nextOffset = 0
        load(reset = true)
    }

    fun clearVideoFilters() {
        val current = _state.value
        if (current.videoSort.isEmpty() && current.videoGenre == null &&
            current.videoYear == 0
        ) {
            return
        }
        _state.update {
            it.copy(
                videoSort = "",
                videoGenre = null,
                videoYear = 0,
                items = emptyList(),
                total = 0,
            )
        }
        nextOffset = 0
        load(reset = true)
    }

    fun openVideoFilter() {
        _state.update { it.copy(filterOpen = true) }
        if (_state.value.facets.genres.isEmpty() && _state.value.facets.years.isEmpty()) {
            loadFacets()
        }
    }

    fun closeVideoFilter() {
        _state.update { it.copy(filterOpen = false) }
    }

    fun setAudioQuery(text: String) {
        if (_state.value.audioQuery == text) return
        _state.update { it.copy(audioQuery = text) }
    }

    fun applyAudioSearch() {
        nextOffset = 0
        load(reset = true)
    }

    private fun loadFacets() {
        viewModelScope.launch {
            runCatching { api.videoFacets("") }.onSuccess { facets ->
                _state.update { it.copy(facets = facets) }
            }
        }
    }

    fun setSeriesQuery(text: String) {
        if (_state.value.seriesQuery == text) return
        _state.update { it.copy(seriesQuery = text) }
    }

    fun applySeriesSearch() {
        nextOffset = 0
        load(reset = true)
    }

    fun setSeriesSort(sort: String) {
        if (_state.value.seriesSort == sort) return
        _state.update { it.copy(seriesSort = sort, series = emptyList()) }
        nextOffset = 0
        load(reset = true)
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

    /** 随机播放：从当前列表里换一首其它歌曲（单曲列表返回 false）。 */
    fun playRandom(except: VideoItem): Boolean {
        val songs = _state.value.items.filter { it.kind == except.kind && it.id != except.id }
        if (songs.isEmpty()) return false
        _state.update { it.copy(playing = songs.random()) }
        return true
    }

    /** 列表循环：回到第一首（已是第一首时返回 false，避免重复触发）。 */
    fun playFirst(): Boolean {
        val current = _state.value
        val playing = current.playing ?: return false
        val first = current.items.firstOrNull { it.kind == playing.kind } ?: return false
        if (first.id == playing.id) return false
        _state.update { it.copy(playing = first) }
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
                videoQuery = "",
                videoSort = "",
                videoGenre = null,
                videoYear = 0,
                audioQuery = "",
                seriesQuery = "",
                seriesSort = "",
                filterOpen = false,
                rootFilter = null,
            )
        }
        nextOffset = 0
        load(reset = true)
        if (kind.isEmpty()) loadFacets()
        loadPaths(kind)
    }

    fun refresh() {
        load(reset = true)
        refreshLibrary()
        loadPaths(_state.value.kind)
    }

    // ---------- 库路径筛选 ----------

    private fun loadPaths(kind: String) {
        viewModelScope.launch {
            val paths = runCatching { api.videoPaths(kind) }.getOrDefault(emptyList())
            _state.update { if (it.kind == kind) it.copy(paths = paths) else it }
        }
    }

    /** 只看某个库路径（null = 全部）。快捷视图不吃 root，先退回「全部」。 */
    fun setRootFilter(path: String?) {
        if (_state.value.rootFilter == path) return
        leaveShortcut()
        _state.update {
            it.copy(
                rootFilter = path,
                seriesKey = null,
                seriesDetail = null,
                items = emptyList(),
                series = emptyList(),
                total = 0,
            )
        }
        nextOffset = 0
        load(reset = true)
    }

    // ---------- 库扫描状态 ----------

    /** 扫描状态轮询任务（扫描结束自行停止；重复调用会取消旧任务）。 */
    private var libraryJob: Job? = null

    /** 读取库状态与刮削状态；扫描/刮削进行中则每 3 秒再读一次，直到都结束。 */
    fun refreshLibrary() {
        libraryJob?.cancel()
        libraryJob = viewModelScope.launch {
            // 扫描/刮削期间每 3 秒刷新，最多轮询 10 分钟（防止服务端卡住时无限请求）
            for (round in 0 until 200) {
                val status = runCatching { api.videoStatus() }.getOrNull() ?: break
                val scrape = runCatching { api.videoScrapeStatus() }.getOrNull()
                _state.update { it.copy(library = status, scrape = scrape ?: it.scrape) }
                if (!status.scanning && scrape?.running != true) break
                delay(3000)
            }
        }
    }

    /** 启动批量在线刮削（未启用/进行中服务端返回 400，由错误条提示）。 */
    fun startScrape(missingOnly: Boolean, limit: Int) {
        viewModelScope.launch {
            try {
                api.videoScrape(missingOnly, limit)
                _state.update {
                    it.copy(
                        scrape = (it.scrape ?: VideoScrapeStatus()).copy(
                            running = true,
                            done = 0,
                            failed = 0,
                        ),
                    )
                }
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "启动刮削失败") }
            }
            refreshLibrary()
        }
    }

    /** 手动触发重扫（进行中服务端返回 409，用错误条提示）。 */
    fun rescanLibrary() {
        viewModelScope.launch {
            try {
                api.videoRescan()
                _state.update { it.copy(library = it.library?.copy(scanning = true, progress = 0)) }
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "触发扫描失败") }
            }
            refreshLibrary()
        }
    }

    fun loadMore() {
        val current = _state.value
        if (current.loading || current.loadingMore) return
        if (current.videoQuery.trim() != loadedVideoQuery && current.kind.isEmpty()) return
        if (current.audioQuery.trim() != loadedAudioQuery && current.kind == "audio") return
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

    /** 标记已看/未看（影视/剧集/音乐）；同时同步列表与剧集详情里的该条目。 */
    fun setWatched(item: VideoItem, watched: Boolean) {
        viewModelScope.launch {
            try {
                api.saveProgress(
                    item = item,
                    positionMs = if (watched) item.durationMs else 0L,
                    durationMs = item.durationMs,
                    watched = watched,
                )
                val targetWatched = watched
                _state.update { state ->
                    fun VideoItem.updated(): VideoItem =
                        if (id == item.id && kind == item.kind) {
                            copy(
                                watched = targetWatched,
                                positionMs = if (targetWatched) durationMs else 0L,
                            )
                        } else {
                            this
                        }
                    state.copy(
                        items = state.items.map { it.updated() },
                        seriesDetail = state.seriesDetail?.let { detail ->
                            detail.copy(episodes = detail.episodes.map { it.updated() })
                        },
                    )
                }
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "标记失败") }
            }
        }
    }

    /** 批量标记剧集全部集已看/未看；逐集上报，失败集保留原状态。 */
    fun setEpisodesWatched(episodes: List<VideoItem>, watched: Boolean) {
        if (episodes.isEmpty()) return
        viewModelScope.launch {
            val failedKeys = mutableSetOf<String>()
            var firstError: String? = null
            for (ep in episodes) {
                try {
                    api.saveProgress(
                        item = ep,
                        positionMs = if (watched) ep.durationMs else 0L,
                        durationMs = ep.durationMs,
                        watched = watched,
                    )
                } catch (e: Exception) {
                    failedKeys.add("${ep.kind}:${ep.id}")
                    if (firstError == null) firstError = e.message
                }
            }
            val episodeKeys = episodes.map { "${it.kind}:${it.id}" }.toSet()
            val targetWatched = watched
            _state.update { state ->
                fun VideoItem.updated(): VideoItem {
                    val key = "$kind:$id"
                    if (key in failedKeys || key !in episodeKeys) return this
                    return copy(
                        watched = targetWatched,
                        positionMs = if (targetWatched) durationMs else 0L,
                    )
                }
                state.copy(
                    items = state.items.map { it.updated() },
                    seriesDetail = state.seriesDetail?.let { detail ->
                        detail.copy(episodes = detail.episodes.map { it.updated() })
                    },
                    error = if (failedKeys.isNotEmpty()) {
                        "标记失败 ${failedKeys.size} 集" + (firstError?.let { "：$it" } ?: "")
                    } else {
                        state.error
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
        val videoQuery = current.videoQuery.trim()
        val videoSort = current.videoSort
        val videoGenre = current.videoGenre
        val videoYear = current.videoYear
        val audioQuery = current.audioQuery.trim()
        val rootFilter = current.rootFilter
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
                    val list = api.videoSeries(
                        limit = 200,
                        sort = current.seriesSort.ifEmpty { null },
                        q = current.seriesQuery.trim().ifEmpty { null },
                        root = rootFilter,
                    )
                    _state.update {
                        if (it.kind.isNotEmpty() || it.videoFilter != "series" ||
                            it.seriesKey != null ||
                            it.seriesQuery.trim() != current.seriesQuery.trim() ||
                            it.seriesSort != current.seriesSort ||
                            it.rootFilter != rootFilter
                        ) {
                            return@update it
                        }
                        it.copy(loading = false, loadingMore = false, series = list)
                    }
                } else if (audioShortcutMode) {
                    val items = when (audioFilter) {
                        "recent" -> api.videosRecent("audio")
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
                        "recent" -> api.videosRecent("")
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
                    val albums = api.audioAlbums(groupBy, rootFilter)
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
                    val page = api.videos(
                        kind = kind,
                        offset = offset,
                        limit = PAGE_SIZE,
                        q = if (kind == "audio") audioQuery else videoQuery,
                        sort = if (kind == "audio") null else videoSort,
                        album = album,
                        artist = artist,
                        genre = if (kind == "audio") null else videoGenre,
                        year = if (kind == "audio") 0 else videoYear,
                        root = rootFilter,
                    )
                    nextOffset = offset + page.items.size
                    loadedVideoQuery = videoQuery
                    loadedAudioQuery = audioQuery
                    _state.update {
                        if (it.kind != kind || it.audioGroupBy != groupBy ||
                            it.groupKey != groupKey || it.audioFilter != audioFilter ||
                            it.videoQuery.trim() != videoQuery || it.videoSort != videoSort ||
                            it.videoGenre != videoGenre || it.videoYear != videoYear ||
                            it.audioQuery.trim() != audioQuery || it.rootFilter != rootFilter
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
