package com.linas.client.ui.videos

import androidx.activity.compose.BackHandler
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.MoreVert
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.Search
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Checkbox
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Tab
import androidx.compose.material3.TabRow
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import coil.compose.AsyncImage
import com.linas.api.AudioAlbum
import com.linas.api.SeriesItem
import com.linas.api.VideoItem
import com.linas.api.VideoScrapeStatus
import com.linas.api.VideoStatus
import com.linas.client.R
import com.linas.client.ui.common.formatDuration
import java.util.Locale

@Composable
fun VideosScreen(viewModel: VideosViewModel = viewModel(factory = VideosViewModel.Factory)) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }

    state.playing?.let { item ->
        PlayerScreen(item = item, viewModel = viewModel, onClose = viewModel::stop)
        return
    }

    val audio = state.kind == "audio"
    val albumsMode = audio && state.audioGroupBy.isNotEmpty() && state.groupKey == null
    val seriesMode = !audio && state.videoFilter == "series" && state.seriesKey == null
    val seriesDetailMode = !audio && state.videoFilter == "series" && state.seriesKey != null
    var scrapeOpen by remember { mutableStateOf(false) }

    BackHandler(
        enabled = (audio && state.groupKey != null) || seriesDetailMode
    ) {
        if (seriesDetailMode) viewModel.closeSeries() else viewModel.closeAudioGroup()
    }

    LaunchedEffect(state.error) {
        state.error?.let {
            snackbar.showSnackbar(it)
            viewModel.consumeError()
        }
    }

    Box(Modifier.fillMaxSize()) {
        Column(Modifier.fillMaxSize()) {
            TabRow(selectedTabIndex = if (audio) 1 else 0) {
                Tab(
                    selected = !audio,
                    onClick = { viewModel.setKind("") },
                    text = { Text("影视") },
                )
                Tab(
                    selected = audio,
                    onClick = { viewModel.setKind("audio") },
                    text = { Text("音乐") },
                )
            }

            val filterCount = listOf(
                state.videoSort.isNotEmpty(),
                state.videoGenre != null,
                state.videoYear > 0,
            ).count { it }
            if (seriesMode) {
                TitleSearchRow(
                    query = state.seriesQuery,
                    placeholder = "搜索剧集名",
                    onQuery = viewModel::setSeriesQuery,
                    onSearch = viewModel::applySeriesSearch,
                )
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState())
                        .padding(horizontal = 12.dp, vertical = 4.dp),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    listOf(
                        "" to "最新",
                        "name_asc" to "名称",
                        "rating_desc" to "评分",
                        "episodes_desc" to "集数",
                    ).forEach { (key, label) ->
                        FilterChip(
                            selected = state.seriesSort == key,
                            onClick = { viewModel.setSeriesSort(key) },
                            label = { Text(label) },
                        )
                    }
                }
            } else if (!seriesDetailMode) {
                TitleSearchRow(
                    query = if (audio) state.audioQuery else state.videoQuery,
                    placeholder = if (audio) "搜索歌曲 / 歌手 / 专辑" else "搜索影视标题",
                    onQuery = if (audio) viewModel::setAudioQuery else viewModel::setVideoQuery,
                    onSearch = if (audio) viewModel::applyAudioSearch else viewModel::applyVideoSearch,
                    trailing = if (audio) {
                        null
                    } else {
                        {
                            FilterChip(
                                selected = filterCount > 0,
                                onClick = viewModel::openVideoFilter,
                                label = {
                                    Text(if (filterCount > 0) "筛选 $filterCount" else "筛选")
                                },
                            )
                        }
                    },
                )
            }

            if (!audio && filterCount > 0) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState())
                        .padding(horizontal = 12.dp),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    FilterChip(
                        selected = true,
                        onClick = viewModel::clearVideoFilters,
                        label = { Text("清空筛选") },
                        leadingIcon = {
                            Icon(
                                Icons.Filled.Close,
                                contentDescription = null,
                                modifier = Modifier.size(16.dp),
                            )
                        },
                    )
                    if (state.videoSort.isNotEmpty()) {
                        FilterChip(
                            selected = true,
                            onClick = { viewModel.setVideoSort("") },
                            label = { Text("排序：${videoSortLabel(state.videoSort)}") },
                        )
                    }
                    state.videoGenre?.let { genre ->
                        FilterChip(
                            selected = true,
                            onClick = { viewModel.setVideoGenre(null) },
                            label = { Text(genre) },
                        )
                    }
                    if (state.videoYear > 0) {
                        FilterChip(
                            selected = true,
                            onClick = { viewModel.setVideoYear(0) },
                            label = { Text("${state.videoYear} 年") },
                        )
                    }
                }
            }

            if (!audio) {
                state.library?.let { library ->
                    LibraryRow(
                        library = library,
                        scrape = state.scrape,
                        onRescan = viewModel::rescanLibrary,
                        onScrape = {
                            viewModel.refreshLibrary()
                            scrapeOpen = true
                        },
                    )
                }
                if (scrapeOpen) {
                    ScrapeDialog(
                        scrape = state.scrape,
                        onDismiss = { scrapeOpen = false },
                        onStart = { missingOnly, limit ->
                            scrapeOpen = false
                            viewModel.startScrape(missingOnly, limit)
                        },
                    )
                }
                if (state.paths.size > 1 && state.seriesKey == null &&
                    (state.videoFilter == "all" || state.videoFilter == "series")
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .horizontalScroll(rememberScrollState())
                            .padding(horizontal = 12.dp, vertical = 2.dp),
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        FilterChip(
                            selected = state.rootFilter == null,
                            onClick = { viewModel.setRootFilter(null) },
                            label = { Text("全部库") },
                        )
                        state.paths.forEach { dir ->
                            FilterChip(
                                selected = state.rootFilter == dir.path,
                                onClick = { viewModel.setRootFilter(dir.path) },
                                label = {
                                    Text(
                                        dirName(dir.path) + "（${dir.count}）",
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                },
                            )
                        }
                    }
                }
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState())
                        .padding(horizontal = 12.dp, vertical = 6.dp),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    listOf(
                        "all" to "全部",
                        "series" to "剧集",
                        "recent" to "最近添加",
                        "continue" to "继续观看",
                        "played" to "最近播放",
                        "watchlist" to "片单",
                    ).forEach { (key, label) ->
                        FilterChip(
                            selected = state.videoFilter == key,
                            onClick = { viewModel.setVideoFilter(key) },
                            label = { Text(label) },
                        )
                    }
                }
            }

            if (audio) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState())
                        .padding(horizontal = 12.dp, vertical = 6.dp),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    FilterChip(
                        selected = state.audioGroupBy == "" && state.audioFilter == "all",
                        onClick = { viewModel.setAudioGroup("") },
                        label = { Text("歌曲") },
                    )
                    FilterChip(
                        selected = state.audioGroupBy == "album",
                        onClick = { viewModel.setAudioGroup("album") },
                        label = { Text("专辑") },
                    )
                    FilterChip(
                        selected = state.audioGroupBy == "artist",
                        onClick = { viewModel.setAudioGroup("artist") },
                        label = { Text("歌手") },
                    )
                    FilterChip(
                        selected = state.audioFilter == "recent",
                        onClick = { viewModel.setAudioFilter("recent") },
                        label = { Text("最近添加") },
                    )
                    FilterChip(
                        selected = state.audioFilter == "continue",
                        onClick = { viewModel.setAudioFilter("continue") },
                        label = { Text("继续收听") },
                    )
                    FilterChip(
                        selected = state.audioFilter == "played",
                        onClick = { viewModel.setAudioFilter("played") },
                        label = { Text("最近播放") },
                    )
                }
            }

            if (audio && state.groupKey != null) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = 4.dp, vertical = 2.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    IconButton(onClick = viewModel::closeAudioGroup) {
                        Icon(Icons.Filled.ArrowBack, contentDescription = "返回分组")
                    }
                    Text(
                        state.groupTitle.ifEmpty {
                            if (state.audioGroupBy == "artist") "歌手" else "专辑"
                        },
                        style = MaterialTheme.typography.titleMedium,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f),
                    )
                    Text(
                        "${state.total} 首",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                        modifier = Modifier.padding(end = 12.dp),
                    )
                }
            }

            if (seriesDetailMode) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = 4.dp, vertical = 2.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    IconButton(onClick = viewModel::closeSeries) {
                        Icon(Icons.Filled.ArrowBack, contentDescription = "返回剧集")
                    }
                    Text(
                        state.seriesDetail?.name?.ifEmpty { "剧集" } ?: "剧集",
                        style = MaterialTheme.typography.titleMedium,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f),
                    )
                    state.seriesDetail?.let { detail ->
                        Text(
                            "${detail.episodes.size} 集",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.outline,
                            modifier = Modifier.padding(end = 12.dp),
                        )
                    }
                }
            }

            if (state.loading) {
                LinearProgressIndicator(Modifier.fillMaxWidth())
            }

            when {
                seriesDetailMode -> {
                    val detail = state.seriesDetail
                    if (detail == null) {
                        Box(
                            Modifier.weight(1f).fillMaxWidth(),
                            contentAlignment = Alignment.Center,
                        ) {
                            if (!state.loading) {
                                Text("剧集加载失败", color = MaterialTheme.colorScheme.outline)
                            }
                        }
                    } else {
                        LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                            item {
                                Column(
                                    Modifier
                                        .fillMaxWidth()
                                        .padding(horizontal = 16.dp, vertical = 10.dp),
                                ) {
                                    val allWatched = detail.episodes.isNotEmpty() &&
                                        detail.episodes.all { it.watched }
                                    Row(verticalAlignment = Alignment.CenterVertically) {
                                        Text(
                                            detail.name.ifEmpty { "未命名剧集" },
                                            style = MaterialTheme.typography.titleLarge,
                                            maxLines = 2,
                                            overflow = TextOverflow.Ellipsis,
                                            modifier = Modifier.weight(1f),
                                        )
                                        if (detail.episodes.isNotEmpty()) {
                                            TextButton(
                                                onClick = {
                                                    viewModel.setEpisodesWatched(
                                                        detail.episodes,
                                                        !allWatched,
                                                    )
                                                },
                                                contentPadding = PaddingValues(
                                                    horizontal = 6.dp,
                                                    vertical = 4.dp,
                                                ),
                                            ) {
                                                Text(if (allWatched) "全标未看" else "全标已看")
                                            }
                                        }
                                        TextButton(
                                            onClick = {
                                                viewModel.setSeriesWatchlist(
                                                    detail.key,
                                                    !detail.watchlisted,
                                                )
                                            },
                                            contentPadding = PaddingValues(
                                                horizontal = 6.dp,
                                                vertical = 4.dp,
                                            ),
                                        ) { Text(if (detail.watchlisted) "已加片单" else "加入片单") }
                                    }
                                    val meta = buildList {
                                        if (detail.year > 0) add(detail.year.toString())
                                        if (detail.rating > 0) {
                                            add(String.format(Locale.US, "评分 %.1f", detail.rating))
                                        }
                                        detail.genres?.takeIf { it.isNotBlank() }?.let { add(it) }
                                    }.joinToString(" · ")
                                    if (meta.isNotEmpty()) {
                                        Spacer(Modifier.height(4.dp))
                                        Text(
                                            meta,
                                            style = MaterialTheme.typography.bodySmall,
                                            color = MaterialTheme.colorScheme.outline,
                                        )
                                    }
                                    detail.plot?.takeIf { it.isNotBlank() }?.let { plot ->
                                        Spacer(Modifier.height(6.dp))
                                        Text(
                                            plot,
                                            style = MaterialTheme.typography.bodySmall,
                                            maxLines = 4,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                    }
                                }
                                HorizontalDivider()
                            }
                            itemsIndexed(
                                detail.episodes,
                                key = { _, ep -> "ep:${ep.id}" },
                            ) { _, ep ->
                                EpisodeRow(
                                    ep = ep,
                                    thumbUrl = viewModel.episodeThumbUrl(ep),
                                    onClick = { viewModel.play(ep) },
                                    onToggleWatched = { viewModel.setWatched(ep, !ep.watched) },
                                )
                                HorizontalDivider()
                            }
                            if (detail.episodes.isEmpty()) {
                                item {
                                    Box(
                                        Modifier.fillMaxWidth().padding(24.dp),
                                        contentAlignment = Alignment.Center,
                                    ) {
                                        Text(
                                            "暂无剧集",
                                            color = MaterialTheme.colorScheme.outline,
                                        )
                                    }
                                }
                            }
                        }
                    }
                }
                seriesMode -> {
                    if (state.series.isEmpty() && !state.loading) {
                        Box(
                            Modifier.weight(1f).fillMaxWidth(),
                            contentAlignment = Alignment.Center,
                        ) {
                            Text(
                                if (state.seriesQuery.isNotBlank()) "没有匹配的剧集" else "暂无剧集",
                                color = MaterialTheme.colorScheme.outline,
                            )
                        }
                    } else {
                        LazyVerticalGrid(
                            columns = GridCells.Fixed(2),
                            modifier = Modifier.weight(1f).fillMaxWidth(),
                            contentPadding = PaddingValues(12.dp),
                            horizontalArrangement = Arrangement.spacedBy(12.dp),
                            verticalArrangement = Arrangement.spacedBy(12.dp),
                        ) {
                            items(state.series, key = { "series:${it.key}" }) { item ->
                                SeriesCard(
                                    item = item,
                                    coverUrl = viewModel.seriesPosterUrl(item),
                                    onClick = { viewModel.openSeries(item) },
                                )
                            }
                        }
                    }
                }
                albumsMode -> {
                    if (state.albums.isEmpty() && !state.loading) {
                        Box(
                            Modifier.weight(1f).fillMaxWidth(),
                            contentAlignment = Alignment.Center,
                        ) {
                            Text(
                                if (state.audioGroupBy == "artist") "暂无歌手" else "暂无专辑",
                                color = MaterialTheme.colorScheme.outline,
                            )
                        }
                    } else {
                        LazyVerticalGrid(
                            columns = GridCells.Fixed(2),
                            modifier = Modifier.weight(1f).fillMaxWidth(),
                            contentPadding = PaddingValues(12.dp),
                            horizontalArrangement = Arrangement.spacedBy(12.dp),
                            verticalArrangement = Arrangement.spacedBy(12.dp),
                        ) {
                            items(
                                state.albums,
                                key = { "${state.audioGroupBy}:${it.key}" },
                            ) { album ->
                                AlbumCard(
                                    album = album,
                                    byArtist = state.audioGroupBy == "artist",
                                    coverUrl = viewModel.albumCoverUrl(album),
                                    onClick = {
                                        viewModel.openAudioGroup(album.key, album.name)
                                    },
                                )
                            }
                        }
                    }
                }
                state.items.isEmpty() && !state.loading -> {
                    Box(
                        Modifier.weight(1f).fillMaxWidth(),
                        contentAlignment = Alignment.Center,
                    ) {
                        Text(
                            when {
                                audio -> when {
                                    state.audioQuery.isNotBlank() -> "没有匹配的歌曲"
                                    state.audioFilter == "recent" -> "最近 30 天没有新增音乐"
                                    state.audioFilter == "continue" -> "没有继续收听的内容"
                                    state.audioFilter == "played" -> "暂无最近播放"
                                    else -> "暂无音乐"
                                }
                                state.videoQuery.isNotBlank() || state.videoGenre != null ||
                                    state.videoYear > 0 -> "没有匹配的影视"
                                state.videoFilter == "recent" -> "最近 30 天没有新增影视"
                                state.videoFilter == "continue" -> "没有继续观看的内容"
                                state.videoFilter == "played" -> "暂无最近播放"
                                state.videoFilter == "watchlist" ->
                                    "片单为空（播放器右上角可加入片单）"
                                else -> "暂无影视"
                            },
                            color = MaterialTheme.colorScheme.outline,
                        )
                    }
                }
                else -> {
                    LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                        itemsIndexed(
                            state.items,
                            key = { _, item -> "${item.kind}:${item.id}" },
                        ) { index, item ->
                            LaunchedEffect(index) {
                                if (index >= state.items.lastIndex - 6) viewModel.loadMore()
                            }
                            if (audio) {
                                AudioRow(
                                    item = item,
                                    posterUrl = viewModel.posterUrl(item),
                                    onClick = { viewModel.play(item) },
                                    onToggleWatched = { viewModel.setWatched(item, !item.watched) },
                                )
                            } else {
                                VideoRow(
                                    item = item,
                                    posterUrl = viewModel.posterUrl(item),
                                    onClick = { viewModel.play(item) },
                                    onToggleWatched = { viewModel.setWatched(item, !item.watched) },
                                )
                            }
                            HorizontalDivider()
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

    if (state.filterOpen) {
        VideoFilterDialog(
            state = state,
            onSort = viewModel::setVideoSort,
            onGenre = viewModel::setVideoGenre,
            onYear = viewModel::setVideoYear,
            onClear = viewModel::clearVideoFilters,
            onClose = viewModel::closeVideoFilter,
        )
    }
}

private fun videoSortLabel(sort: String): String = when (sort) {
    "added_desc" -> "最新添加"
    "rating_desc" -> "评分"
    "year_desc" -> "年份"
    "title" -> "标题"
    else -> sort
}

/** 库路径的短名（最后一级目录名；根目录 "/" 保留原样）。 */
private fun dirName(path: String): String {
    val trimmed = path.trimEnd('/')
    if (trimmed.isEmpty()) return path
    return trimmed.substringAfterLast('/').ifEmpty { path }
}

/**
 * 影视库状态条：扫描中显示进度并每 3 秒自动刷新；空闲时显示全库条目数与「刮削…/重新扫描」。
 * 刮削进行中在下方显示 done/total 进度条。
 */
@Composable
private fun LibraryRow(
    library: VideoStatus,
    scrape: VideoScrapeStatus?,
    onRescan: () -> Unit,
    onScrape: () -> Unit,
) {
    Column(Modifier.fillMaxWidth()) {
        Row(
            modifier = Modifier.fillMaxWidth().padding(start = 12.dp, end = 4.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            if (library.scanning) {
                Text(
                    "扫描中 ${library.progress}%",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
                Spacer(Modifier.width(8.dp))
                LinearProgressIndicator(
                    progress = { (library.progress / 100f).coerceIn(0f, 1f) },
                    modifier = Modifier.weight(1f),
                )
            } else {
                Text(
                    "电影 ${library.movies} · 剧集 ${library.episodes}",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                TextButton(
                    onClick = onScrape,
                    enabled = scrape?.running != true,
                ) { Text("刮削…") }
                TextButton(onClick = onRescan) { Text("重新扫描") }
            }
        }
        if (scrape?.running == true) {
            val total = scrape.total.coerceAtLeast(1)
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(start = 12.dp, end = 12.dp, bottom = 2.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                val failure = if (scrape.failed > 0) " · 失败 ${scrape.failed}" else ""
                Text(
                    "刮削中 ${scrape.done}/${scrape.total}$failure",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Spacer(Modifier.width(8.dp))
                LinearProgressIndicator(
                    progress = { (scrape.done.toFloat() / total).coerceIn(0f, 1f) },
                    modifier = Modifier.weight(1f),
                )
            }
        }
    }
}

/** 批量在线刮削：仅缺元数据 / 全部重刮，可设单次条数上限。 */
@Composable
private fun ScrapeDialog(
    scrape: VideoScrapeStatus?,
    onDismiss: () -> Unit,
    onStart: (missingOnly: Boolean, limit: Int) -> Unit,
) {
    var missingOnly by remember { mutableStateOf(true) }
    var limitText by remember { mutableStateOf("200") }
    val limit = limitText.toIntOrNull()
    val limitValid = limit != null && limit in 1..1000
    val enabled = scrape?.enabled == true

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("在线刮削元数据") },
        text = {
            Column(Modifier.fillMaxWidth()) {
                val provider = scrape?.provider?.takeIf { it.isNotBlank() }
                    ?: "未配置"
                Text(
                    if (enabled) "刮削源：$provider" else "服务端未启用元数据刮削（provider=$provider）",
                    style = MaterialTheme.typography.bodySmall,
                    color = if (enabled) {
                        MaterialTheme.colorScheme.outline
                    } else {
                        MaterialTheme.colorScheme.error
                    },
                )
                scrape?.lastError?.takeIf { it.isNotBlank() }?.let { last ->
                    Spacer(Modifier.height(4.dp))
                    Text(
                        "上次错误：$last",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                        maxLines = 3,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                Spacer(Modifier.height(8.dp))
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .clickable(enabled = enabled) { missingOnly = !missingOnly },
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Checkbox(
                        checked = missingOnly,
                        onCheckedChange = { missingOnly = it },
                        enabled = enabled,
                    )
                    Spacer(Modifier.width(6.dp))
                    Text("仅缺元数据的条目（取消=全部重刮）")
                }
                Spacer(Modifier.height(6.dp))
                OutlinedTextField(
                    value = limitText,
                    onValueChange = { limitText = it.filter(Char::isDigit).take(4) },
                    label = { Text("单次条数上限（1–1000）") },
                    singleLine = true,
                    enabled = enabled,
                    isError = limitText.isNotEmpty() && !limitValid,
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                    modifier = Modifier.fillMaxWidth(),
                )
            }
        },
        confirmButton = {
            TextButton(
                onClick = {
                    if (limit != null) onStart(missingOnly, limit)
                },
                enabled = enabled && limitValid,
            ) { Text("开始刮削") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("取消") }
        },
    )
}

@Composable
private fun TitleSearchRow(
    query: String,
    placeholder: String,
    onQuery: (String) -> Unit,
    onSearch: () -> Unit,
    trailing: (@Composable () -> Unit)? = null,
) {
    val focus = LocalFocusManager.current
    Row(
        modifier = Modifier.fillMaxWidth().padding(start = 12.dp, end = 12.dp, top = 8.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        OutlinedTextField(
            value = query,
            onValueChange = onQuery,
            modifier = Modifier.weight(1f),
            placeholder = { Text(placeholder, style = MaterialTheme.typography.bodyMedium) },
            singleLine = true,
            textStyle = MaterialTheme.typography.bodyMedium,
            leadingIcon = {
                Icon(
                    Icons.Filled.Search,
                    contentDescription = null,
                    modifier = Modifier.size(20.dp),
                )
            },
            trailingIcon = if (query.isNotEmpty()) {
                {
                    IconButton(onClick = {
                        onQuery("")
                        onSearch()
                    }) {
                        Icon(
                            Icons.Filled.Close,
                            contentDescription = "清空关键字",
                            modifier = Modifier.size(18.dp),
                        )
                    }
                }
            } else {
                null
            },
            keyboardOptions = KeyboardOptions(imeAction = ImeAction.Search),
            keyboardActions = KeyboardActions(onSearch = {
                onSearch()
                focus.clearFocus()
            }),
        )
        trailing?.let {
            Spacer(Modifier.width(8.dp))
            it()
        }
    }
}

/** 影视筛选：排序 + 类型 + 年份（类型/年份来自 `/api/videos/facets`）。 */
@Composable
private fun VideoFilterDialog(
    state: VideosUiState,
    onSort: (String) -> Unit,
    onGenre: (String?) -> Unit,
    onYear: (Int) -> Unit,
    onClear: () -> Unit,
    onClose: () -> Unit,
) {
    val sorts = listOf(
        "" to "默认",
        "added_desc" to "最新添加",
        "rating_desc" to "评分",
        "year_desc" to "年份",
        "title" to "标题",
    )
    AlertDialog(
        onDismissRequest = onClose,
        title = { Text("筛选") },
        text = {
            Column {
                Text(
                    "排序",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
                Row(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    modifier = Modifier.horizontalScroll(rememberScrollState()),
                ) {
                    sorts.forEach { (key, label) ->
                        FilterChip(
                            selected = state.videoSort == key,
                            onClick = { onSort(key) },
                            label = { Text(label) },
                        )
                    }
                }
                if (state.facets.genres.isNotEmpty()) {
                    Spacer(Modifier.height(8.dp))
                    Text(
                        "类型",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                    Row(
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                        modifier = Modifier.horizontalScroll(rememberScrollState()),
                    ) {
                        FilterChip(
                            selected = state.videoGenre == null,
                            onClick = { onGenre(null) },
                            label = { Text("全部") },
                        )
                        state.facets.genres.forEach { genre ->
                            FilterChip(
                                selected = state.videoGenre == genre,
                                onClick = { onGenre(genre) },
                                label = { Text(genre) },
                            )
                        }
                    }
                }
                if (state.facets.years.isNotEmpty()) {
                    Spacer(Modifier.height(8.dp))
                    Text(
                        "年份",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                    Row(
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                        modifier = Modifier.horizontalScroll(rememberScrollState()),
                    ) {
                        FilterChip(
                            selected = state.videoYear == 0,
                            onClick = { onYear(0) },
                            label = { Text("全部") },
                        )
                        state.facets.years.forEach { year ->
                            FilterChip(
                                selected = state.videoYear == year,
                                onClick = { onYear(year) },
                                label = { Text(year.toString()) },
                            )
                        }
                    }
                }
            }
        },
        confirmButton = { TextButton(onClick = onClose) { Text("完成") } },
        dismissButton = { TextButton(onClick = onClear) { Text("清空") } },
    )
}

@Composable
private fun SeriesCard(item: SeriesItem, coverUrl: String?, onClick: () -> Unit) {
    Column(
        modifier = Modifier
            .clip(RoundedCornerShape(8.dp))
            .clickable(onClick = onClick),
    ) {
        Poster(
            url = coverUrl,
            modifier = Modifier.fillMaxWidth().aspectRatio(2f / 3f),
            iconSize = 44.dp,
        )
        Spacer(Modifier.height(6.dp))
        Text(
            item.name.ifEmpty { "未命名剧集" },
            style = MaterialTheme.typography.bodyMedium,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
        val meta = buildList {
            add("${item.seasonCount} 季 · ${item.episodeCount} 集")
            if (item.rating > 0) add(String.format(Locale.US, "%.1f 分", item.rating))
        }.joinToString(" · ")
        Text(
            meta,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.outline,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
    }
}

@Composable
private fun EpisodeRow(
    ep: VideoItem,
    thumbUrl: String?,
    onClick: () -> Unit,
    onToggleWatched: () -> Unit,
) {
    // 服务端首次访问先回剧集海报并异步抽帧；每次进入列表带新 r 参数以便拿到抽好的单集画面
    val thumb = remember(ep.id) {
        thumbUrl?.let { "$it&r=${System.currentTimeMillis()}" }
    }
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onClick)
            .padding(horizontal = 16.dp, vertical = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        if (thumb != null) {
            AsyncImage(
                model = thumb,
                contentDescription = null,
                contentScale = ContentScale.Crop,
                modifier = Modifier
                    .width(96.dp)
                    .aspectRatio(16f / 9f)
                    .clip(RoundedCornerShape(6.dp))
                    .background(MaterialTheme.colorScheme.surfaceVariant),
            )
            Spacer(Modifier.width(10.dp))
        }
        Column(Modifier.weight(1f)) {
            Text(
                ep.episodeLabel?.takeIf { it.isNotBlank() } ?: ep.title.ifEmpty { "未命名" },
                style = MaterialTheme.typography.bodyLarge,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            val parts = buildList {
                if (ep.durationMs > 0) add(formatDuration(ep.durationMs))
                val position = ep.positionMs ?: 0L
                if (position > 0 && ep.durationMs > 0) {
                    val percent = (position * 100 / ep.durationMs).coerceIn(0L, 100L)
                    add("已看 $percent%")
                }
                if (ep.watched) add("已看完")
            }
            if (parts.isNotEmpty()) {
                Text(
                    parts.joinToString(" · "),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
        Icon(
            Icons.Filled.PlayArrow,
            contentDescription = null,
            tint = MaterialTheme.colorScheme.primary,
            modifier = Modifier.size(26.dp),
        )
        WatchedMenu(watched = ep.watched, onToggle = onToggleWatched)
    }
}

@Composable
private fun AlbumCard(
    album: AudioAlbum,
    byArtist: Boolean,
    coverUrl: String?,
    onClick: () -> Unit,
) {
    Column(
        modifier = Modifier
            .clip(RoundedCornerShape(8.dp))
            .clickable(onClick = onClick),
    ) {
        Poster(
            url = coverUrl,
            modifier = Modifier.fillMaxWidth().aspectRatio(1f),
            fallbackIcon = true,
            iconSize = 44.dp,
        )
        Spacer(Modifier.height(6.dp))
        Text(
            album.name.ifEmpty { if (byArtist) "未知歌手" else "未分类" },
            style = MaterialTheme.typography.bodyMedium,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
        val subtitle = buildList {
            if (!byArtist && album.artist.isNotBlank() && album.artist != album.name) {
                add(album.artist)
            }
            add("${album.trackCount} 首")
        }.joinToString(" · ")
        Text(
            subtitle,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.outline,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
    }
}

@Composable
private fun VideoRow(
    item: VideoItem,
    posterUrl: String?,
    onClick: () -> Unit,
    onToggleWatched: () -> Unit,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onClick)
            .padding(horizontal = 12.dp, vertical = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Poster(
            url = posterUrl,
            modifier = Modifier.width(64.dp).aspectRatio(2f / 3f),
        )
        Spacer(Modifier.width(12.dp))
        Column(Modifier.weight(1f)) {
            Text(
                text = item.title.ifEmpty { "未命名" },
                style = MaterialTheme.typography.bodyLarge,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
            )
            val parts = buildList {
                item.episodeLabel?.let { add(it) }
                if (item.year > 0) add(item.year.toString())
                if (item.durationMs > 0) add(formatDuration(item.durationMs))
                val position = item.positionMs ?: 0L
                if (item.watched) {
                    add("已看完")
                } else if (position > 0 && item.durationMs > 0) {
                    val percent = (position * 100 / item.durationMs).coerceIn(0L, 100L)
                    add("已看 $percent%")
                }
            }
            if (parts.isNotEmpty()) {
                Text(
                    text = parts.joinToString(" · "),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
        Icon(
            Icons.Filled.PlayArrow,
            contentDescription = null,
            tint = MaterialTheme.colorScheme.primary,
            modifier = Modifier.size(28.dp),
        )
        WatchedMenu(watched = item.watched, onToggle = onToggleWatched)
    }
}

@Composable
private fun AudioRow(
    item: VideoItem,
    posterUrl: String?,
    onClick: () -> Unit,
    onToggleWatched: () -> Unit,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onClick)
            .padding(horizontal = 12.dp, vertical = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Poster(
            url = posterUrl,
            modifier = Modifier.size(52.dp),
            fallbackIcon = true,
        )
        Spacer(Modifier.width(12.dp))
        Column(Modifier.weight(1f)) {
            Text(
                item.title.ifEmpty { "未命名" },
                style = MaterialTheme.typography.bodyLarge,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            val subtitle = listOfNotNull(
                item.artist?.takeIf { it.isNotBlank() },
                item.album?.takeIf { it.isNotBlank() },
            ).joinToString(" · ")
            if (subtitle.isNotEmpty()) {
                Text(
                    subtitle,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
        Column(horizontalAlignment = Alignment.End) {
            Text(
                formatDuration(item.durationMs),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
            )
            val position = item.positionMs ?: 0L
            if (item.watched) {
                Text(
                    "已听完",
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.primary,
                )
            } else if (position > 0 && item.durationMs > 0) {
                val percent = (position * 100 / item.durationMs).coerceIn(0L, 100L)
                Text(
                    "已听 $percent%",
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.primary,
                )
            }
        }
        WatchedMenu(watched = item.watched, onToggle = onToggleWatched, audio = true)
    }
}

@Composable
private fun WatchedMenu(
    watched: Boolean,
    onToggle: () -> Unit,
    audio: Boolean = false,
) {
    var open by remember { mutableStateOf(false) }
    val label = when {
        watched && audio -> "标记未听"
        watched -> "标记未看"
        audio -> "标记已听"
        else -> "标记已看"
    }
    Box {
        IconButton(onClick = { open = true }) {
            Icon(Icons.Filled.MoreVert, contentDescription = "更多")
        }
        DropdownMenu(expanded = open, onDismissRequest = { open = false }) {
            DropdownMenuItem(
                text = { Text(label) },
                onClick = {
                    open = false
                    onToggle()
                },
            )
        }
    }
}

@Composable
private fun Poster(
    url: String?,
    modifier: Modifier = Modifier,
    fallbackIcon: Boolean = false,
    iconSize: androidx.compose.ui.unit.Dp = 24.dp,
) {
    Box(
        modifier = modifier
            .clip(RoundedCornerShape(6.dp))
            .background(MaterialTheme.colorScheme.surfaceVariant),
        contentAlignment = Alignment.Center,
    ) {
        when {
            url != null -> AsyncImage(
                model = url,
                contentDescription = null,
                contentScale = ContentScale.Crop,
                modifier = Modifier.fillMaxSize(),
            )
            fallbackIcon -> Icon(
                painter = painterResource(R.drawable.ic_music_note),
                contentDescription = null,
                tint = MaterialTheme.colorScheme.outline,
                modifier = Modifier.size(iconSize),
            )
            else -> Icon(
                Icons.Filled.PlayArrow,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.outline,
                modifier = Modifier.size(iconSize),
            )
        }
    }
}
