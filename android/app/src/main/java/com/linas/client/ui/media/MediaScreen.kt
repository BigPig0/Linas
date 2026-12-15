package com.linas.client.ui.media

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.GridItemSpan
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.itemsIndexed
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.pager.HorizontalPager
import androidx.compose.foundation.pager.rememberPagerState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.Favorite
import androidx.compose.material.icons.filled.FavoriteBorder
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material3.FilterChip
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import coil.compose.AsyncImage
import com.linas.api.MediaItem
import com.linas.api.MediaPerson
import com.linas.client.ui.videos.formatDuration
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

@Composable
fun MediaScreen(viewModel: MediaViewModel = viewModel(factory = MediaViewModel.Factory)) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }
    var playing by remember { mutableStateOf<MediaItem?>(null) }
    val imageItems = remember(state.items) { state.items.filterNot(::isVideoItem) }

    LaunchedEffect(state.error) {
        state.error?.let {
            snackbar.showSnackbar(it)
            viewModel.consumeError()
        }
    }

    LaunchedEffect(state.message) {
        state.message?.let {
            snackbar.showSnackbar(it)
            viewModel.consumeMessage()
        }
    }

    Box(Modifier.fillMaxSize()) {
        Column(Modifier.fillMaxSize()) {
            LazyRow(
                modifier = Modifier.fillMaxWidth(),
                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 8.dp),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                item {
                    FilterChip(
                        selected = state.favorites,
                        onClick = viewModel::toggleFavorites,
                        label = { Text("收藏") },
                    )
                }
                if (!state.favorites) {
                    item {
                        FilterChip(
                            selected = state.kind == "image",
                            onClick = { viewModel.selectKind("image") },
                            label = { Text("照片") },
                        )
                    }
                    item {
                        FilterChip(
                            selected = state.kind == "video",
                            onClick = { viewModel.selectKind("video") },
                            label = { Text("视频") },
                        )
                    }
                    item {
                        FilterChip(
                            selected = state.selectedLib == null,
                            onClick = { viewModel.selectLib(null) },
                            label = { Text("全部") },
                        )
                    }
                    item {
                        FilterChip(
                            selected = state.groupByMonth,
                            onClick = viewModel::toggleGroup,
                            label = { Text("按月") },
                        )
                    }
                    items(state.libs, key = { it.id }) { lib ->
                        FilterChip(
                            selected = state.selectedLib == lib.id,
                            onClick = { viewModel.selectLib(lib.id) },
                            label = {
                                Text(
                                    "${lib.name} · ${lib.count}",
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            },
                        )
                    }
                } else if (state.tags.isNotEmpty()) {
                    item {
                        FilterChip(
                            selected = state.tag == null,
                            onClick = { viewModel.selectTag(null) },
                            label = { Text("全部标签") },
                        )
                    }
                    item {
                        FilterChip(
                            selected = state.tag == "-",
                            onClick = { viewModel.selectTag("-") },
                            label = { Text("默认") },
                        )
                    }
                    items(state.tags, key = { it.tag }) { tag ->
                        FilterChip(
                            selected = state.tag == tag.tag,
                            onClick = { viewModel.selectTag(tag.tag) },
                            label = { Text("${tag.tag} · ${tag.count}") },
                        )
                    }
                }
            }

            if (!state.favorites && state.people.isNotEmpty()) {
                LazyRow(
                    modifier = Modifier.fillMaxWidth(),
                    contentPadding = PaddingValues(horizontal = 12.dp),
                    horizontalArrangement = Arrangement.spacedBy(12.dp),
                ) {
                    items(state.people, key = { it.id }) { person ->
                        PersonCell(
                            person = person,
                            thumbUrl = viewModel.personThumb(person),
                            selected = state.selectedPerson == person.id,
                            onClick = {
                                viewModel.selectPerson(
                                    if (state.selectedPerson == person.id) null else person.id
                                )
                            },
                        )
                    }
                }
            }

            if (state.loading) {
                LinearProgressIndicator(Modifier.fillMaxWidth())
            }

            when {
                state.items.isEmpty() && !state.loading -> {
                    Box(
                        Modifier.weight(1f).fillMaxWidth(),
                        contentAlignment = Alignment.Center,
                    ) {
                        Text(
                            when {
                                state.favorites -> "暂无收藏"
                                state.kind == "video" -> "暂无录像"
                                else -> "暂无照片"
                            },
                            color = MaterialTheme.colorScheme.outline,
                        )
                    }
                }
                else -> {
                    LazyVerticalGrid(
                        columns = GridCells.Fixed(3),
                        modifier = Modifier.weight(1f).fillMaxWidth(),
                        contentPadding = PaddingValues(2.dp),
                        horizontalArrangement = Arrangement.spacedBy(2.dp),
                        verticalArrangement = Arrangement.spacedBy(2.dp),
                    ) {
                        if (state.groupByMonth) {
                            monthSections(state.items).forEach { (label, indexes) ->
                                item(key = "month_$label", span = { GridItemSpan(maxLineSpan) }) {
                                    Text(
                                        label,
                                        style = MaterialTheme.typography.titleSmall,
                                        modifier = Modifier.padding(
                                            start = 10.dp, top = 10.dp, bottom = 2.dp,
                                        ),
                                    )
                                }
                                items(indexes, key = { state.items[it].path }) { index ->
                                    val item = state.items[index]
                                    ThumbCell(
                                        item = item,
                                        thumbUrl = viewModel.thumbUrl(item),
                                        isVideo = isVideoItem(item),
                                        onClick = {
                                            if (isVideoItem(item)) {
                                                playing = item
                                            } else {
                                                val idx = indexOfImage(imageItems, item)
                                                if (idx >= 0) viewModel.openViewer(idx)
                                            }
                                        },
                                        onNearEnd = {
                                            if (index >= state.items.lastIndex - 6) {
                                                viewModel.loadMore()
                                            }
                                        },
                                    )
                                }
                            }
                        } else {
                            itemsIndexed(state.items, key = { _, item -> item.path }) { index, item ->
                                ThumbCell(
                                    item = item,
                                    thumbUrl = viewModel.thumbUrl(item),
                                    isVideo = isVideoItem(item),
                                    onClick = {
                                        if (isVideoItem(item)) {
                                            playing = item
                                        } else {
                                            val idx = indexOfImage(imageItems, item)
                                            if (idx >= 0) viewModel.openViewer(idx)
                                        }
                                    },
                                    onNearEnd = {
                                        if (index >= state.items.lastIndex - 6) viewModel.loadMore()
                                    },
                                )
                            }
                        }
                    }
                }
            }
        }

        SnackbarHost(
            hostState = snackbar,
            modifier = Modifier.align(Alignment.BottomCenter).padding(16.dp),
        )
    }

    playing?.let { item ->
        MediaVideoDialog(
            item = item,
            url = viewModel.fileUrl(item),
            httpClient = viewModel.httpClient(),
            onClose = { playing = null },
        )
    }

    state.viewerIndex?.let { start ->
        PhotoViewer(
            items = imageItems,
            startIndex = start,
            urlOf = viewModel::fileUrl,
            onToggleFavorite = viewModel::toggleFavorite,
            onClose = viewModel::closeViewer,
        )
    }
}

@Composable
private fun PersonCell(
    person: MediaPerson,
    thumbUrl: String?,
    selected: Boolean,
    onClick: () -> Unit,
) {
    Column(
        horizontalAlignment = Alignment.CenterHorizontally,
        modifier = Modifier
            .clickable(onClick = onClick)
            .padding(horizontal = 2.dp, vertical = 4.dp),
    ) {
        Box(
            modifier = Modifier
                .size(56.dp)
                .clip(CircleShape)
                .background(MaterialTheme.colorScheme.surfaceVariant)
                .then(
                    if (selected) {
                        Modifier.border(2.dp, MaterialTheme.colorScheme.primary, CircleShape)
                    } else {
                        Modifier
                    }
                ),
            contentAlignment = Alignment.Center,
        ) {
            if (thumbUrl != null) {
                AsyncImage(
                    model = thumbUrl,
                    contentDescription = person.name,
                    contentScale = ContentScale.Crop,
                    modifier = Modifier.fillMaxSize(),
                )
            } else {
                Text(
                    person.name.take(1),
                    style = MaterialTheme.typography.titleMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
        Text(
            person.name.ifEmpty { "未命名" },
            style = MaterialTheme.typography.labelSmall,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
            textAlign = TextAlign.Center,
            modifier = Modifier
                .width(64.dp)
                .padding(top = 4.dp),
        )
    }
}

@Composable
private fun ThumbCell(
    item: MediaItem,
    thumbUrl: String?,
    isVideo: Boolean,
    onClick: () -> Unit,
    onNearEnd: () -> Unit,
) {
    LaunchedEffect(Unit) { onNearEnd() }

    Box(
        modifier = Modifier
            .aspectRatio(1f)
            .background(MaterialTheme.colorScheme.surfaceVariant)
            .clickable(onClick = onClick),
    ) {
        if (thumbUrl != null) {
            AsyncImage(
                model = thumbUrl,
                contentDescription = item.name,
                contentScale = ContentScale.Crop,
                modifier = Modifier.fillMaxSize(),
            )
        } else if (!isVideo) {
            Text(
                item.format.uppercase(),
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.outline,
                modifier = Modifier.align(Alignment.Center),
            )
        }
        if (isVideo) {
            Icon(
                Icons.Filled.PlayArrow,
                contentDescription = "播放",
                tint = Color.White,
                modifier = Modifier
                    .align(Alignment.Center)
                    .size(36.dp)
                    .background(Color(0x66000000), CircleShape)
                    .padding(4.dp),
            )
            val duration = formatDuration(item.duration)
            if (duration.isNotEmpty()) {
                Text(
                    duration,
                    color = Color.White,
                    style = MaterialTheme.typography.labelSmall,
                    modifier = Modifier
                        .align(Alignment.BottomEnd)
                        .padding(4.dp)
                        .background(Color(0x99000000))
                        .padding(horizontal = 4.dp, vertical = 1.dp),
                )
            }
        }
    }
}

@Composable
private fun PhotoViewer(
    items: List<MediaItem>,
    startIndex: Int,
    urlOf: (MediaItem) -> String,
    onToggleFavorite: (MediaItem) -> Unit,
    onClose: () -> Unit,
) {
    if (items.isEmpty()) return
    val pagerState = rememberPagerState(
        initialPage = startIndex.coerceIn(0, items.lastIndex),
        pageCount = { items.size },
    )

    Dialog(
        onDismissRequest = onClose,
        properties = DialogProperties(usePlatformDefaultWidth = false),
    ) {
        Box(Modifier.fillMaxSize().background(Color.Black)) {
            HorizontalPager(state = pagerState, modifier = Modifier.fillMaxSize()) { page ->
                val item = items.getOrNull(page) ?: return@HorizontalPager
                AsyncImage(
                    model = urlOf(item),
                    contentDescription = item.name,
                    contentScale = ContentScale.Fit,
                    modifier = Modifier.fillMaxSize(),
                )
            }
            Row(
                modifier = Modifier
                    .align(Alignment.TopCenter)
                    .fillMaxWidth()
                    .background(Color(0x66000000))
                    .padding(horizontal = 4.dp, vertical = 4.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                IconButton(onClick = onClose) {
                    Icon(Icons.Filled.Close, contentDescription = "关闭", tint = Color.White)
                }
                Text(
                    text = items.getOrNull(pagerState.currentPage)?.name.orEmpty(),
                    color = Color.White,
                    style = MaterialTheme.typography.bodyMedium,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                val current = items.getOrNull(pagerState.currentPage)
                IconButton(onClick = { current?.let(onToggleFavorite) }) {
                    Icon(
                        imageVector = if (current?.favorite == true) {
                            Icons.Filled.Favorite
                        } else {
                            Icons.Filled.FavoriteBorder
                        },
                        contentDescription = if (current?.favorite == true) "取消收藏" else "收藏",
                        tint = if (current?.favorite == true) Color(0xFFFF6B81) else Color.White,
                    )
                }
                Spacer(Modifier.width(8.dp))
                Text(
                    text = "${pagerState.currentPage + 1}/${items.size}",
                    color = Color.White,
                    style = MaterialTheme.typography.bodySmall,
                    modifier = Modifier.padding(end = 12.dp),
                )
            }
        }
    }
}

/** 按月份分段（连续切分，滚动加载翻页时同一月份会自动接上）。 */
internal fun monthSections(items: List<MediaItem>): List<Pair<String, List<Int>>> {
    val out = mutableListOf<Pair<String, MutableList<Int>>>()
    items.forEachIndexed { index, item ->
        val label = monthLabel(item)
        val last = out.lastOrNull()
        if (last == null || last.first != label) {
            out.add(label to mutableListOf(index))
        } else {
            last.second.add(index)
        }
    }
    return out
}

private val monthFormat = SimpleDateFormat("yyyy年M月", Locale.getDefault())

/** 优先拍摄时间，缺省用修改时间；都没有归入「未知时间」。 */
private fun monthLabel(item: MediaItem): String {
    val seconds = if (item.taken > 0) item.taken else item.mtime
    return if (seconds > 0) {
        monthFormat.format(Date(seconds * 1000))
    } else {
        "未知时间"
    }
}

private val VIDEO_FORMATS = setOf(
    "mp4", "mkv", "mov", "avi", "webm", "flv", "ts", "m4v", "wmv", "mpg", "mpeg", "3gp",
)

/**
 * 录像判断：列表接口给 `kind`，收藏列表不带 `kind`，只能按扩展名兜底。
 * 是录像的缩略图加播放角标，点击走 ExoPlayer 原文件播放而不是看图器。
 */
internal fun isVideoItem(item: MediaItem): Boolean =
    item.kind == "video" ||
        (item.kind.isEmpty() && item.format.lowercase() in VIDEO_FORMATS)

private fun indexOfImage(images: List<MediaItem>, item: MediaItem): Int =
    images.indexOfFirst { it.path == item.path }
