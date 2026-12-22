package com.linas.client.ui.media

import android.Manifest
import android.content.pm.PackageManager
import android.os.Build
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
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
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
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
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Check
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.Favorite
import androidx.compose.material.icons.filled.FavoriteBorder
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
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import androidx.core.content.ContextCompat
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import coil.compose.AsyncImage
import com.linas.api.MediaAlbum
import com.linas.api.MediaItem
import com.linas.api.MediaPerson
import com.linas.client.ui.common.FavoriteTagDialog
import com.linas.client.ui.common.formatDuration

@Composable
fun MediaScreen(viewModel: MediaViewModel = viewModel(factory = MediaViewModel.Factory)) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }
    val context = LocalContext.current
    var pendingDownloadAction by remember { mutableStateOf<(() -> Unit)?>(null) }
    val permissionLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.RequestPermission()
    ) { granted ->
        if (granted) pendingDownloadAction.value?.invoke()
        pendingDownloadAction.value = null
    }
    val withDownloadPermission: (() -> Unit) -> Unit = { action ->
        val legacyPermission = Build.VERSION.SDK_INT <= Build.VERSION_CODES.P &&
            ContextCompat.checkSelfPermission(
                context,
                Manifest.permission.WRITE_EXTERNAL_STORAGE,
            ) != PackageManager.PERMISSION_GRANTED
        if (legacyPermission) {
            pendingDownloadAction.value = action
            permissionLauncher.launch(Manifest.permission.WRITE_EXTERNAL_STORAGE)
        } else {
            action()
        }
    }
    var favoriteTagOpen by remember { mutableStateOf(false) }
    var editTagTarget by remember { mutableStateOf<MediaItem?>(null) }
    var playing by remember { mutableStateOf<MediaItem?>(null) }
    var peopleManageOpen by remember { mutableStateOf(false) }
    var folderOpen by remember { mutableStateOf(false) }
    var folderName by remember { mutableStateOf("") }
    val uploadLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.OpenMultipleDocuments()
    ) { uris ->
        if (uris.isNotEmpty()) viewModel.uploadToInbox(uris)
    }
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
            if (!state.favorites) {
                SearchRow(
                    state = state,
                    onQuery = viewModel::setQuery,
                    onSearch = viewModel::applyQuery,
                    onOpenFilter = viewModel::openFilter,
                    onOrder = viewModel::selectOrder,
                )
                if (state.format != null || state.geoOnly || state.albumFilter != null) {
                    LazyRow(
                        modifier = Modifier.fillMaxWidth(),
                        contentPadding = PaddingValues(horizontal = 12.dp),
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        item {
                            FilterChip(
                                selected = true,
                                onClick = viewModel::clearFilters,
                                label = { Text("清空筛选") },
                                leadingIcon = {
                                    Icon(
                                        Icons.Filled.Close,
                                        contentDescription = null,
                                        modifier = Modifier.size(16.dp),
                                    )
                                },
                            )
                        }
                        state.format?.let { format ->
                            item {
                                FilterChip(
                                    selected = true,
                                    onClick = { viewModel.selectFormat(null) },
                                    label = { Text("格式 ${format.uppercase()}") },
                                )
                            }
                        }
                        if (state.geoOnly) {
                            item {
                                FilterChip(
                                    selected = true,
                                    onClick = viewModel::toggleGeo,
                                    label = { Text("含定位") },
                                )
                            }
                        }
                        state.albumFilter?.let { album ->
                            item {
                                FilterChip(
                                    selected = true,
                                    onClick = { viewModel.selectAlbum(null) },
                                    label = {
                                        Text(
                                            album.label.ifEmpty { album.key },
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                    },
                                )
                            }
                        }
                    }
                }
            }
            LazyRow(
                modifier = Modifier.fillMaxWidth(),
                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 8.dp),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                item {
                    FilterChip(
                        selected = state.scanning,
                        onClick = viewModel::scan,
                        enabled = !state.scanning,
                        label = {
                            Text(
                                if (state.scanning) {
                                    "扫描中 ${state.scanIndexed}"
                                } else {
                                    "扫描"
                                },
                            )
                        },
                    )
                }
                if (!state.favorites && state.selectedLib != null) {
                    item {
                        FilterChip(
                            selected = false,
                            onClick = {
                                folderName = ""
                                folderOpen = true
                            },
                            label = { Text("新建文件夹") },
                        )
                    }
                }
                if (!state.favorites) {
                    item {
                        FilterChip(
                            selected = state.uploading,
                            onClick = { uploadLauncher.launch(arrayOf("image/*", "video/*")) },
                            enabled = !state.uploading,
                            label = {
                                Text(
                                    if (state.uploading) {
                                        "上传中 ${state.uploadProgress}"
                                    } else {
                                        "上传到相册"
                                    },
                                )
                            },
                        )
                    }
                }
                item {
                    FilterChip(
                        selected = state.selecting,
                        onClick = viewModel::toggleSelecting,
                        label = { Text(if (state.selecting) "退出多选" else "多选") },
                    )
                }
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

            if (state.scanning) {
                LinearProgressIndicator(Modifier.fillMaxWidth())
                Text(
                    "扫描媒体库中：新增 ${state.scanIndexed} · 跳过 ${state.scanSkipped}" +
                        if (state.scanRemoved > 0) " · 移除 ${state.scanRemoved}" else "",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                    modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 2.dp),
                )
            }

            if (state.selecting) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = 12.dp, vertical = 2.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    Text(
                        "已选 ${state.selected.size}",
                        style = MaterialTheme.typography.bodyMedium,
                        modifier = Modifier.weight(1f),
                    )
                    TextButton(
                        onClick = viewModel::selectAllLoaded,
                        enabled = !state.batchBusy,
                        contentPadding = PaddingValues(horizontal = 8.dp, vertical = 4.dp),
                    ) { Text("全选") }
                    TextButton(
                        onClick = { favoriteTagOpen = true },
                        enabled = state.selected.isNotEmpty() && !state.batchBusy,
                        contentPadding = PaddingValues(horizontal = 8.dp, vertical = 4.dp),
                    ) { Text("收藏") }
                    TextButton(
                        onClick = { viewModel.batchFavorite(false) },
                        enabled = state.selected.isNotEmpty() && !state.batchBusy,
                        contentPadding = PaddingValues(horizontal = 8.dp, vertical = 4.dp),
                    ) { Text("取消收藏") }
                    TextButton(
                        onClick = { withDownloadPermission { viewModel.batchDownload() } },
                        enabled = state.selected.isNotEmpty() && !state.batchBusy,
                        contentPadding = PaddingValues(horizontal = 8.dp, vertical = 4.dp),
                    ) { Text("下载") }
                }
            }

            if (!state.favorites && state.people.isNotEmpty()) {
                LazyRow(
                    modifier = Modifier.fillMaxWidth(),
                    contentPadding = PaddingValues(horizontal = 12.dp),
                    horizontalArrangement = Arrangement.spacedBy(12.dp),
                ) {
                    item(key = "people-manage") {
                        FilterChip(
                            selected = false,
                            onClick = { peopleManageOpen = true },
                            label = { Text("管理") },
                        )
                    }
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
                                state.query.isNotBlank() || state.format != null ||
                                    state.geoOnly || state.albumFilter != null -> "没有符合条件的照片"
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
                                    val monthKey = indexes.firstOrNull()
                                        ?.let { monthKeyOf(state.items[it]) }
                                    Row(
                                        modifier = Modifier.fillMaxWidth().padding(
                                            start = 10.dp, end = 4.dp, top = 10.dp, bottom = 2.dp,
                                        ),
                                        verticalAlignment = Alignment.CenterVertically,
                                    ) {
                                        Text(
                                            label,
                                            style = MaterialTheme.typography.titleSmall,
                                            modifier = Modifier.weight(1f),
                                        )
                                        if (monthKey != null && state.albumFilter == null) {
                                            TextButton(
                                                onClick = {
                                                    viewModel.selectAlbum(
                                                        AlbumFilter("date", monthKey, label)
                                                    )
                                                },
                                            ) {
                                                Text(
                                                    "只看本月",
                                                    style = MaterialTheme.typography.labelSmall,
                                                )
                                            }
                                        }
                                    }
                                }
                                items(indexes, key = { state.items[it].path }) { index ->
                                    val item = state.items[index]
                                    ThumbCell(
                                        item = item,
                                        thumbUrl = viewModel.thumbUrl(item),
                                        isVideo = isVideoItem(item),
                                        selecting = state.selecting,
                                        selected = item.path in state.selected,
                                        onClick = {
                                            when {
                                                state.selecting -> viewModel.toggleSelected(item.path)
                                                isVideoItem(item) -> playing = item
                                                else -> {
                                                    val idx = indexOfImage(imageItems, item)
                                                    if (idx >= 0) viewModel.openViewer(idx)
                                                }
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
                                    selecting = state.selecting,
                                    selected = item.path in state.selected,
                                    onClick = {
                                        when {
                                            state.selecting -> viewModel.toggleSelected(item.path)
                                            isVideoItem(item) -> playing = item
                                            else -> {
                                                val idx = indexOfImage(imageItems, item)
                                                if (idx >= 0) viewModel.openViewer(idx)
                                            }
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

    if (state.filterOpen) {
        MediaFilterDialog(
            state = state,
            onClose = viewModel::closeFilter,
            onAlbumBy = viewModel::selectAlbumBy,
            onAlbum = viewModel::selectAlbum,
            onFormat = viewModel::selectFormat,
            onGeo = viewModel::toggleGeo,
            onClear = viewModel::clearFilters,
            albumThumb = viewModel::albumThumb,
        )
    }

    if (peopleManageOpen) {
        PeopleManageDialog(
            people = state.people,
            onRename = viewModel::renamePerson,
            onMerge = viewModel::mergePeople,
            onDismiss = { peopleManageOpen = false },
        )
    }

    if (folderOpen) {
        val libName = state.libs.firstOrNull { it.id == state.selectedLib }?.name.orEmpty()
        AlertDialog(
            onDismissRequest = { folderOpen = false },
            title = { Text("新建文件夹") },
            text = {
                Column {
                    Text(
                        "在「${libName.ifEmpty { "图库" }}」内创建，可含子路径（如 2026/春节）",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                    Spacer(Modifier.height(8.dp))
                    OutlinedTextField(
                        value = folderName,
                        onValueChange = { folderName = it },
                        label = { Text("文件夹名称") },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            },
            confirmButton = {
                TextButton(
                    onClick = {
                        viewModel.createLibFolder(folderName)
                        folderOpen = false
                    },
                    enabled = folderName.isNotBlank(),
                ) { Text("创建") }
            },
            dismissButton = {
                TextButton(onClick = { folderOpen = false }) { Text("取消") }
            },
        )
    }

    if (favoriteTagOpen) {
        FavoriteTagDialog(
            subject = "已选 ${state.selected.size} 张",
            onDismiss = { favoriteTagOpen = false },
            onConfirm = { tags ->
                favoriteTagOpen = false
                viewModel.batchFavorite(true, tags)
            },
        )
    }

    editTagTarget?.let { item ->
        FavoriteTagDialog(
            subject = item.name.ifEmpty { "media" },
            initial = item.tags,
            onDismiss = { editTagTarget = null },
            onConfirm = { tags ->
                editTagTarget = null
                viewModel.setFavoriteTags(item, tags)
            },
        )
    }

    LaunchedEffect(playing?.path) {
        if (playing != null) viewModel.refreshRemuxActive()
    }

    playing?.let { item ->
        MediaVideoDialog(
            item = item,
            url = viewModel.fileUrl(item),
            httpClient = viewModel.httpClient(),
            remuxBusy = item.path in state.remuxActive,
            onRemux = { viewModel.requestRemux(item, compress = false) },
            onCompress = { maxHeight, videoKbps, audioKbps ->
                viewModel.requestRemux(item, true, maxHeight, videoKbps, audioKbps)
            },
            onDownload = { withDownloadPermission { viewModel.download(item) } },
            onClose = { playing = null },
        )
    }

    state.viewerIndex?.let { start ->
        PhotoViewer(
            items = imageItems,
            startIndex = start,
            urlOf = viewModel::fileUrl,
            previewUrlOf = viewModel::previewUrl,
            onToggleFavorite = viewModel::toggleFavorite,
            onEditTags = { editTagTarget = it },
            onDownload = { item -> withDownloadPermission { viewModel.download(item) } },
            onClose = viewModel::closeViewer,
        )
    }
}

private val IMAGE_FORMATS = listOf("jpg", "png", "heic", "webp", "gif", "avif", "tif", "bmp")
private val VIDEO_FORMATS_CHIPS = listOf("mp4", "mov", "mkv", "webm", "avi", "mpeg", "flv", "3gp")

@Composable
private fun SearchRow(
    state: MediaUiState,
    onQuery: (String) -> Unit,
    onSearch: () -> Unit,
    onOpenFilter: () -> Unit,
    onOrder: (String) -> Unit,
) {
    val focus = LocalFocusManager.current
    var orderOpen by remember { mutableStateOf(false) }
    val activeCount = listOf(
        state.format != null,
        state.geoOnly,
        state.albumFilter != null,
    ).count { it }
    Row(
        modifier = Modifier.fillMaxWidth().padding(start = 12.dp, end = 12.dp, top = 8.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        OutlinedTextField(
            value = state.query,
            onValueChange = onQuery,
            modifier = Modifier.weight(1f),
            placeholder = {
                Text(
                    if (state.kind == "video") "搜索录像名" else "搜索照片名",
                    style = MaterialTheme.typography.bodyMedium,
                )
            },
            singleLine = true,
            textStyle = MaterialTheme.typography.bodyMedium,
            leadingIcon = {
                Icon(
                    Icons.Filled.Search,
                    contentDescription = null,
                    modifier = Modifier.size(20.dp),
                )
            },
            trailingIcon = if (state.query.isNotEmpty()) {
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
        Spacer(Modifier.width(8.dp))
        FilterChip(
            selected = activeCount > 0,
            onClick = onOpenFilter,
            label = { Text(if (activeCount > 0) "筛选 $activeCount" else "筛选") },
        )
        Spacer(Modifier.width(8.dp))
        Box {
            FilterChip(
                selected = state.order != "time_desc",
                onClick = { orderOpen = true },
                label = { Text(mediaOrderLabel(state.order)) },
            )
            DropdownMenu(
                expanded = orderOpen,
                onDismissRequest = { orderOpen = false },
            ) {
                MEDIA_ORDER_OPTIONS.forEach { (key, label) ->
                    DropdownMenuItem(
                        text = { Text(label) },
                        onClick = {
                            orderOpen = false
                            onOrder(key)
                        },
                    )
                }
            }
        }
    }
}

/** 搜索以外的筛选：相册（日期/按日/地点/路径/AI 标签/AI 场景）、格式、仅含定位。 */
@Composable
private fun MediaFilterDialog(
    state: MediaUiState,
    onClose: () -> Unit,
    onAlbumBy: (String) -> Unit,
    onAlbum: (AlbumFilter?) -> Unit,
    onFormat: (String?) -> Unit,
    onGeo: () -> Unit,
    onClear: () -> Unit,
    albumThumb: (MediaAlbum) -> String?,
) {
    val byOptions = listOf(
        "date" to "按日期",
        "day" to "按日",
        "place" to "按地点",
        "path" to "按路径",
        "object" to "AI 标签",
        "scene" to "AI 场景",
    )
    val formats = if (state.kind == "video") VIDEO_FORMATS_CHIPS else IMAGE_FORMATS
    AlertDialog(
        onDismissRequest = onClose,
        title = { Text("筛选") },
        text = {
            Column {
                Text(
                    "相册",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
                LazyRow(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    items(byOptions, key = { it.first }) { (key, label) ->
                        FilterChip(
                            selected = state.albumBy == key,
                            onClick = { onAlbumBy(key) },
                            label = { Text(label) },
                        )
                    }
                }
                Spacer(Modifier.height(6.dp))
                Box(Modifier.fillMaxWidth().height(180.dp)) {
                    when {
                        state.albumsLoading -> LinearProgressIndicator(
                            Modifier.fillMaxWidth().align(Alignment.TopCenter)
                        )
                        state.albums.isEmpty() -> Text(
                            "暂无相册分组",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.outline,
                            modifier = Modifier.align(Alignment.Center),
                        )
                        else -> LazyColumn(Modifier.fillMaxSize()) {
                            items(state.albums, key = { "${state.albumBy}:${it.key}" }) { album ->
                                val selected = state.albumFilter?.let {
                                    it.by == state.albumBy && it.key == album.key
                                } ?: false
                                Row(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .clickable {
                                            onAlbum(
                                                AlbumFilter(
                                                    by = state.albumBy,
                                                    key = album.key,
                                                    label = album.label.ifEmpty { album.key },
                                                )
                                            )
                                        }
                                        .padding(vertical = 6.dp, horizontal = 2.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                ) {
                                    Checkbox(checked = selected, onCheckedChange = null)
                                    Spacer(Modifier.width(8.dp))
                                    Column(Modifier.weight(1f)) {
                                        Text(
                                            album.label.ifEmpty { album.key },
                                            style = MaterialTheme.typography.bodyMedium,
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                        Text(
                                            "${album.count} 张",
                                            style = MaterialTheme.typography.bodySmall,
                                            color = MaterialTheme.colorScheme.outline,
                                        )
                                    }
                                }
                                HorizontalDivider()
                            }
                        }
                    }
                }
                Spacer(Modifier.height(6.dp))
                Text(
                    "格式",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
                LazyRow(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    item {
                        FilterChip(
                            selected = state.format == null,
                            onClick = { onFormat(null) },
                            label = { Text("全部") },
                        )
                    }
                    items(formats, key = { it }) { format ->
                        FilterChip(
                            selected = state.format == format,
                            onClick = { onFormat(format) },
                            label = { Text(format.uppercase()) },
                        )
                    }
                }
                Spacer(Modifier.height(4.dp))
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .clickable(onClick = onGeo)
                        .padding(vertical = 2.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Checkbox(checked = state.geoOnly, onCheckedChange = null)
                    Spacer(Modifier.width(8.dp))
                    Text("只看带定位的照片", style = MaterialTheme.typography.bodyMedium)
                }
            }
        },
        confirmButton = {
            TextButton(onClick = onClose) { Text("完成") }
        },
        dismissButton = {
            TextButton(onClick = onClear) { Text("清空") }
        },
    )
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
    selecting: Boolean = false,
    selected: Boolean = false,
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
        if (selecting) {
            Box(
                modifier = Modifier
                    .align(Alignment.TopEnd)
                    .padding(4.dp)
                    .size(22.dp)
                    .clip(CircleShape)
                    .background(
                        if (selected) MaterialTheme.colorScheme.primary else Color(0x66000000)
                    )
                    .border(1.dp, Color.White, CircleShape),
                contentAlignment = Alignment.Center,
            ) {
                if (selected) {
                    Icon(
                        Icons.Filled.Check,
                        contentDescription = "已选中",
                        tint = Color.White,
                        modifier = Modifier.size(14.dp),
                    )
                }
            }
        }
    }
}

@Composable
private fun PhotoViewer(
    items: List<MediaItem>,
    startIndex: Int,
    urlOf: (MediaItem) -> String,
    previewUrlOf: (MediaItem) -> String,
    onToggleFavorite: (MediaItem) -> Unit,
    onEditTags: (MediaItem) -> Unit,
    onDownload: (MediaItem) -> Unit,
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
                ViewerImage(
                    item = item,
                    originalUrl = urlOf(item),
                    previewUrl = previewUrlOf(item),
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
                if (current?.favorite == true) {
                    TextButton(
                        onClick = { onEditTags(current) },
                        contentPadding = PaddingValues(horizontal = 6.dp, vertical = 4.dp),
                    ) {
                        Text(
                            "标签",
                            color = Color.White,
                            style = MaterialTheme.typography.labelMedium,
                        )
                    }
                }
                TextButton(onClick = { current?.let(onDownload) }) {
                    Text("下载", color = Color.White)
                }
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
            // 底部信息条：拍摄时间 · 坐标 · AI 标签（都为空时不占位）
            val caption = items.getOrNull(pagerState.currentPage)?.let(::mediaCaption).orEmpty()
            if (caption.isNotEmpty()) {
                Text(
                    text = caption,
                    color = Color.White,
                    style = MaterialTheme.typography.labelSmall,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                    textAlign = TextAlign.Center,
                    modifier = Modifier
                        .align(Alignment.BottomCenter)
                        .fillMaxWidth()
                        .background(Color(0x66000000))
                        .padding(horizontal = 16.dp, vertical = 8.dp),
                )
            }
        }
    }
}

/** 灯箱大图：优先服务端预览（长边 ≤2560），生成失败/格式不支持时回退原文件。 */
@Composable
private fun ViewerImage(item: MediaItem, originalUrl: String, previewUrl: String) {
    var useOriginal by remember(item.path) { mutableStateOf(false) }
    AsyncImage(
        model = if (useOriginal) originalUrl else previewUrl,
        contentDescription = item.name,
        contentScale = ContentScale.Fit,
        modifier = Modifier.fillMaxSize(),
        onError = { useOriginal = true },
    )
}

/** 人物管理：列表可改名或合并到其他人物（人工纠正人脸聚类）。 */
@Composable
private fun PeopleManageDialog(
    people: List<MediaPerson>,
    onRename: (MediaPerson, String) -> Unit,
    onMerge: (MediaPerson, MediaPerson) -> Unit,
    onDismiss: () -> Unit,
) {
    var renameTarget by remember { mutableStateOf<MediaPerson?>(null) }
    var mergeSource by remember { mutableStateOf<MediaPerson?>(null) }
    var nameText by remember { mutableStateOf("") }
    var mergeTargetId by remember { mutableStateOf<Long?>(null) }

    val renaming = renameTarget
    val merging = mergeSource
    when {
        renaming != null -> AlertDialog(
            onDismissRequest = { renameTarget = null },
            title = { Text("人物改名") },
            text = {
                OutlinedTextField(
                    value = nameText,
                    onValueChange = { nameText = it },
                    label = { Text("名称") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
            },
            confirmButton = {
                TextButton(
                    onClick = {
                        val clean = nameText.trim()
                        if (clean.isNotEmpty()) {
                            onRename(renaming, clean)
                            renameTarget = null
                        }
                    },
                    enabled = nameText.isNotBlank(),
                ) { Text("保存") }
            },
            dismissButton = {
                TextButton(onClick = { renameTarget = null }) { Text("取消") }
            },
        )

        merging != null -> {
            val others = people.filter { it.id != merging.id }
            AlertDialog(
                onDismissRequest = { mergeSource = null },
                title = { Text("合并人物") },
                text = {
                    Column(Modifier.fillMaxWidth()) {
                        Text(
                            "把「${merging.name.ifEmpty { "未命名" }}」合并到：",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.outline,
                        )
                        Spacer(Modifier.height(6.dp))
                        if (others.isEmpty()) {
                            Text(
                                "没有可合并的其他人物",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.outline,
                            )
                        }
                        Column(
                            Modifier
                                .fillMaxWidth()
                                .heightIn(max = 260.dp)
                                .verticalScroll(rememberScrollState()),
                        ) {
                            others.forEach { person ->
                                Row(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .clickable { mergeTargetId = person.id }
                                        .padding(vertical = 4.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                ) {
                                    Checkbox(
                                        checked = mergeTargetId == person.id,
                                        onCheckedChange = null,
                                    )
                                    Spacer(Modifier.width(6.dp))
                                    Column(Modifier.weight(1f)) {
                                        Text(
                                            person.name.ifEmpty { "未命名" },
                                            style = MaterialTheme.typography.bodyMedium,
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                        Text(
                                            "${person.count} 张",
                                            style = MaterialTheme.typography.bodySmall,
                                            color = MaterialTheme.colorScheme.outline,
                                        )
                                    }
                                }
                                HorizontalDivider()
                            }
                        }
                    }
                },
                confirmButton = {
                    TextButton(
                        onClick = {
                            val target = others.firstOrNull { it.id == mergeTargetId }
                            if (target != null) {
                                onMerge(merging, target)
                                mergeSource = null
                            }
                        },
                        enabled = mergeTargetId != null,
                    ) { Text("合并") }
                },
                dismissButton = {
                    TextButton(onClick = { mergeSource = null }) { Text("取消") }
                },
            )
        }

        else -> AlertDialog(
            onDismissRequest = onDismiss,
            title = { Text("人物管理") },
            text = {
                Column(
                    Modifier
                        .fillMaxWidth()
                        .heightIn(max = 360.dp)
                        .verticalScroll(rememberScrollState()),
                ) {
                    if (people.isEmpty()) {
                        Text(
                            "暂无人物",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.outline,
                        )
                    }
                    people.forEach { person ->
                        Row(
                            modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Column(Modifier.weight(1f)) {
                                Text(
                                    person.name.ifEmpty { "未命名" },
                                    style = MaterialTheme.typography.bodyMedium,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                                Text(
                                    "${person.count} 张",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.outline,
                                )
                            }
                            TextButton(onClick = {
                                renameTarget = person
                                nameText = person.name
                            }) { Text("改名") }
                            TextButton(onClick = {
                                mergeSource = person
                                mergeTargetId = null
                            }) { Text("合并…") }
                        }
                        HorizontalDivider()
                    }
                }
            },
            confirmButton = {
                TextButton(onClick = onDismiss) { Text("关闭") }
            },
        )
    }
}
