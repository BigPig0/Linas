package com.linas.client.ui.videos

import android.content.Context
import android.content.Intent
import android.net.Uri
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.Info
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import coil.compose.AsyncImage
import androidx.compose.ui.viewinterop.AndroidView
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.media3.common.C
import androidx.media3.common.MediaItem
import androidx.media3.common.PlaybackException
import androidx.media3.common.Player
import androidx.media3.common.util.UnstableApi
import androidx.media3.datasource.okhttp.OkHttpDataSource
import androidx.media3.exoplayer.ExoPlayer
import androidx.media3.exoplayer.source.DefaultMediaSourceFactory
import androidx.media3.ui.PlayerView
import com.linas.api.AudioLyrics
import com.linas.api.AudioTrack
import com.linas.api.ScrapeCandidate
import com.linas.api.VideoDetail
import com.linas.api.VideoDiscover
import com.linas.api.VideoItem
import com.linas.client.R
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

/**
 * 全屏播放。原文件流（服务端 Range/206）优先；容器或音轨浏览器解不了时
 * 自动切到 `/api/videos/transcode`（H.264 + AAC），并从当前位置续播。
 */
@androidx.annotation.OptIn(UnstableApi::class)
@Composable
fun PlayerScreen(
    item: VideoItem,
    viewModel: VideosViewModel,
    onClose: () -> Unit,
) {
    val context = LocalContext.current
    // 播放列表上下文（上一首/下一首、单曲结束自动续播）
    val uiState by viewModel.state.collectAsStateWithLifecycle()
    val playlistIndex = uiState.items.indexOfFirst { it.id == item.id && it.kind == item.kind }
    val hasPrev = playlistIndex > 0
    val hasNext = playlistIndex >= 0 && playlistIndex < uiState.items.lastIndex
    var detail by remember(item.kind, item.id) { mutableStateOf<VideoDetail?>(null) }
    var lastPosition by remember(item.kind, item.id) {
        mutableLongStateOf(item.positionMs ?: 0L)
    }
    var failure by remember(item.kind, item.id) { mutableStateOf<String?>(null) }
    /** 画质档位：0 = 原画直通，其余为转码高度（原文件解不了时自动降到 720）。 */
    var quality by remember(item.kind, item.id) { mutableIntStateOf(0) }
    /** 手动指定的容器音轨流序号；null = 默认音轨。 */
    var audioStream by remember(item.kind, item.id) { mutableStateOf<Int?>(null) }
    /** 字幕下标（[subs] 内，-1 = 关闭）。 */
    var subIndex by remember(item.kind, item.id) { mutableIntStateOf(-1) }
    /** 播放倍速（仅视频；跨集与重启保留，存本机 SharedPreferences）。 */
    val playerPrefs = remember {
        context.getSharedPreferences("linas_player", Context.MODE_PRIVATE)
    }
    var speed by remember(item.kind, item.id) {
        mutableFloatStateOf(playerPrefs.getFloat("speed", 1f).coerceIn(0.5f, 2f))
    }

    // ---- 音乐歌词（LRC 或纯文本；默认显示歌词面板，可切回封面）----
    var lyrics by remember(item.kind, item.id) { mutableStateOf<AudioLyrics?>(null) }
    var lyricsLoading by remember(item.kind, item.id) { mutableStateOf(false) }
    var lyricsNote by remember(item.kind, item.id) { mutableStateOf<String?>(null) }
    var showLyrics by remember(item.kind, item.id) { mutableStateOf(item.kind == "audio") }
    var lyricPos by remember(item.kind, item.id) { mutableLongStateOf(0L) }

    /** 当前条目是否在片单（来自详情，操作成功后才翻转）。 */
    var watchlisted by remember(item.kind, item.id) { mutableStateOf(false) }

    /** 演职员/预告片/相似推荐弹窗。 */
    var discoverOpen by remember(item.kind, item.id) { mutableStateOf(false) }

    /** 音乐播放模式：0 顺序 / 1 循环 / 2 随机 / 3 单曲（播放器会话内保持）。 */
    var audioMode by remember { mutableIntStateOf(0) }

    // 详情：字幕清单、容器音轨、片单状态与下一集
    LaunchedEffect(item.kind, item.id) {
        val info = runCatching { viewModel.detail(item) }.getOrNull()
        detail = info
        if (info != null) watchlisted = info.watchlisted
    }

    val subs = detail?.subtitles.orEmpty().filter { it.webPlayable }
    val tracks = detail?.audioTracks.orEmpty()
    /** 默认音轨浏览器解不了时只转音频（视频直通）。 */
    val copyVideo = item.kind != "audio" &&
        (audioStream != null || detail?.audioUnsupported == true)
    val useTranscode = quality > 0 || audioStream != null || copyVideo

    val sourceFactory = remember {
        DefaultMediaSourceFactory(OkHttpDataSource.Factory(viewModel.httpClient()))
    }
    val exoPlayer = remember(item.kind, item.id) {
        ExoPlayer.Builder(context).setMediaSourceFactory(sourceFactory).build()
    }

    DisposableEffect(exoPlayer) {
        val listener = object : Player.Listener {
            override fun onPlaybackStateChanged(playbackState: Int) {
                // 音乐：按播放模式处理单曲结束（顺序/循环/随机/单曲）
                if (item.kind == "audio" && playbackState == Player.STATE_ENDED) {
                    when (audioMode) {
                        3 -> {
                            exoPlayer.seekTo(0)
                            exoPlayer.play()
                        }
                        2 -> viewModel.playRandom(item)
                        1 -> if (!viewModel.playNeighbor(1)) viewModel.playFirst()
                        else -> viewModel.playNeighbor(1)
                    }
                }
            }

            override fun onPlayerError(error: PlaybackException) {
                if (quality == 0 && item.kind != "audio") {
                    lastPosition = exoPlayer.currentPosition.coerceAtLeast(lastPosition)
                    quality = 720
                } else {
                    failure = "播放失败：${error.errorCodeName}"
                }
            }
        }
        exoPlayer.addListener(listener)
        onDispose {
            viewModel.reportProgress(item, exoPlayer.currentPosition, exoPlayer.duration.coerceAtLeast(0L))
            exoPlayer.removeListener(listener)
            exoPlayer.release()
        }
    }

    LaunchedEffect(speed, exoPlayer) {
        exoPlayer.setPlaybackSpeed(speed)
    }

    // 换源/换字幕都重建 MediaItem：字幕用外挂 VTT（带令牌的 OkHttp 取），
    // 转码流从 0 开始计时，字幕整体平移对齐。
    LaunchedEffect(useTranscode, quality, audioStream, subIndex) {
        val position = exoPlayer.currentPosition
        val start = if (position > 0) position else lastPosition
        lastPosition = start
        val url = if (useTranscode) {
            viewModel.transcodeUrl(
                item,
                maxHeight = if (quality > 0) quality else 720,
                videoCopy = copyVideo,
                audioStream = audioStream,
                startSec = start / 1000,
            )
        } else {
            viewModel.streamUrl(item)
        }
        val builder = MediaItem.Builder().setUri(url)
        subs.getOrNull(subIndex)?.let { sub ->
            val offsetSec = if (useTranscode) start / 1000 else 0L
            builder.setSubtitleConfigurations(
                listOf(
                    MediaItem.SubtitleConfiguration.Builder(
                        Uri.parse(viewModel.subtitleUrl(sub, offsetSec))
                    )
                        .setMimeType("text/vtt")
                        .setLanguage(sub.lang.ifBlank { "und" })
                        .setLabel(sub.name)
                        .setSelectionFlags(C.SELECTION_FLAG_DEFAULT)
                        .build()
                )
            )
        }
        exoPlayer.setMediaItem(builder.build(), start.coerceAtLeast(0L))
        exoPlayer.prepare()
        exoPlayer.playWhenReady = true
    }

    // 音乐：进入播放器时取一次歌词（库里已存的或同名 .lrc）
    LaunchedEffect(item.kind, item.id) {
        if (item.kind != "audio") return@LaunchedEffect
        lyricsLoading = true
        val result = runCatching { viewModel.lyrics(item) }
        lyrics = result.getOrNull()
        lyricsLoading = false
        if (result.isFailure) {
            lyricsNote = "读取歌词失败：" + (result.exceptionOrNull()?.message ?: "未知错误")
        }
    }

    val lyricLines = remember(lyrics?.lyrics) { parseLyrics(lyrics?.lyrics.orEmpty()) }
    val syncedLyrics = (lyricLines.firstOrNull()?.timeMs ?: -1L) >= 0L
    val lyricIndex = currentLyricIndex(lyricLines, lyricPos)

    // 有时间戳的 LRC：歌词面板可见时按 300ms 轮询播放位置高亮当前行
    LaunchedEffect(exoPlayer, showLyrics, syncedLyrics) {
        if (item.kind != "audio" || !showLyrics || !syncedLyrics) return@LaunchedEffect
        while (true) {
            lyricPos = exoPlayer.currentPosition.coerceAtLeast(0L)
            delay(300)
        }
    }

    val coroutineScope = rememberCoroutineScope()
    val searchLyricsOnline: () -> Unit = {
        if (!lyricsLoading && item.kind == "audio") {
            lyricsLoading = true
            lyricsNote = null
            coroutineScope.launch {
                val result = runCatching { viewModel.scrapeLyrics(item) }
                lyricsLoading = false
                val got = result.getOrNull()
                if (got != null && got.lyrics.isNotEmpty()) {
                    lyrics = got
                    lyricsNote = "来源：" + got.source.ifEmpty { "在线" }
                } else {
                    lyricsNote = "没找到匹配的歌词：" +
                        (result.exceptionOrNull()?.message ?: "未知错误")
                }
            }
        }
    }

    val toggleWatchlist: () -> Unit = {
        val target = !watchlisted
        coroutineScope.launch {
            if (runCatching { viewModel.setWatchlist(item.id, target) }.isSuccess) {
                watchlisted = target
            }
        }
    }
    val playNextEpisode: () -> Unit = {
        val nextId = detail?.nextEpisodeId ?: 0L
        if (nextId > 0) {
            coroutineScope.launch {
                val next = runCatching { viewModel.nextEpisode(nextId) }.getOrNull()
                if (next != null) viewModel.replacePlaying(next)
            }
        }
    }

    // 每 10 秒上报一次进度（离开时由 onDispose 再补一次）。
    LaunchedEffect(exoPlayer) {
        while (true) {
            delay(10_000)
            lastPosition = exoPlayer.currentPosition
            if (exoPlayer.isPlaying) {
                viewModel.reportProgress(item, lastPosition, exoPlayer.duration.coerceAtLeast(0L))
            }
        }
    }

    BackHandler { onClose() }

    Box(Modifier.fillMaxSize().background(Color.Black)) {
        AndroidView(
            factory = { ctx ->
                PlayerView(ctx).apply {
                    useController = true
                    setShowBuffering(PlayerView.SHOW_BUFFERING_WHEN_PLAYING)
                    player = exoPlayer
                }
            },
            update = { it.player = exoPlayer },
            modifier = Modifier.fillMaxSize(),
        )

        if (item.kind == "audio") {
            if (showLyrics) {
                if (lyricLines.isNotEmpty()) {
                    LyricsPanel(
                        lines = lyricLines,
                        currentIndex = lyricIndex,
                        modifier = Modifier
                            .align(Alignment.Center)
                            .fillMaxSize()
                            .padding(start = 24.dp, end = 24.dp, top = 88.dp, bottom = 110.dp),
                    )
                } else {
                    Column(
                        modifier = Modifier.align(Alignment.Center).padding(horizontal = 32.dp),
                        horizontalAlignment = Alignment.CenterHorizontally,
                    ) {
                        Icon(
                            painter = painterResource(R.drawable.ic_music_note),
                            contentDescription = null,
                            tint = Color.White,
                            modifier = Modifier.size(56.dp),
                        )
                        Spacer(Modifier.height(12.dp))
                        Text(
                            text = item.title.ifEmpty { "未命名" },
                            color = Color.White,
                            style = MaterialTheme.typography.titleLarge,
                            textAlign = TextAlign.Center,
                        )
                        Spacer(Modifier.height(12.dp))
                        if (lyricsLoading) {
                            CircularProgressIndicator(
                                modifier = Modifier.size(22.dp),
                                color = Color.White,
                                strokeWidth = 2.dp,
                            )
                            Spacer(Modifier.height(8.dp))
                            Text(
                                text = "正在加载歌词…",
                                color = Color.White.copy(alpha = 0.7f),
                                style = MaterialTheme.typography.bodySmall,
                            )
                        } else {
                            Text(
                                text = lyricsNote ?: "暂无歌词",
                                color = Color.White.copy(alpha = 0.7f),
                                style = MaterialTheme.typography.bodyMedium,
                                textAlign = TextAlign.Center,
                            )
                            Spacer(Modifier.height(8.dp))
                            TextButton(onClick = searchLyricsOnline) {
                                Text("在线搜索歌词", color = Color.White)
                            }
                        }
                    }
                }
            } else {
                Column(
                    modifier = Modifier.align(Alignment.Center).padding(horizontal = 32.dp),
                    horizontalAlignment = Alignment.CenterHorizontally,
                ) {
                    Icon(
                        painter = painterResource(R.drawable.ic_music_note),
                        contentDescription = null,
                        tint = Color.White,
                        modifier = Modifier.size(72.dp),
                    )
                    Spacer(Modifier.height(16.dp))
                    Text(
                        text = item.title.ifEmpty { "未命名" },
                        color = Color.White,
                        style = MaterialTheme.typography.titleLarge,
                        textAlign = TextAlign.Center,
                    )
                    val subtitle = listOfNotNull(
                        item.artist?.takeIf { it.isNotBlank() },
                        item.album?.takeIf { it.isNotBlank() },
                    ).joinToString(" · ")
                    if (subtitle.isNotEmpty()) {
                        Text(
                            text = subtitle,
                            color = Color.White.copy(alpha = 0.7f),
                            style = MaterialTheme.typography.bodyMedium,
                            textAlign = TextAlign.Center,
                        )
                    }
                }
            }
        }

        Row(
            modifier = Modifier
                .align(Alignment.TopCenter)
                .fillMaxWidth()
                .background(Color(0x66000000))
                .statusBarsPadding()
                .padding(horizontal = 4.dp, vertical = 4.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            IconButton(onClick = onClose) {
                Icon(Icons.Filled.ArrowBack, contentDescription = "返回", tint = Color.White)
            }
            Column(Modifier.weight(1f)) {
                Text(
                    item.title.ifEmpty { "未命名" },
                    color = Color.White,
                    style = MaterialTheme.typography.bodyLarge,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                item.episodeLabel?.takeIf { it.isNotBlank() }?.let {
                    Text(
                        it,
                        color = Color.White.copy(alpha = 0.7f),
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
            }
            if (item.kind != "audio") {
                TextButton(
                    onClick = toggleWatchlist,
                    contentPadding = PaddingValues(horizontal = 6.dp, vertical = 4.dp),
                ) {
                    Text(
                        text = if (watchlisted) "已加" else "片单",
                        color = Color.White,
                        style = MaterialTheme.typography.labelMedium,
                        maxLines = 1,
                    )
                }
                if ((detail?.nextEpisodeId ?: 0L) > 0) {
                    TextButton(
                        onClick = playNextEpisode,
                        contentPadding = PaddingValues(horizontal = 6.dp, vertical = 4.dp),
                    ) {
                        Text(
                            text = "下一集",
                            color = Color.White,
                            style = MaterialTheme.typography.labelMedium,
                            maxLines = 1,
                        )
                    }
                }
            }
            if (item.kind == "audio") {
                TextButton(
                    onClick = { viewModel.playNeighbor(-1) },
                    enabled = hasPrev,
                    contentPadding = PaddingValues(horizontal = 6.dp, vertical = 4.dp),
                ) {
                    Text(
                        text = "上一首",
                        color = Color.White.copy(alpha = if (hasPrev) 1f else 0.4f),
                        style = MaterialTheme.typography.labelMedium,
                        maxLines = 1,
                    )
                }
                TextButton(
                    onClick = { viewModel.playNeighbor(1) },
                    enabled = hasNext,
                    contentPadding = PaddingValues(horizontal = 6.dp, vertical = 4.dp),
                ) {
                    Text(
                        text = "下一首",
                        color = Color.White.copy(alpha = if (hasNext) 1f else 0.4f),
                        style = MaterialTheme.typography.labelMedium,
                        maxLines = 1,
                    )
                }
                TextButton(
                    onClick = { showLyrics = !showLyrics },
                    contentPadding = PaddingValues(horizontal = 6.dp, vertical = 4.dp),
                ) {
                    Text(
                        text = if (showLyrics) "封面" else "歌词",
                        color = Color.White,
                        style = MaterialTheme.typography.labelMedium,
                        maxLines = 1,
                    )
                }
                TextButton(
                    onClick = { audioMode = (audioMode + 1) % 4 },
                    contentPadding = PaddingValues(horizontal = 6.dp, vertical = 4.dp),
                ) {
                    Text(
                        text = when (audioMode) {
                            1 -> "循环"
                            2 -> "随机"
                            3 -> "单曲"
                            else -> "顺序"
                        },
                        color = Color.White,
                        style = MaterialTheme.typography.labelMedium,
                        maxLines = 1,
                    )
                }
            }
            if (item.kind != "audio") {
                Box {
                    var open by remember { mutableStateOf(false) }
                    TextButton(
                        onClick = { open = true },
                        contentPadding = PaddingValues(horizontal = 6.dp, vertical = 4.dp),
                    ) {
                        Text(
                            text = if (speed == 1f) "倍速" else "${speed}x",
                            color = Color.White,
                            style = MaterialTheme.typography.labelMedium,
                            maxLines = 1,
                        )
                    }
                    DropdownMenu(expanded = open, onDismissRequest = { open = false }) {
                        listOf(0.5f, 0.75f, 1f, 1.25f, 1.5f, 2f).forEach { value ->
                            DropdownMenuItem(
                                text = { Text(if (value == 1f) "1.0x（原速）" else "${value}x") },
                                onClick = {
                                    open = false
                                    speed = value
                                    playerPrefs.edit().putFloat("speed", value).apply()
                                },
                            )
                        }
                    }
                }
                Box {
                    var open by remember { mutableStateOf(false) }
                    TextButton(onClick = { open = true }) {
                        Text(
                            text = if (quality > 0) "${quality}p" else "原画",
                            color = Color.White,
                            style = MaterialTheme.typography.labelMedium,
                            maxLines = 1,
                        )
                    }
                    DropdownMenu(expanded = open, onDismissRequest = { open = false }) {
                        listOf(0 to "原画（直通）", 720 to "720p", 1080 to "1080p")
                            .forEach { (value, label) ->
                                DropdownMenuItem(
                                    text = { Text(label) },
                                    onClick = {
                                        open = false
                                        quality = value
                                    },
                                )
                            }
                    }
                }
            }
            if (subs.isNotEmpty()) {
                Box {
                    var open by remember { mutableStateOf(false) }
                    TextButton(onClick = { open = true }) {
                        Text(
                            text = subs.getOrNull(subIndex)?.name ?: "字幕",
                            color = Color.White,
                            style = MaterialTheme.typography.labelMedium,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.widthIn(max = 72.dp),
                        )
                    }
                    DropdownMenu(expanded = open, onDismissRequest = { open = false }) {
                        DropdownMenuItem(
                            text = { Text("关闭字幕") },
                            onClick = {
                                open = false
                                subIndex = -1
                            },
                        )
                        subs.forEachIndexed { index, sub ->
                            DropdownMenuItem(
                                text = {
                                    Text(
                                        sub.name,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                },
                                onClick = {
                                    open = false
                                    subIndex = index
                                },
                            )
                        }
                    }
                }
            }
            if (tracks.size > 1) {
                Box {
                    var open by remember { mutableStateOf(false) }
                    val selected = audioStream?.let { idx ->
                        tracks.firstOrNull { it.streamIndex == idx }
                    }
                    TextButton(onClick = { open = true }) {
                        Text(
                            text = selected?.let(::audioLabel) ?: "音轨",
                            color = Color.White,
                            style = MaterialTheme.typography.labelMedium,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.widthIn(max = 72.dp),
                        )
                    }
                    DropdownMenu(expanded = open, onDismissRequest = { open = false }) {
                        DropdownMenuItem(
                            text = { Text("默认音轨（自动）") },
                            onClick = {
                                open = false
                                audioStream = null
                            },
                        )
                        tracks.forEach { track ->
                            DropdownMenuItem(
                                text = {
                                    Text(
                                        audioLabel(track),
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                },
                                onClick = {
                                    open = false
                                    audioStream = track.streamIndex
                                },
                            )
                        }
                    }
                }
            }
            if (item.kind != "audio") {
                IconButton(onClick = { discoverOpen = true }) {
                    Icon(
                        Icons.Filled.Info,
                        contentDescription = "演职员与推荐",
                        tint = Color.White,
                    )
                }
            }
        }

        failure?.let {
            Text(
                text = it,
                color = Color(0xFFFF8A80),
                style = MaterialTheme.typography.bodyMedium,
                modifier = Modifier
                    .align(Alignment.BottomCenter)
                    .padding(start = 16.dp, end = 16.dp, bottom = 96.dp),
            )
        }
    }

    if (discoverOpen) {
        DiscoverDialog(
            item = item,
            viewModel = viewModel,
            onDismiss = { discoverOpen = false },
        )
    }
}

/** 歌词面板：同步歌词高亮当前行并自动滚动；纯文本歌词居中可滚。 */
@Composable
private fun LyricsPanel(
    lines: List<LyricLine>,
    currentIndex: Int,
    modifier: Modifier = Modifier,
) {
    val synced = (lines.firstOrNull()?.timeMs ?: -1L) >= 0L
    val listState = rememberLazyListState()
    LaunchedEffect(currentIndex, synced) {
        if (synced && currentIndex >= 0) {
            listState.animateScrollToItem((currentIndex - 2).coerceAtLeast(0))
        }
    }
    Box(modifier, contentAlignment = Alignment.Center) {
        LazyColumn(
            state = listState,
            modifier = Modifier.fillMaxSize(),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.Center,
        ) {
            itemsIndexed(lines) { index, line ->
                val active = synced && index == currentIndex
                Text(
                    text = line.text.ifEmpty { "♪" },
                    color = when {
                        !synced -> Color.White.copy(alpha = 0.88f)
                        active -> Color.White
                        else -> Color.White.copy(alpha = 0.5f)
                    },
                    style = if (active) {
                        MaterialTheme.typography.titleMedium
                    } else {
                        MaterialTheme.typography.bodyMedium
                    },
                    textAlign = TextAlign.Center,
                    modifier = Modifier.fillMaxWidth().padding(vertical = 5.dp),
                )
            }
        }
    }
}

/** 音轨显示名：语言 + 标题 + 编码 + 声道（与 web 播放器一致）。 */
private fun audioLabel(track: AudioTrack): String {
    val lang = when (track.language.lowercase()) {
        "chi", "zho", "zh", "chs" -> "中文"
        "cht" -> "繁体中文"
        "eng", "en" -> "英语"
        "jpn", "ja" -> "日语"
        "kor", "ko" -> "韩语"
        "fre", "fra", "fr" -> "法语"
        "ger", "deu", "de" -> "德语"
        "spa", "es" -> "西班牙语"
        "rus", "ru" -> "俄语"
        "ita", "it" -> "意大利语"
        "por", "pt" -> "葡萄牙语"
        "tha" -> "泰语"
        "vie" -> "越南语"
        else -> ""
    }
    val parts = buildList {
        add(lang.ifEmpty { track.title.ifBlank { "音轨 ${track.streamIndex + 1}" } })
        if (lang.isNotEmpty() && track.title.isNotBlank() && track.title != lang) {
            add(track.title)
        }
        if (track.codec.isNotBlank()) add(track.codec.uppercase())
        when {
            track.channels >= 8 -> add("7.1")
            track.channels >= 6 -> add("5.1")
            track.channels == 2 -> add("立体声")
            track.channels == 1 -> add("单声道")
        }
    }
    return parts.joinToString(" · ")
}

/** 演职员 / 预告片 / 相似推荐（`/api/videos/discover`，服务端未启用刮削时提示失败）。 */
@Composable
private fun DiscoverDialog(
    item: VideoItem,
    viewModel: VideosViewModel,
    onDismiss: () -> Unit,
) {
    var reload by remember { mutableIntStateOf(0) }
    var loading by remember { mutableStateOf(true) }
    var failed by remember { mutableStateOf<String?>(null) }
    var data by remember { mutableStateOf<VideoDiscover?>(null) }
    var note by remember { mutableStateOf<String?>(null) }
    var matchOpen by remember { mutableStateOf(false) }
    val context = LocalContext.current
    val scope = rememberCoroutineScope()

    LaunchedEffect(reload) {
        loading = true
        failed = null
        try {
            data = viewModel.discover(item)
        } catch (e: Exception) {
            failed = e.message ?: "查询失败"
        } finally {
            loading = false
        }
    }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("演职员与推荐") },
        text = {
            Column(Modifier.fillMaxWidth()) {
                if (loading) {
                    LinearProgressIndicator(Modifier.fillMaxWidth())
                }
                note?.let { text ->
                    Spacer(Modifier.height(4.dp))
                    Text(
                        text,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.primary,
                    )
                }
                failed?.let { reason ->
                    Spacer(Modifier.height(6.dp))
                    Text(
                        "无法获取元数据（服务端可能未启用刮削）：$reason",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                }
                data?.let { value ->
                    Column(
                        Modifier
                            .fillMaxWidth()
                            .heightIn(max = 420.dp)
                            .verticalScroll(rememberScrollState()),
                    ) {
                        if (value.cast.isNotEmpty()) {
                            Text("演职员", style = MaterialTheme.typography.bodyMedium)
                            value.cast.forEach { member ->
                                val role = member.role.takeIf { it.isNotBlank() }
                                    ?.let { "（饰 $it）" }
                                    .orEmpty()
                                Text(
                                    member.name + role,
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.outline,
                                    maxLines = 2,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }
                        }
                        value.trailer?.let { trailer ->
                            TextButton(onClick = {
                                runCatching {
                                    context.startActivity(
                                        Intent(Intent.ACTION_VIEW, Uri.parse(trailer.url))
                                    )
                                }
                            }) {
                                Text("预告片：${trailer.name.ifBlank { "YouTube" }}")
                            }
                        }
                        if (value.similar.isNotEmpty()) {
                            Spacer(Modifier.height(4.dp))
                            Text("相似推荐", style = MaterialTheme.typography.bodyMedium)
                            value.similar.forEach { similar ->
                                Row(
                                    modifier = Modifier.fillMaxWidth().padding(vertical = 3.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                ) {
                                    AsyncImage(
                                        model = similar.poster,
                                        contentDescription = null,
                                        modifier = Modifier.width(40.dp).height(56.dp),
                                    )
                                    Spacer(Modifier.width(8.dp))
                                    Column(Modifier.weight(1f)) {
                                        Text(
                                            similar.title,
                                            style = MaterialTheme.typography.bodyMedium,
                                            maxLines = 2,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                        val meta = buildList {
                                            if (similar.year > 0) add(similar.year.toString())
                                            if (similar.rating > 0) add("★ %.1f".format(similar.rating))
                                        }.joinToString(" · ")
                                        if (meta.isNotEmpty()) {
                                            Text(
                                                meta,
                                                style = MaterialTheme.typography.bodySmall,
                                                color = MaterialTheme.colorScheme.outline,
                                            )
                                        }
                                    }
                                }
                            }
                        }
                        if (value.cast.isEmpty() &&
                            value.trailer == null &&
                            value.similar.isEmpty()
                        ) {
                            Text(
                                "没有可展示的元数据",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.outline,
                            )
                        }
                    }
                }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("关闭") } },
        dismissButton = {
            Row {
                TextButton(onClick = {
                    scope.launch {
                        note = "正在刷新当前条目元数据…"
                        runCatching { viewModel.scrapeItem(item) }
                            .onSuccess { note = "已开始重新刮削，稍后重新打开可看到更新" }
                            .onFailure { note = "刷新失败：${it.message ?: "未知错误"}" }
                    }
                }) { Text("刷新元数据") }
                TextButton(onClick = { matchOpen = true }) { Text("手动匹配…") }
            }
        },
    )

    if (matchOpen) {
        MatchDialog(
            item = item,
            viewModel = viewModel,
            onApplied = {
                note = "已应用所选元数据"
                reload += 1
            },
            onDismiss = { matchOpen = false },
        )
    }
}

/** 手动匹配元数据：按名称/年份搜索 TMDB 候选并应用（剧集=整剧所有集）。 */
@Composable
private fun MatchDialog(
    item: VideoItem,
    viewModel: VideosViewModel,
    onApplied: () -> Unit,
    onDismiss: () -> Unit,
) {
    var query by remember {
        mutableStateOf(
            item.seriesName?.takeIf { it.isNotBlank() } ?: item.title
        )
    }
    var yearText by remember { mutableStateOf(if (item.year > 0) item.year.toString() else "") }
    var searching by remember { mutableStateOf(false) }
    var applying by remember { mutableStateOf(false) }
    var searched by remember { mutableStateOf(false) }
    var error by remember { mutableStateOf<String?>(null) }
    var message by remember { mutableStateOf<String?>(null) }
    var results by remember { mutableStateOf<List<ScrapeCandidate>>(emptyList()) }
    val scope = rememberCoroutineScope()

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("手动匹配元数据") },
        text = {
            Column(Modifier.fillMaxWidth()) {
                OutlinedTextField(
                    value = query,
                    onValueChange = { query = it },
                    label = { Text("名称") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                Spacer(Modifier.height(6.dp))
                OutlinedTextField(
                    value = yearText,
                    onValueChange = { value ->
                        yearText = value.filter { it.isDigit() }.take(4)
                    },
                    label = { Text("年份（可选）") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                Spacer(Modifier.height(6.dp))
                Button(
                    onClick = {
                        scope.launch {
                            searching = true
                            error = null
                            message = null
                            results = emptyList()
                            searched = false
                            try {
                                results = viewModel.scrapeSearch(
                                    item,
                                    query,
                                    yearText.toIntOrNull() ?: 0,
                                )
                            } catch (e: Exception) {
                                error = e.message ?: "搜索失败"
                            } finally {
                                searching = false
                                searched = true
                            }
                        }
                    },
                    enabled = !searching && !applying && query.isNotBlank(),
                ) { Text(if (searching) "搜索中…" else "搜索") }

                if (searching || applying) {
                    Spacer(Modifier.height(4.dp))
                    LinearProgressIndicator(Modifier.fillMaxWidth())
                }
                error?.let { reason ->
                    Spacer(Modifier.height(4.dp))
                    Text(
                        "失败：$reason",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                }
                message?.let { text ->
                    Spacer(Modifier.height(4.dp))
                    Text(
                        text,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.primary,
                    )
                }
                if (searched && !searching && results.isEmpty() && error == null) {
                    Spacer(Modifier.height(4.dp))
                    Text(
                        "没有找到候选，换个名称或去掉年份再试",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                }

                Column(
                    Modifier
                        .fillMaxWidth()
                        .heightIn(max = 300.dp)
                        .verticalScroll(rememberScrollState()),
                ) {
                    results.forEach { candidate ->
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clickable(enabled = !applying && !searching) {
                                    scope.launch {
                                        applying = true
                                        error = null
                                        message = null
                                        try {
                                            val result = viewModel.scrapeApply(item, candidate.id)
                                            if (result.ok) {
                                                message = "已更新 ${result.updated} 个条目"
                                                onApplied()
                                            } else {
                                                error = "没有可更新的条目"
                                            }
                                        } catch (e: Exception) {
                                            error = e.message ?: "应用失败"
                                        } finally {
                                            applying = false
                                        }
                                    }
                                }
                                .padding(vertical = 4.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            AsyncImage(
                                model = candidate.posterUrl,
                                contentDescription = null,
                                modifier = Modifier.width(40.dp).height(56.dp),
                            )
                            Spacer(Modifier.width(8.dp))
                            Column(Modifier.weight(1f)) {
                                Text(
                                    candidate.title,
                                    style = MaterialTheme.typography.bodyMedium,
                                    maxLines = 2,
                                    overflow = TextOverflow.Ellipsis,
                                )
                                candidate.originalTitle?.takeIf {
                                    it.isNotBlank() && it != candidate.title
                                }?.let { original ->
                                    Text(
                                        original,
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.outline,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                                val meta = buildList {
                                    if (candidate.year > 0) add(candidate.year.toString())
                                    if (candidate.rating > 0) {
                                        add("★ %.1f".format(candidate.rating))
                                    }
                                }.joinToString(" · ")
                                if (meta.isNotEmpty()) {
                                    Text(
                                        meta,
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.outline,
                                    )
                                }
                                candidate.overview?.takeIf { it.isNotBlank() }?.let { plot ->
                                    Text(
                                        plot,
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.outline,
                                        maxLines = 2,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                            }
                        }
                    }
                }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("关闭") } },
    )
}
