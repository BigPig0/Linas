package com.linas.client.ui.videos

import android.net.Uri
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.widthIn
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.media3.common.C
import androidx.media3.common.MediaItem
import androidx.media3.common.PlaybackException
import androidx.media3.common.Player
import androidx.media3.common.util.UnstableApi
import androidx.media3.datasource.okhttp.OkHttpDataSource
import androidx.media3.exoplayer.ExoPlayer
import androidx.media3.exoplayer.source.DefaultMediaSourceFactory
import androidx.media3.ui.PlayerView
import com.linas.api.AudioTrack
import com.linas.api.VideoDetail
import com.linas.api.VideoItem
import com.linas.client.R
import kotlinx.coroutines.delay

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

    // 详情：字幕清单与容器音轨
    LaunchedEffect(item.kind, item.id) {
        detail = runCatching { viewModel.detail(item) }.getOrNull()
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
                            modifier = Modifier.widthIn(max = 80.dp),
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
                            modifier = Modifier.widthIn(max = 80.dp),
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
