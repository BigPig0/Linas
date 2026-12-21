package com.linas.client.ui.media

import androidx.compose.foundation.background
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.FilterChip
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import androidx.media3.common.MediaItem as ExoMediaItem
import androidx.media3.common.PlaybackException
import androidx.media3.common.Player
import androidx.media3.common.util.UnstableApi
import androidx.media3.datasource.okhttp.OkHttpDataSource
import androidx.media3.exoplayer.ExoPlayer
import androidx.media3.exoplayer.source.DefaultMediaSourceFactory
import androidx.media3.ui.PlayerView
import com.linas.api.MediaItem

/**
 * 相册里的录像播放：直接播原文件（`/api/media/file`，支持 Range/206）。
 * 复用带令牌的 OkHttp，容器/编码解不了时只提示错误（不做转码）。
 */
@androidx.annotation.OptIn(UnstableApi::class)
@Composable
fun MediaVideoDialog(
    item: MediaItem,
    url: String,
    httpClient: okhttp3.OkHttpClient,
    remuxBusy: Boolean,
    onRemux: () -> Unit,
    onCompress: (maxHeight: Int, videoKbps: Int, audioKbps: Int) -> Unit,
    onDownload: () -> Unit,
    onClose: () -> Unit,
) {
    val context = LocalContext.current
    var failure by remember(item.path) { mutableStateOf<String?>(null) }
    var compressOpen by remember(item.path) { mutableStateOf(false) }
    val exoPlayer = remember(item.path) {
        ExoPlayer.Builder(context)
            .setMediaSourceFactory(DefaultMediaSourceFactory(OkHttpDataSource.Factory(httpClient)))
            .build()
    }

    DisposableEffect(exoPlayer) {
        val listener = object : Player.Listener {
            override fun onPlayerError(error: PlaybackException) {
                failure = "播放失败：${error.errorCodeName}"
            }
        }
        exoPlayer.addListener(listener)
        onDispose {
            exoPlayer.removeListener(listener)
            exoPlayer.release()
        }
    }

    LaunchedEffect(url) {
        exoPlayer.setMediaItem(ExoMediaItem.fromUri(url))
        exoPlayer.prepare()
        exoPlayer.playWhenReady = true
    }

    Dialog(
        onDismissRequest = onClose,
        properties = DialogProperties(
            usePlatformDefaultWidth = false,
            decorFitsSystemWindows = false,
        ),
    ) {
        Box(Modifier.fillMaxSize().background(Color.Black)) {
            AndroidView(
                factory = { ctx ->
                    PlayerView(ctx).apply {
                        useController = true
                        player = exoPlayer
                    }
                },
                update = { it.player = exoPlayer },
                modifier = Modifier.fillMaxSize(),
            )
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
                Text(
                    text = item.name.ifEmpty { "未命名" },
                    color = Color.White,
                    style = MaterialTheme.typography.bodyMedium,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                if (remuxBusy) {
                    Text(
                        text = "后台处理中",
                        color = Color(0xFFFFD54F),
                        style = MaterialTheme.typography.labelSmall,
                    )
                }
                TextButton(onClick = onDownload) {
                    Text("下载", color = Color.White)
                }
                TextButton(onClick = onRemux, enabled = !remuxBusy) {
                    Text("转封装", color = if (remuxBusy) Color.Gray else Color.White)
                }
                TextButton(
                    onClick = { compressOpen = true },
                    enabled = !remuxBusy,
                ) {
                    Text("压缩…", color = if (remuxBusy) Color.Gray else Color.White)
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

    if (compressOpen) {
        CompressDialog(
            onDismiss = { compressOpen = false },
            onConfirm = { maxHeight, videoKbps, audioKbps ->
                compressOpen = false
                onCompress(maxHeight, videoKbps, audioKbps)
            },
        )
    }
}

/** 压缩为 MP4：选择最大高度与视频/音频码率（输出 `<主名>.compressed.mp4`，不覆盖已有文件）。 */
@Composable
private fun CompressDialog(
    onDismiss: () -> Unit,
    onConfirm: (maxHeight: Int, videoKbps: Int, audioKbps: Int) -> Unit,
) {
    val heights = listOf(480 to "480p", 720 to "720p", 1080 to "1080p", 0 to "原高")
    var maxHeight by remember { mutableIntStateOf(720) }
    var videoText by remember { mutableStateOf("2000") }
    var audioText by remember { mutableStateOf("128") }
    val videoKbps = videoText.toIntOrNull()
    val audioKbps = audioText.toIntOrNull()
    val videoValid = videoKbps != null && videoKbps in 200..20000
    val audioValid = audioKbps != null && audioKbps in 32..512

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("压缩为 MP4") },
        text = {
            Column(Modifier.fillMaxWidth()) {
                Text(
                    "使用 H.264 + AAC 重编码，输出 <主名>.compressed.mp4（不覆盖原文件）",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
                Spacer(Modifier.height(8.dp))
                Text("最大高度", style = MaterialTheme.typography.bodyMedium)
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                ) {
                    heights.forEach { (value, label) ->
                        FilterChip(
                            selected = maxHeight == value,
                            onClick = { maxHeight = value },
                            label = { Text(label) },
                            modifier = Modifier.padding(end = 6.dp),
                        )
                    }
                }
                Spacer(Modifier.height(6.dp))
                OutlinedTextField(
                    value = videoText,
                    onValueChange = { videoText = it.filter(Char::isDigit).take(5) },
                    label = { Text("视频码率（200–20000 kbps）") },
                    singleLine = true,
                    isError = videoText.isNotEmpty() && !videoValid,
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                    modifier = Modifier.fillMaxWidth(),
                )
                Spacer(Modifier.height(6.dp))
                OutlinedTextField(
                    value = audioText,
                    onValueChange = { audioText = it.filter(Char::isDigit).take(3) },
                    label = { Text("音频码率（32–512 kbps）") },
                    singleLine = true,
                    isError = audioText.isNotEmpty() && !audioValid,
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                    modifier = Modifier.fillMaxWidth(),
                )
            }
        },
        confirmButton = {
            TextButton(
                onClick = {
                    if (videoKbps != null && audioKbps != null) {
                        onConfirm(maxHeight, videoKbps, audioKbps)
                    }
                },
                enabled = videoValid && audioValid,
            ) { Text("开始压缩") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("取消") }
        },
    )
}
