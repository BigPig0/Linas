package com.linas.client.ui.files

import android.Manifest
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import android.widget.Toast
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Add
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.Create
import androidx.compose.material.icons.filled.Delete
import androidx.compose.material.icons.filled.List
import androidx.compose.material.icons.filled.MoreVert
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material.icons.filled.Search
import androidx.compose.material.icons.filled.Star
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Checkbox
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.ListItem
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.content.ContextCompat
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.linas.api.FileEntry
import com.linas.api.FileEntryDetail
import com.linas.api.FileFavorite
import com.linas.api.FileRoot
import com.linas.api.FileSearchHit
import com.linas.api.FileVersionList
import com.linas.api.FsChange
import com.linas.api.FsPaths
import com.linas.api.FsStats
import com.linas.api.MountSaveJob
import com.linas.api.MountTask
import com.linas.client.ui.common.FavoriteTagDialog
import com.linas.client.ui.common.formatSize
import com.linas.client.ui.common.formatStamp
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

@Composable
fun FilesScreen(viewModel: FilesViewModel = viewModel(factory = FilesViewModel.Factory)) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }
    val scope = rememberCoroutineScope()
    val context = LocalContext.current

    LaunchedEffect(state.message) {
        state.message?.let {
            snackbar.showSnackbar(it)
            viewModel.consumeMessage()
        }
    }
    LaunchedEffect(state.error) {
        state.error?.let {
            snackbar.showSnackbar(it)
            viewModel.consumeError()
        }
    }

    BackHandler(
        enabled = state.searchActive || state.favoritesMode || state.root != null
    ) {
        when {
            state.searchActive -> viewModel.closeSearch()
            state.favoritesMode -> viewModel.closeFavorites()
            state.selectionMode -> viewModel.exitSelection()
            state.root != null -> if (state.path.isEmpty()) viewModel.closeRoot() else viewModel.up()
        }
    }

    // Android 9 及以下写公共下载目录需要存储权限；搜索结果/收藏/目录 ZIP 下载共用
    val pendingDownloadAction = remember { mutableStateOf<(() -> Unit)?>(null) }
    val permissionLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.RequestPermission()
    ) { granted ->
        val action = pendingDownloadAction.value
        pendingDownloadAction.value = null
        if (granted && action != null) {
            action()
        } else if (!granted) {
            scope.launch { snackbar.showSnackbar("需要存储权限才能保存到下载目录") }
        }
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
    val onDownload: (FileEntry) -> Unit = { entry ->
        withDownloadPermission { viewModel.download(entry) }
    }
    val onDownloadZip: (FileEntry) -> Unit = { entry ->
        withDownloadPermission { viewModel.downloadZip(entry) }
    }
    val onDownloadSelected: (List<FileEntry>) -> Unit = { entries ->
        withDownloadPermission { viewModel.downloadSelected(entries) }
    }
    val onDownloadVersion: (FileEntry, Long) -> Unit = { entry, version ->
        withDownloadPermission { viewModel.downloadVersion(entry, version) }
    }

    Box(Modifier.fillMaxSize()) {
        Column(Modifier.fillMaxSize()) {
            val pending = state.pendingUpload
            if (pending != null && !state.uploading) {
                PendingUploadBar(
                    pending = pending,
                    onResume = viewModel::resumePending,
                    onDiscard = viewModel::discardPendingUpload,
                )
            }
            Box(Modifier.weight(1f).fillMaxWidth()) {
                when {
                    state.searchActive -> SearchPage(
                        state = state,
                        viewModel = viewModel,
                        onOpenHit = { hit ->
                            if (hit.isDir) {
                                viewModel.openSearchHit(hit)
                            } else {
                                withDownloadPermission { viewModel.openSearchHit(hit) }
                            }
                        },
                    )
                    state.favoritesMode -> FavoritesPage(
                        state = state,
                        viewModel = viewModel,
                        onOpenFavorite = { fav ->
                            if (fav.isDir) {
                                viewModel.openFavorite(fav)
                            } else {
                                withDownloadPermission { viewModel.openFavorite(fav) }
                            }
                        },
                    )
                    state.root == null -> RootList(
                        state = state,
                        onOpen = viewModel::openRoot,
                        onRefresh = viewModel::loadRoots,
                        onSearch = { viewModel.startSearch("") },
                        onFavorites = viewModel::openFavorites,
                    )
                    else -> Browser(
                        state = state,
                        viewModel = viewModel,
                        context = context,
                        onDownload = onDownload,
                        onDownloadZip = onDownloadZip,
                        onDownloadSelected = onDownloadSelected,
                        onDownloadVersion = onDownloadVersion,
                    )
                }
            }
        }
        SnackbarHost(
            hostState = snackbar,
            modifier = Modifier.align(Alignment.BottomCenter).padding(16.dp),
        )
    }
}

@Composable
private fun PendingUploadBar(
    pending: PendingUpload,
    onResume: () -> Unit,
    onDiscard: () -> Unit,
) {
    val percent = if (pending.size > 0) {
        ((pending.offset.toDouble() / pending.size) * 100).toInt().coerceIn(0, 100)
    } else {
        0
    }
    Column(Modifier.fillMaxWidth()) {
        Row(
            modifier = Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 4.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(Modifier.weight(1f)) {
                Text(
                    "未完成上传：${pending.name}",
                    style = MaterialTheme.typography.bodyMedium,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    "已传 $percent%（${formatSize(pending.offset)} / ${formatSize(pending.size)}）",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
            }
            TextButton(onClick = onResume) { Text("继续") }
            TextButton(onClick = onDiscard) { Text("放弃") }
        }
        HorizontalDivider()
    }
}

@Composable
private fun RootList(
    state: FilesUiState,
    onOpen: (FileRoot) -> Unit,
    onRefresh: () -> Unit,
    onSearch: () -> Unit,
    onFavorites: () -> Unit,
) {
    Column(Modifier.fillMaxSize()) {
        Row(
            modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 12.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                "位置",
                style = MaterialTheme.typography.titleLarge,
                modifier = Modifier.weight(1f),
            )
            IconButton(onClick = onFavorites) {
                Icon(Icons.Filled.Star, contentDescription = "收藏")
            }
            IconButton(onClick = onSearch) {
                Icon(Icons.Filled.Search, contentDescription = "搜索网盘")
            }
            IconButton(onClick = onRefresh) {
                Icon(Icons.Filled.Refresh, contentDescription = "刷新")
            }
        }
        if (state.loadingRoots) {
            LinearProgressIndicator(Modifier.fillMaxWidth())
        }
        LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
            items(state.roots, key = { it.key }) { root ->
                ListItem(
                    headlineContent = { Text(root.label.ifEmpty { root.key }) },
                    supportingContent = { Text(rootHint(root)) },
                    modifier = Modifier.clickable { onOpen(root) },
                )
                HorizontalDivider()
            }
        }
    }
}

@Composable
private fun Browser(
    state: FilesUiState,
    viewModel: FilesViewModel,
    context: Context,
    onDownload: (FileEntry) -> Unit,
    onDownloadZip: (FileEntry) -> Unit,
    onDownloadSelected: (List<FileEntry>) -> Unit,
    onDownloadVersion: (FileEntry, Long) -> Unit,
) {
    var creating by remember { mutableStateOf(false) }
    var renameTarget by remember { mutableStateOf<FileEntry?>(null) }
    var deleteTarget by remember { mutableStateOf<FileEntry?>(null) }
    var shareTarget by remember { mutableStateOf<FileEntry?>(null) }
    var favoriteTarget by remember { mutableStateOf<FileEntry?>(null) }
    var versionsTarget by remember { mutableStateOf<FileEntry?>(null) }
    var moveTarget by remember { mutableStateOf<FileEntry?>(null) }
    var batchMove by remember { mutableStateOf(false) }
    var batchDelete by remember { mutableStateOf(false) }
    var infoTarget by remember { mutableStateOf<FileEntry?>(null) }
    var detailTarget by remember { mutableStateOf<FileEntry?>(null) }
    var mountTaskOpen by remember { mutableStateOf(false) }
    var mountTasksOpen by remember { mutableStateOf(false) }
    var pushOpen by remember { mutableStateOf(false) }
    var transferOpen by remember { mutableStateOf(false) }
    var saveTarget by remember { mutableStateOf<FileEntry?>(null) }
    var copyMountTarget by remember { mutableStateOf<FileEntry?>(null) }

    val uploadLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.OpenMultipleDocuments()
    ) { uris ->
        if (uris.isNotEmpty()) viewModel.upload(uris)
    }

    Column(Modifier.fillMaxSize()) {
        if (state.selectionMode) {
            Row(
                modifier = Modifier.fillMaxWidth().padding(horizontal = 4.dp, vertical = 4.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                IconButton(onClick = { viewModel.exitSelection() }) {
                    Icon(Icons.Filled.Close, contentDescription = "退出多选")
                }
                Text(
                    "已选 ${state.selected.size} 项",
                    style = MaterialTheme.typography.titleMedium,
                    modifier = Modifier.weight(1f),
                )
                TextButton(onClick = {
                    if (state.entries.isNotEmpty() &&
                        state.selected.size == state.entries.size
                    ) {
                        viewModel.clearSelected()
                    } else {
                        viewModel.selectAll()
                    }
                }) {
                    Text(
                        if (state.entries.isNotEmpty() &&
                            state.selected.size == state.entries.size
                        ) "取消全选" else "全选"
                    )
                }
                if (state.writable && state.root?.isMount == false) {
                    TextButton(
                        onClick = { batchMove = true },
                        enabled = state.selected.isNotEmpty(),
                    ) { Text("移动") }
                }
                TextButton(
                    onClick = {
                        onDownloadSelected(
                            state.entries.filter { it.name in state.selected }
                        )
                    },
                    enabled = state.selected.isNotEmpty(),
                ) { Text("下载") }
                IconButton(
                    onClick = { batchDelete = true },
                    enabled = state.selected.isNotEmpty(),
                ) {
                    Icon(Icons.Filled.Delete, contentDescription = "删除所选")
                }
            }
        } else {
            Row(
                modifier = Modifier.fillMaxWidth().padding(horizontal = 4.dp, vertical = 4.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                IconButton(onClick = { viewModel.up() }) {
                    Icon(Icons.Filled.ArrowBack, contentDescription = "返回")
                }
                Column(Modifier.weight(1f)) {
                    Text(
                        state.root?.label.orEmpty(),
                        style = MaterialTheme.typography.titleMedium,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        if (state.path.isEmpty()) "/" else "/${state.path}",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                IconButton(onClick = { viewModel.startSearch(state.path) }) {
                    Icon(Icons.Filled.Search, contentDescription = "搜索")
                }
                IconButton(
                    onClick = { uploadLauncher.launch(arrayOf("*/*")) },
                    enabled = state.writable && !state.uploading,
                ) {
                    Icon(Icons.Filled.Add, contentDescription = "上传")
                }
                IconButton(onClick = { creating = true }, enabled = state.writable) {
                    Icon(Icons.Filled.Create, contentDescription = "新建文件夹")
                }
                Box {
                    var sortOpen by remember { mutableStateOf(false) }
                    IconButton(onClick = { sortOpen = true }) {
                        Icon(Icons.Filled.List, contentDescription = "排序")
                    }
                    DropdownMenu(
                        expanded = sortOpen,
                        onDismissRequest = { sortOpen = false },
                    ) {
                        listOf(
                            "name" to "名称",
                            "mtime" to "修改时间",
                            "size" to "大小",
                        ).forEach { (key, label) ->
                            DropdownMenuItem(
                                text = {
                                    val arrow = when {
                                        state.sortKey != key -> ""
                                        state.sortDesc -> " ↓"
                                        else -> " ↑"
                                    }
                                    Text(label + arrow)
                                },
                                onClick = {
                                    sortOpen = false
                                    viewModel.setSort(key)
                                },
                            )
                        }
                    }
                }
                IconButton(onClick = { viewModel.refresh() }) {
                    Icon(Icons.Filled.Refresh, contentDescription = "刷新")
                }
            }
        }

        val mountRoot = state.root?.takeIf { it.isMount }
        if (mountRoot != null) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState())
                    .padding(horizontal = 12.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                TextButton(
                    onClick = { mountTaskOpen = true },
                    enabled = state.writable && mountRoot.mountId != null,
                ) { Text("离线下载") }
                TextButton(onClick = { mountTasksOpen = true }) { Text("离线任务") }
                TextButton(
                    onClick = { pushOpen = true },
                    enabled = state.writable && mountRoot.mountId != null,
                ) { Text("从网盘上传") }
                TextButton(onClick = { transferOpen = true }) { Text("传输任务") }
            }
        }

        if (state.loading) {
            LinearProgressIndicator(Modifier.fillMaxWidth())
        }

        if (state.uploading) {
            val hasProgress = state.uploadTotal > 0
            val fraction = if (hasProgress) {
                (state.uploadDone.toFloat() / state.uploadTotal).coerceIn(0f, 1f)
            } else {
                0f
            }
            if (hasProgress) {
                LinearProgressIndicator(
                    progress = { fraction },
                    modifier = Modifier.fillMaxWidth(),
                )
            } else {
                LinearProgressIndicator(Modifier.fillMaxWidth())
            }
            val label = when {
                state.uploadName.isEmpty() -> "正在准备上传"
                hasProgress -> "正在上传 ${state.uploadName} · ${(fraction * 100).toInt()}%"
                else -> "正在上传 ${state.uploadName}"
            }
            Text(
                label,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
                modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 4.dp),
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }

        if (state.entries.isEmpty() && !state.loading) {
            Box(Modifier.weight(1f).fillMaxWidth(), contentAlignment = Alignment.Center) {
                Text("空目录", color = MaterialTheme.colorScheme.outline)
            }
        } else {
            LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                items(state.entries, key = { it.name }) { entry ->
                    FileRow(
                        entry = entry,
                        onClick = {
                            if (entry.isDir) viewModel.openDir(entry) else onDownload(entry)
                        },
                        canShare = canShareEntry(state.root),
                        canVersions = state.root?.capabilities?.versions == true && !entry.isDir,
                        canMove = state.writable && state.root?.isMount == false,
                        canSelect = state.writable,
                        canInfo = state.root?.isMount == false && entry.isDir,
                        canDetail = state.root?.isMount == true || !entry.isDir,
                        canSaveToLinas = state.root?.isMount == true && state.root?.mountId != null,
                        canCopyMount = state.root?.isMount == true &&
                            state.root?.mountId != null && state.writable,
                        onSaveToLinas = { saveTarget = entry },
                        onCopyMount = { copyMountTarget = entry },
                        onInfo = { infoTarget = entry },
                        onDetail = { detailTarget = entry },
                        selectionMode = state.selectionMode,
                        selected = entry.name in state.selected,
                        onSelectMode = { viewModel.startSelection(entry) },
                        onToggleSelect = { viewModel.toggleSelected(entry.name) },
                        onVersions = { versionsTarget = entry },
                        onMove = { moveTarget = entry },
                        onRename = { renameTarget = entry },
                        onShare = { shareTarget = entry },
                        onDelete = { deleteTarget = entry },
                        onFavorite = { favoriteTarget = entry },
                        onZip = { onDownloadZip(entry) },
                    )
                    HorizontalDivider()
                }
            }
        }
    }

    if (creating) {
        NameDialog(
            title = "新建文件夹",
            initial = "",
            confirmText = "创建",
            onDismiss = { creating = false },
            onConfirm = { name ->
                creating = false
                viewModel.mkdir(name)
            },
        )
    }

    renameTarget?.let { entry ->
        NameDialog(
            title = "重命名",
            initial = entry.name,
            confirmText = "确定",
            onDismiss = { renameTarget = null },
            onConfirm = { name ->
                renameTarget = null
                viewModel.rename(entry, name)
            },
        )
    }

    infoTarget?.let { entry ->
        FolderInfoDialog(
            entry = entry,
            loadStats = { viewModel.fileStats(entry) },
            loadActivity = { viewModel.fileActivity(entry) },
            onDismiss = { infoTarget = null },
        )
    }

    detailTarget?.let { entry ->
        EntryInfoDialog(
            entry = entry,
            load = { viewModel.entryDetail(entry) },
            onDismiss = { detailTarget = null },
        )
    }

    if (batchDelete) {
        AlertDialog(
            onDismissRequest = { batchDelete = false },
            title = { Text("删除所选") },
            text = {
                Text("确认删除选中的 ${state.selected.size} 项？文件会移入回收站。")
            },
            confirmButton = {
                TextButton(onClick = {
                    batchDelete = false
                    viewModel.deleteSelected()
                }) { Text("删除") }
            },
            dismissButton = {
                TextButton(onClick = { batchDelete = false }) { Text("取消") }
            },
        )
    }

    moveTarget?.let { entry ->
        val root = state.root
        if (root != null) {
            MoveDialog(
                root = root,
                subject = entry.name,
                startPath = state.path,
                listDirs = viewModel::listDirs,
                onDismiss = { moveTarget = null },
                onConfirm = { dir ->
                    moveTarget = null
                    viewModel.move(entry, dir)
                },
            )
        }
    }

    if (batchMove) {
        val root = state.root
        if (root != null) {
            MoveDialog(
                root = root,
                subject = "已选 ${state.selected.size} 项",
                startPath = state.path,
                listDirs = viewModel::listDirs,
                onDismiss = { batchMove = false },
                onConfirm = { dir ->
                    val targets = state.entries.filter { it.name in state.selected }
                    batchMove = false
                    viewModel.moveSelected(targets, dir)
                },
            )
        }
    }

    deleteTarget?.let { entry ->
        AlertDialog(
            onDismissRequest = { deleteTarget = null },
            title = { Text("删除") },
            text = { Text("确认删除「${entry.name}」？") },
            confirmButton = {
                TextButton(onClick = {
                    deleteTarget = null
                    viewModel.delete(entry)
                }) { Text("删除") }
            },
            dismissButton = {
                TextButton(onClick = { deleteTarget = null }) { Text("取消") }
            },
        )
    }

    shareTarget?.let { entry ->
        val mountMode = state.root?.isMount == true
        ShareDialog(
            name = entry.name,
            mountMode = mountMode,
            onDismiss = { shareTarget = null },
            onConfirm = { password, expiresSec, maxDownloads ->
                shareTarget = null
                if (mountMode) {
                    viewModel.createMountShareLink(entry, password, expiresSec, maxDownloads)
                } else {
                    viewModel.createShareLink(entry, password, expiresSec)
                }
            },
        )
    }

    favoriteTarget?.let { entry ->
        FavoriteTagDialog(
            subject = entry.name,
            onDismiss = { favoriteTarget = null },
            onConfirm = { tags ->
                favoriteTarget = null
                viewModel.favoriteEntry(entry, tags)
            },
        )
    }

    versionsTarget?.let { entry ->
        VersionsDialog(
            entry = entry,
            viewModel = viewModel,
            onDismiss = { versionsTarget = null },
            onDownload = { version -> onDownloadVersion(entry, version) },
        )
    }

    state.shareLink?.let { link ->
        ShareResultDialog(
            url = viewModel.shareUrl(link.url),
            hasPassword = link.hasPassword,
            onDismiss = viewModel::consumeShareLink,
        )
    }

    if (mountTaskOpen) {
        var url by remember { mutableStateOf("") }
        AlertDialog(
            onDismissRequest = { mountTaskOpen = false },
            title = { Text("离线下载到挂载点") },
            text = {
                Column {
                    Text(
                        "保存到：${state.path.ifEmpty { "/" }}",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                    Spacer(Modifier.height(8.dp))
                    OutlinedTextField(
                        value = url,
                        onValueChange = { url = it },
                        label = { Text("下载地址（http/https）") },
                        singleLine = true,
                    )
                }
            },
            confirmButton = {
                TextButton(
                    onClick = {
                        mountTaskOpen = false
                        viewModel.createMountTask(url)
                    },
                    enabled = url.isNotBlank(),
                ) { Text("添加") }
            },
            dismissButton = {
                TextButton(onClick = { mountTaskOpen = false }) { Text("取消") }
            },
        )
    }

    if (mountTasksOpen) {
        MountTasksDialog(
            load = { viewModel.mountTasks() },
            cancel = { id -> viewModel.cancelMountTask(id) },
            remove = { id -> viewModel.deleteMountTask(id) },
            onDismiss = { mountTasksOpen = false },
        )
    }

    saveTarget?.let { entry ->
        SaveToLinasDialog(
            entry = entry,
            roots = state.roots.filter { it.writable },
            onDismiss = { saveTarget = null },
            onConfirm = { rootKey, dir ->
                saveTarget = null
                viewModel.saveMountEntry(entry, rootKey, dir)
            },
        )
    }

    copyMountTarget?.let { entry ->
        val fromMount = state.root?.mountId
        if (fromMount != null) {
            CopyMountDialog(
                entry = entry,
                fromMount = fromMount,
                targets = state.roots.filter {
                    it.isMount && it.mountId != null && it.writable
                },
                onDismiss = { copyMountTarget = null },
                onConfirm = { toMount, toPath, move ->
                    copyMountTarget = null
                    viewModel.copyMountEntry(entry, fromMount, toMount, toPath, move)
                },
            )
        }
    }

    if (pushOpen) {
        PushToMountDialog(
            roots = state.roots.filter { it.key != state.root?.key },
            targetPath = state.path,
            onDismiss = { pushOpen = false },
            onConfirm = { rootKey, paths ->
                pushOpen = false
                viewModel.pushToMount(rootKey, paths)
            },
        )
    }

    if (transferOpen) {
        MountTransferTasksDialog(
            load = { viewModel.mountSaveTasks() },
            onDismiss = { transferOpen = false },
        )
    }
}

@Composable
private fun SearchPage(
    state: FilesUiState,
    viewModel: FilesViewModel,
    onOpenHit: (FileSearchHit) -> Unit,
) {
    Column(Modifier.fillMaxSize()) {
        Row(
            modifier = Modifier.fillMaxWidth().padding(horizontal = 4.dp, vertical = 6.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            IconButton(onClick = viewModel::closeSearch) {
                Icon(Icons.Filled.ArrowBack, contentDescription = "返回")
            }
            OutlinedTextField(
                value = state.searchQuery,
                onValueChange = viewModel::updateSearchQuery,
                modifier = Modifier.weight(1f),
                singleLine = true,
                placeholder = {
                    Text(
                        if (state.searchPath.isNotEmpty()) "在 /${state.searchPath} 中搜索"
                        else if (state.root?.isMount == true) "搜索当前挂载点"
                        else "搜索我的网盘",
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                keyboardOptions = KeyboardOptions(imeAction = ImeAction.Search),
                keyboardActions = KeyboardActions(onSearch = { viewModel.submitSearch() }),
            )
            IconButton(onClick = { viewModel.submitSearch() }) {
                Icon(Icons.Filled.Search, contentDescription = "搜索")
            }
        }
        if (state.searching) {
            LinearProgressIndicator(Modifier.fillMaxWidth())
        }
        when {
            state.searchQuery.isBlank() -> {
                Box(
                    Modifier.weight(1f).fillMaxWidth(),
                    contentAlignment = Alignment.Center,
                ) {
                    Text(
                        if (state.root?.isMount == true) "输入关键字搜索挂载点（仅本地文件夹挂载支持）"
                        else "输入关键字搜索网盘",
                        color = MaterialTheme.colorScheme.outline,
                    )
                }
            }
            state.searchHits.isEmpty() && !state.searching -> {
                Box(
                    Modifier.weight(1f).fillMaxWidth(),
                    contentAlignment = Alignment.Center,
                ) {
                    Text("没有找到匹配项", color = MaterialTheme.colorScheme.outline)
                }
            }
            else -> {
                Text(
                    text = "共 ${state.searchTotal} 项" +
                        if (state.searchPath.isNotEmpty()) "（/${state.searchPath}）" else "",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                    modifier = Modifier.padding(horizontal = 16.dp, vertical = 4.dp),
                )
                LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                    items(state.searchHits, key = { "${it.root}:${it.path}" }) { hit ->
                        ListItem(
                            headlineContent = {
                                Text(
                                    hit.name,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            },
                            supportingContent = {
                                Text(
                                    text = listOfNotNull(
                                        "/" + hit.path,
                                        if (hit.isDir) "文件夹" else formatSize(hit.size),
                                    ).joinToString(" · "),
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            },
                            modifier = Modifier.clickable { onOpenHit(hit) },
                        )
                        HorizontalDivider()
                    }
                    if (state.root?.isMount == true && state.searchHits.size < state.searchTotal) {
                        item(key = "search-more-hint") {
                            Text(
                                "仅显示前 ${state.searchHits.size} 项，请缩小搜索范围",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.outline,
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .padding(horizontal = 16.dp, vertical = 8.dp),
                            )
                        }
                    } else if (state.searchHits.size < state.searchTotal) {
                        item(key = "search-more") {
                            Row(
                                modifier = Modifier.fillMaxWidth().padding(8.dp),
                                horizontalArrangement = Arrangement.Center,
                                verticalAlignment = Alignment.CenterVertically,
                            ) {
                                if (state.searchLoadingMore) {
                                    LinearProgressIndicator(Modifier.width(120.dp))
                                } else {
                                    TextButton(onClick = viewModel::loadMoreSearch) {
                                        Text(
                                            "加载更多（${state.searchHits.size}/${state.searchTotal}）"
                                        )
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun FavoritesPage(
    state: FilesUiState,
    viewModel: FilesViewModel,
    onOpenFavorite: (FileFavorite) -> Unit,
) {
    var retagTarget by remember { mutableStateOf<FileFavorite?>(null) }
    Column(Modifier.fillMaxSize()) {
        Row(
            modifier = Modifier.fillMaxWidth().padding(horizontal = 4.dp, vertical = 6.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            IconButton(onClick = viewModel::closeFavorites) {
                Icon(Icons.Filled.ArrowBack, contentDescription = "返回")
            }
            Text(
                "文件收藏",
                style = MaterialTheme.typography.titleMedium,
                modifier = Modifier.weight(1f),
            )
            IconButton(onClick = viewModel::loadFavorites) {
                Icon(Icons.Filled.Refresh, contentDescription = "刷新")
            }
        }
        if (state.favoriteTags.isNotEmpty()) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState())
                    .padding(horizontal = 12.dp, vertical = 4.dp),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                FilterChip(
                    selected = state.favoriteTag == null,
                    onClick = { viewModel.selectFavoriteTag(null) },
                    label = { Text("全部标签") },
                )
                FilterChip(
                    selected = state.favoriteTag == "-",
                    onClick = { viewModel.selectFavoriteTag("-") },
                    label = { Text("默认") },
                )
                state.favoriteTags.forEach { tag ->
                    FilterChip(
                        selected = state.favoriteTag == tag.tag,
                        onClick = { viewModel.selectFavoriteTag(tag.tag) },
                        label = { Text("${tag.tag} · ${tag.count}") },
                    )
                }
            }
        }
        if (state.loadingFavorites) {
            LinearProgressIndicator(Modifier.fillMaxWidth())
        }
        if (state.favorites.isEmpty() && !state.loadingFavorites) {
            Box(
                Modifier.weight(1f).fillMaxWidth(),
                contentAlignment = Alignment.Center,
            ) {
                Text("暂无收藏", color = MaterialTheme.colorScheme.outline)
            }
        } else {
            LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                items(state.favorites, key = { "${it.root}:${it.path}" }) { fav ->
                    FavoriteRow(
                        fav = fav,
                        onClick = { onOpenFavorite(fav) },
                        onRetag = { retagTarget = fav },
                        onUnfavorite = { viewModel.unfavorite(fav) },
                    )
                    HorizontalDivider()
                }
            }
        }
        retagTarget?.let { fav ->
            FavoriteTagDialog(
                subject = fav.name.ifEmpty { fav.path.substringAfterLast('/') },
                initial = fav.tags,
                onDismiss = { retagTarget = null },
                onConfirm = { tags ->
                    retagTarget = null
                    viewModel.retagFavorite(fav, tags)
                },
            )
        }
    }
}

@Composable
private fun FavoriteRow(
    fav: FileFavorite,
    onClick: () -> Unit,
    onRetag: () -> Unit,
    onUnfavorite: () -> Unit,
) {
    var menuOpen by remember { mutableStateOf(false) }
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onClick)
            .padding(horizontal = 16.dp, vertical = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(if (fav.isDir) "📁" else "📄", fontSize = 20.sp)
        Spacer(Modifier.width(12.dp))
        Column(Modifier.weight(1f)) {
            Text(
                fav.name.ifEmpty { fav.path.substringAfterLast('/') },
                style = MaterialTheme.typography.bodyLarge,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            val meta = buildList {
                add("/" + fav.path)
                add(if (fav.isDir) "文件夹" else formatSize(fav.size))
                if (!fav.exists) add("已不存在")
                if (fav.tags.isNotEmpty()) add("标签：" + fav.tags.joinToString("、"))
            }.joinToString(" · ")
            Text(
                meta,
                style = MaterialTheme.typography.bodySmall,
                color = if (fav.exists) MaterialTheme.colorScheme.outline
                else MaterialTheme.colorScheme.error,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
            )
        }
        Box {
            IconButton(onClick = { menuOpen = true }) {
                Icon(Icons.Filled.MoreVert, contentDescription = "更多")
            }
            DropdownMenu(expanded = menuOpen, onDismissRequest = { menuOpen = false }) {
                DropdownMenuItem(
                    text = { Text("编辑标签") },
                    onClick = {
                        menuOpen = false
                        onRetag()
                    },
                )
                DropdownMenuItem(
                    text = { Text("取消收藏") },
                    onClick = {
                        menuOpen = false
                        onUnfavorite()
                    },
                )
            }
        }
    }
}

@Composable
private fun VersionsDialog(
    entry: FileEntry,
    viewModel: FilesViewModel,
    onDismiss: () -> Unit,
    onDownload: (Long) -> Unit,
) {
    val scope = rememberCoroutineScope()
    var loading by remember { mutableStateOf(true) }
    var data by remember { mutableStateOf<FileVersionList?>(null) }
    var error by remember { mutableStateOf<String?>(null) }
    var busy by remember { mutableStateOf(false) }
    var reloadKey by remember { mutableStateOf(0) }
    var restoreTarget by remember { mutableStateOf<Long?>(null) }

    LaunchedEffect(reloadKey) {
        loading = true
        error = null
        val result = runCatching { viewModel.versions(entry) }
        loading = false
        result.onSuccess { data = it }.onFailure { error = it.message ?: "读取历史版本失败" }
    }

    AlertDialog(
        onDismissRequest = { if (!busy) onDismiss() },
        title = { Text("历史版本 · ${entry.name}") },
        text = {
            Column {
                if (loading) {
                    LinearProgressIndicator(Modifier.fillMaxWidth())
                }
                error?.let {
                    Text(
                        it,
                        color = MaterialTheme.colorScheme.error,
                        style = MaterialTheme.typography.bodySmall,
                    )
                    Spacer(Modifier.height(6.dp))
                }
                val list = data
                if (list == null) {
                    if (!loading && error == null) {
                        Text(
                            "暂无版本记录",
                            color = MaterialTheme.colorScheme.outline,
                            style = MaterialTheme.typography.bodySmall,
                        )
                    }
                } else {
                    Text(
                        "当前版本 v${list.currentVersion} · 共 ${list.versions.size} 个历史版本",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                    Spacer(Modifier.height(8.dp))
                    if (list.versions.isEmpty()) {
                        Text(
                            "暂无历史版本",
                            color = MaterialTheme.colorScheme.outline,
                            style = MaterialTheme.typography.bodySmall,
                        )
                    } else {
                        LazyColumn(Modifier.heightIn(max = 340.dp)) {
                            items(list.versions, key = { it.version }) { item ->
                                Row(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .padding(vertical = 6.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                ) {
                                    Column(Modifier.weight(1f)) {
                                        Text(
                                            "版本 v${item.version}",
                                            style = MaterialTheme.typography.bodyMedium,
                                        )
                                        val meta = buildList {
                                            formatStamp(item.createdAt).takeIf { it.isNotEmpty() }
                                                ?.let { add(it) }
                                            add(formatSize(item.size))
                                            if (item.reason.isNotBlank()) add(item.reason)
                                            if (item.createdBy.isNotBlank()) add("by ${item.createdBy}")
                                        }.joinToString(" · ")
                                        Text(
                                            meta,
                                            style = MaterialTheme.typography.bodySmall,
                                            color = MaterialTheme.colorScheme.outline,
                                            maxLines = 2,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                    }
                                    TextButton(
                                        onClick = { onDownload(item.version) },
                                        enabled = !busy,
                                    ) { Text("下载") }
                                    TextButton(
                                        onClick = { restoreTarget = item.version },
                                        enabled = !busy,
                                    ) { Text("恢复") }
                                }
                                HorizontalDivider()
                            }
                        }
                    }
                }
            }
        },
        confirmButton = {
            TextButton(onClick = { if (!busy) onDismiss() }) { Text("关闭") }
        },
    )

    restoreTarget?.let { version ->
        AlertDialog(
            onDismissRequest = { if (!busy) restoreTarget = null },
            title = { Text("恢复历史版本") },
            text = {
                Text("把「${entry.name}」恢复为版本 v$version？恢复后目录会自动刷新。")
            },
            confirmButton = {
                TextButton(
                    enabled = !busy,
                    onClick = {
                        if (busy) return@TextButton
                        busy = true
                        scope.launch {
                            val result = runCatching { viewModel.restoreVersion(entry, version) }
                            busy = false
                            restoreTarget = null
                            result.onFailure { error = it.message ?: "恢复失败" }
                            if (result.isSuccess) reloadKey++
                        }
                    },
                ) { Text("恢复") }
            },
            dismissButton = {
                TextButton(
                    onClick = { restoreTarget = null },
                    enabled = !busy,
                ) { Text("取消") }
            },
        )
    }
}

@Composable
private fun FileRow(
    entry: FileEntry,
    onClick: () -> Unit,
    canShare: Boolean,
    canVersions: Boolean,
    canMove: Boolean,
    canSelect: Boolean,
    canInfo: Boolean,
    canDetail: Boolean,
    canSaveToLinas: Boolean,
    canCopyMount: Boolean,
    onSaveToLinas: () -> Unit,
    onCopyMount: () -> Unit,
    onInfo: () -> Unit,
    onDetail: () -> Unit,
    selectionMode: Boolean,
    selected: Boolean,
    onSelectMode: () -> Unit,
    onToggleSelect: () -> Unit,
    onVersions: () -> Unit,
    onMove: () -> Unit,
    onRename: () -> Unit,
    onShare: () -> Unit,
    onDelete: () -> Unit,
    onFavorite: () -> Unit,
    onZip: () -> Unit,
) {
    var menuOpen by remember { mutableStateOf(false) }

    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clickable { if (selectionMode) onToggleSelect() else onClick() }
            .padding(horizontal = if (selectionMode) 4.dp else 16.dp, vertical = 12.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        if (selectionMode) {
            Checkbox(checked = selected, onCheckedChange = { onToggleSelect() })
        }
        Text(if (entry.isDir) "📁" else "📄", fontSize = 20.sp)
        Spacer(Modifier.width(12.dp))
        Column(Modifier.weight(1f)) {
            Text(
                entry.name,
                style = MaterialTheme.typography.bodyLarge,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                subtitle(entry),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
            )
        }
        Box {
            IconButton(onClick = { menuOpen = true }) {
                Icon(Icons.Filled.MoreVert, contentDescription = "更多")
            }
            DropdownMenu(expanded = menuOpen, onDismissRequest = { menuOpen = false }) {
                if (canSelect) {
                    DropdownMenuItem(
                        text = { Text("多选") },
                        onClick = {
                            menuOpen = false
                            onSelectMode()
                        },
                    )
                }
                DropdownMenuItem(
                    text = { Text("收藏…") },
                    onClick = {
                        menuOpen = false
                        onFavorite()
                    },
                )
                if (entry.isDir) {
                    DropdownMenuItem(
                        text = { Text("打包下载（ZIP）") },
                        onClick = {
                            menuOpen = false
                            onZip()
                        },
                    )
                }
                if (canInfo) {
                    DropdownMenuItem(
                        text = { Text("属性与最近活动") },
                        onClick = {
                            menuOpen = false
                            onInfo()
                        },
                    )
                }
                if (canDetail) {
                    DropdownMenuItem(
                        text = { Text("属性") },
                        onClick = {
                            menuOpen = false
                            onDetail()
                        },
                    )
                }
                if (canVersions) {
                    DropdownMenuItem(
                        text = { Text("历史版本…") },
                        onClick = {
                            menuOpen = false
                            onVersions()
                        },
                    )
                }
                if (canSaveToLinas) {
                    DropdownMenuItem(
                        text = { Text("转存到我的空间…") },
                        onClick = {
                            menuOpen = false
                            onSaveToLinas()
                        },
                    )
                }
                if (canCopyMount) {
                    DropdownMenuItem(
                        text = { Text("复制/移动到挂载…") },
                        onClick = {
                            menuOpen = false
                            onCopyMount()
                        },
                    )
                }
                DropdownMenuItem(
                    text = { Text("重命名") },
                    onClick = {
                        menuOpen = false
                        onRename()
                    },
                )
                if (canMove) {
                    DropdownMenuItem(
                        text = { Text("移动到…") },
                        onClick = {
                            menuOpen = false
                            onMove()
                        },
                    )
                }
                if (canShare) {
                    DropdownMenuItem(
                        text = { Text("创建分享链接") },
                        onClick = {
                            menuOpen = false
                            onShare()
                        },
                    )
                }
                DropdownMenuItem(
                    text = { Text("删除") },
                    onClick = {
                        menuOpen = false
                        onDelete()
                    },
                )
            }
        }
    }
}

@Composable
private fun NameDialog(
    title: String,
    initial: String,
    confirmText: String,
    onDismiss: () -> Unit,
    onConfirm: (String) -> Unit,
) {
    var value by remember { mutableStateOf(initial) }
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(title) },
        text = {
            OutlinedTextField(
                value = value,
                onValueChange = { value = it },
                label = { Text("名称") },
                singleLine = true,
            )
        },
        confirmButton = {
            TextButton(
                onClick = { onConfirm(value) },
                enabled = value.isNotBlank(),
            ) { Text(confirmText) }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("取消") }
        },
    )
}

@Composable
private fun ShareDialog(
    name: String,
    mountMode: Boolean,
    onDismiss: () -> Unit,
    onConfirm: (password: String, expiresSec: Long, maxDownloads: Int) -> Unit,
) {
    var password by remember { mutableStateOf("") }
    var expiry by remember { mutableIntStateOf(0) }
    var customDays by remember { mutableStateOf("") }
    var maxDownloadsText by remember { mutableStateOf("") }
    val options = listOf(0L to "永久", 7 * 86400L to "7 天", 30 * 86400L to "30 天")
    val customIndex = options.size
    // 服务端上限 365 天（超过会按永久处理），这里提前夹住
    val customSec = customDays.trim().toLongOrNull()?.takeIf { it in 1..365 }?.times(86400L)
    val expiresSec = if (expiry == customIndex) customSec else options.getOrNull(expiry)?.first

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("分享「$name」") },
        text = {
            Column {
                OutlinedTextField(
                    value = password,
                    onValueChange = { password = it },
                    label = { Text("访问口令（可空）") },
                    singleLine = true,
                )
                Spacer(Modifier.height(12.dp))
                Text("有效期", style = MaterialTheme.typography.bodySmall)
                Row(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    modifier = Modifier.horizontalScroll(rememberScrollState()),
                ) {
                    options.forEachIndexed { index, (_, label) ->
                        FilterChip(
                            selected = expiry == index,
                            onClick = { expiry = index },
                            label = { Text(label) },
                        )
                    }
                    FilterChip(
                        selected = expiry == customIndex,
                        onClick = { expiry = customIndex },
                        label = { Text("自定义") },
                    )
                }
                if (expiry == customIndex) {
                    Spacer(Modifier.height(8.dp))
                    OutlinedTextField(
                        value = customDays,
                        onValueChange = { customDays = it.filter(Char::isDigit).take(3) },
                        label = { Text("天数（1–365）") },
                        singleLine = true,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                        isError = customDays.isNotEmpty() && customSec == null,
                    )
                }
                if (mountMode) {
                    Spacer(Modifier.height(8.dp))
                    OutlinedTextField(
                        value = maxDownloadsText,
                        onValueChange = { maxDownloadsText = it.filter(Char::isDigit).take(6) },
                        label = { Text("最大下载次数（0=不限）") },
                        singleLine = true,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                    )
                }
            }
        },
        confirmButton = {
            TextButton(
                onClick = {
                    expiresSec?.let {
                        onConfirm(password, it, maxDownloadsText.toIntOrNull() ?: 0)
                    }
                },
                enabled = expiresSec != null,
            ) { Text("创建") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("取消") }
        },
    )
}

@Composable
private fun ShareResultDialog(url: String, hasPassword: Boolean, onDismiss: () -> Unit) {
    val context = LocalContext.current
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("分享链接已创建") },
        text = {
            Column {
                SelectionContainer {
                    Text(url, style = MaterialTheme.typography.bodyMedium)
                }
                if (hasPassword) {
                    Spacer(Modifier.height(8.dp))
                    Text(
                        "访问者需要输入你设置的口令",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                }
            }
        },
        confirmButton = {
            TextButton(onClick = {
                val clipboard =
                    context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
                clipboard?.setPrimaryClip(ClipData.newPlainText("分享链接", url))
                Toast.makeText(context, "已复制链接", Toast.LENGTH_SHORT).show()
                onDismiss()
            }) { Text("复制") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("关闭") }
        },
    )
}

private fun rootHint(root: FileRoot): String = when {
    root.isMount && (root.readOnly || !root.writable) -> "本地文件夹 · 只读"
    root.isMount -> "本地文件夹"
    else -> "我的网盘"
}

private fun subtitle(entry: FileEntry): String {
    val time = formatTime(entry.mtime)
    if (entry.isDir) return time
    val size = formatSize(entry.size)
    return if (time.isEmpty()) size else "$size · $time"
}

private fun formatSize(bytes: Long): String {
    if (bytes < 1024) return "$bytes B"
    val units = arrayOf("KB", "MB", "GB", "TB")
    var value = bytes.toDouble() / 1024
    var index = 0
    while (value >= 1024 && index < units.lastIndex) {
        value /= 1024
        index++
    }
    return String.format(Locale.getDefault(), "%.1f %s", value, units[index])
}

private fun formatTime(value: Long): String {
    if (value <= 0) return ""
    val millis = if (value > 10_000_000_000L) value else value * 1000
    return SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.getDefault()).format(Date(millis))
}

/**
 * 「移动到…」目录选择器：只列子目录，可在目标 root 内逐级浏览；
 * [listDirs] 直接读服务端目录（不改动当前浏览状态）。
 */
@Composable
private fun MoveDialog(
    root: FileRoot,
    subject: String,
    startPath: String,
    listDirs: suspend (FileRoot, String) -> List<FileEntry>,
    onDismiss: () -> Unit,
    onConfirm: (String) -> Unit,
) {
    var dir by remember { mutableStateOf(startPath) }
    var dirs by remember { mutableStateOf<List<FileEntry>>(emptyList()) }
    var loading by remember { mutableStateOf(true) }
    var failed by remember { mutableStateOf(false) }

    LaunchedEffect(dir) {
        loading = true
        failed = false
        try {
            dirs = listDirs(root, dir)
        } catch (e: Exception) {
            dirs = emptyList()
            failed = true
        } finally {
            loading = false
        }
    }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("移动到") },
        text = {
            Column(Modifier.fillMaxWidth().heightIn(max = 380.dp)) {
                Text(
                    subject,
                    style = MaterialTheme.typography.bodyMedium,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    "${root.label}：${FsPaths.display(dir)}",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
                if (loading) {
                    Spacer(Modifier.height(6.dp))
                    LinearProgressIndicator(Modifier.fillMaxWidth())
                }
                if (failed) {
                    Spacer(Modifier.height(6.dp))
                    Text(
                        "读取目录失败",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                }
                Spacer(Modifier.height(6.dp))
                Column(
                    Modifier
                        .fillMaxWidth()
                        .verticalScroll(rememberScrollState()),
                ) {
                    if (dir.isNotEmpty()) {
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clickable { dir = FsPaths.parent(dir) }
                                .padding(vertical = 10.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Text("⬆", fontSize = 16.sp)
                            Spacer(Modifier.width(10.dp))
                            Text("上一级", style = MaterialTheme.typography.bodyMedium)
                        }
                        HorizontalDivider()
                    }
                    dirs.forEach { child ->
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clickable { dir = FsPaths.child(dir, child.name) }
                                .padding(vertical = 10.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Text("📁", fontSize = 16.sp)
                            Spacer(Modifier.width(10.dp))
                            Text(
                                child.name,
                                style = MaterialTheme.typography.bodyMedium,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    }
                    if (!loading && !failed && dirs.isEmpty()) {
                        Text(
                            "（没有子文件夹）",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.outline,
                            modifier = Modifier.padding(vertical = 8.dp),
                        )
                    }
                }
            }
        },
        confirmButton = {
            TextButton(onClick = { onConfirm(dir) }) { Text("移动到此") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("取消") }
        },
    )
}

private fun changeOpLabel(op: String): String = when (op) {
    "create" -> "新建"
    "update" -> "修改"
    "delete" -> "删除"
    "move" -> "移动"
    "restore" -> "还原"
    "trash" -> "移入回收站"
    "purge" -> "彻底删除"
    else -> op
}

/** 目录属性：递归统计 + 最近 30 条变更（服务端 `/api/files/stats` + `/api/files/activity`）。 */
/** 能创建分享链接的位置：网盘/共享看 capabilities，挂载点有 mountId 即可。 */
private fun canShareEntry(root: FileRoot?): Boolean =
    if (root?.isMount == true) root.mountId != null else root?.canShareLink == true

/** 单条目属性：网盘文件显示 owner/版本/哈希/收藏，挂载点条目显示类型/大小/修改时间。 */
@Composable
private fun EntryInfoDialog(
    entry: FileEntry,
    load: suspend () -> FileEntryDetail,
    onDismiss: () -> Unit,
) {
    var loading by remember { mutableStateOf(true) }
    var error by remember { mutableStateOf<String?>(null) }
    var detail by remember { mutableStateOf<FileEntryDetail?>(null) }

    LaunchedEffect(entry.name) {
        loading = true
        error = null
        try {
            detail = load()
        } catch (e: Exception) {
            error = e.message ?: "读取属性失败"
        } finally {
            loading = false
        }
    }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("属性") },
        text = {
            Column(Modifier.fillMaxWidth()) {
                if (loading) {
                    LinearProgressIndicator(Modifier.fillMaxWidth())
                }
                error?.let {
                    Spacer(Modifier.height(6.dp))
                    Text(
                        it,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                }
                detail?.let { value ->
                    val rows = buildList {
                        add("名称" to value.name.ifEmpty { entry.name })
                        add("类型" to if (value.isDir) "文件夹" else "文件")
                        if (!value.isDir) add("大小" to formatSize(value.size))
                        val mtime = formatStamp(value.mtime)
                        if (mtime.isNotEmpty()) add("修改时间" to mtime)
                        if (value.root.isNotBlank()) {
                            add("位置" to (value.share.ifEmpty { value.root }))
                        }
                        if (value.path.isNotBlank()) add("路径" to "/" + value.path)
                        if (value.owner.isNotBlank()) add("所有者" to value.owner)
                        if (!value.isDir) {
                            if (value.version > 0) add("版本" to "v${value.version}")
                            if (value.versionCount > 0) add("历史版本" to "${value.versionCount} 个")
                            if (value.hash.isNotBlank()) add("SHA-1" to value.hash)
                            add("已收藏" to if (value.favorite) "是" else "否")
                        }
                    }
                    rows.forEach { (label, text) ->
                        Spacer(Modifier.height(4.dp))
                        Text(
                            label,
                            style = MaterialTheme.typography.labelMedium,
                            color = MaterialTheme.colorScheme.outline,
                        )
                        Text(
                            text,
                            style = MaterialTheme.typography.bodySmall,
                        )
                    }
                }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("关闭") } },
    )
}

/** 目录属性：递归统计 + 最近 30 条变更（服务端 `/api/files/stats` + `/api/files/activity`）。 */
@Composable
private fun FolderInfoDialog(
    entry: FileEntry,
    loadStats: suspend () -> FsStats,
    loadActivity: suspend () -> List<FsChange>,
    onDismiss: () -> Unit,
) {
    var loading by remember { mutableStateOf(true) }
    var failed by remember { mutableStateOf(false) }
    var stats by remember { mutableStateOf<FsStats?>(null) }
    var changes by remember { mutableStateOf<List<FsChange>>(emptyList()) }

    LaunchedEffect(entry.name) {
        loading = true
        failed = false
        try {
            stats = loadStats()
            changes = runCatching { loadActivity() }.getOrDefault(emptyList())
        } catch (e: Exception) {
            failed = true
        } finally {
            loading = false
        }
    }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("属性与最近活动") },
        text = {
            Column(Modifier.fillMaxWidth().heightIn(max = 400.dp)) {
                Text(
                    entry.name,
                    style = MaterialTheme.typography.bodyMedium,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
                if (loading) {
                    Spacer(Modifier.height(6.dp))
                    LinearProgressIndicator(Modifier.fillMaxWidth())
                }
                if (failed) {
                    Spacer(Modifier.height(6.dp))
                    Text(
                        "读取目录信息失败",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                }
                stats?.let { value ->
                    Spacer(Modifier.height(6.dp))
                    Text(
                        "共 ${value.files} 个文件 · ${value.dirs} 个子文件夹 · ${formatSize(value.bytes)}",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                }
                Spacer(Modifier.height(6.dp))
                HorizontalDivider()
                Spacer(Modifier.height(4.dp))
                Text("最近活动", style = MaterialTheme.typography.bodyMedium)
                Column(Modifier.fillMaxWidth().verticalScroll(rememberScrollState())) {
                    if (!loading && changes.isEmpty()) {
                        Text(
                            "暂无变更记录",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.outline,
                            modifier = Modifier.padding(vertical = 8.dp),
                        )
                    }
                    changes.forEach { change ->
                        Column(Modifier.fillMaxWidth().padding(vertical = 3.dp)) {
                            Text(
                                changeOpLabel(change.op) + " · " +
                                    (change.oldPath?.takeIf { it.isNotBlank() }?.let {
                                        "$it → ${change.path}"
                                    } ?: change.path),
                                style = MaterialTheme.typography.bodySmall,
                                maxLines = 2,
                                overflow = TextOverflow.Ellipsis,
                            )
                            val meta = buildList {
                                val time = formatStamp(change.ts)
                                if (time.isNotEmpty()) add(time)
                                if (change.source.isNotBlank()) add(change.source)
                                if (change.size > 0) add(formatSize(change.size))
                            }.joinToString(" · ")
                            if (meta.isNotEmpty()) {
                                Text(
                                    meta,
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.outline,
                                    maxLines = 1,
                                )
                            }
                        }
                    }
                }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("关闭") } },
    )
}

/** 挂载点状态：排队/下载进度/完成大小/失败原因。 */
private fun mountTaskStatus(task: MountTask): String = when (task.status) {
    "queued" -> "排队中"
    "running" -> if (task.total > 0) {
        val pct = (task.downloaded * 100 / task.total).coerceIn(0, 100)
        "下载中 $pct%"
    } else {
        "下载中 ${formatSize(task.downloaded)}"
    }
    "done" -> "已完成" + if (task.total > 0) " · ${formatSize(task.total)}" else ""
    "failed" -> "失败"
    "cancelled" -> "已取消"
    else -> task.status
}

/** 挂载点离线下载任务列表：刷新、取消排队任务、删除非运行中记录。 */
@Composable
private fun MountTasksDialog(
    load: suspend () -> List<MountTask>,
    cancel: suspend (Long) -> Unit,
    remove: suspend (Long) -> Unit,
    onDismiss: () -> Unit,
) {
    var loading by remember { mutableStateOf(true) }
    var failed by remember { mutableStateOf(false) }
    var tasks by remember { mutableStateOf<List<MountTask>>(emptyList()) }
    var busyId by remember { mutableStateOf<Long?>(null) }
    var reload by remember { mutableIntStateOf(0) }
    val scope = rememberCoroutineScope()

    LaunchedEffect(reload) {
        loading = true
        failed = false
        try {
            tasks = load()
        } catch (e: Exception) {
            failed = true
        } finally {
            loading = false
        }
    }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("挂载点离线下载任务") },
        text = {
            Column(Modifier.fillMaxWidth().heightIn(max = 400.dp)) {
                if (loading) {
                    LinearProgressIndicator(Modifier.fillMaxWidth())
                }
                if (failed) {
                    Text(
                        "读取任务失败",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                }
                if (!loading && !failed && tasks.isEmpty()) {
                    Text(
                        "暂无任务",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                }
                Column(
                    Modifier.fillMaxWidth().verticalScroll(rememberScrollState()),
                ) {
                    tasks.forEach { task ->
                        Column(Modifier.fillMaxWidth().padding(vertical = 4.dp)) {
                            Text(
                                task.url,
                                style = MaterialTheme.typography.bodySmall,
                                maxLines = 2,
                                overflow = TextOverflow.Ellipsis,
                            )
                            Text(
                                mountTaskStatus(task),
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.outline,
                            )
                            if ((task.status == "running" || task.status == "queued") &&
                                task.total > 0
                            ) {
                                LinearProgressIndicator(
                                    progress = {
                                        (task.downloaded.toFloat() / task.total)
                                            .coerceIn(0f, 1f)
                                    },
                                    modifier = Modifier.fillMaxWidth(),
                                )
                            }
                            if (task.error.isNotBlank()) {
                                Text(
                                    task.error,
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.error,
                                    maxLines = 2,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }
                            Row {
                                if (task.status == "queued" || task.status == "running") {
                                    TextButton(
                                        enabled = busyId != task.id,
                                        onClick = {
                                            scope.launch {
                                                busyId = task.id
                                                runCatching { cancel(task.id) }
                                                busyId = null
                                                reload += 1
                                            }
                                        },
                                    ) { Text("取消") }
                                }
                                if (task.status != "running") {
                                    TextButton(
                                        enabled = busyId != task.id,
                                        onClick = {
                                            scope.launch {
                                                busyId = task.id
                                                runCatching { remove(task.id) }
                                                busyId = null
                                                reload += 1
                                            }
                                        },
                                    ) { Text("删除") }
                                }
                            }
                        }
                        HorizontalDivider()
                    }
                }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("关闭") } },
        dismissButton = { TextButton(onClick = { reload += 1 }) { Text("刷新") } },
    )
}

/** 挂载条目转存到我的空间：选目标根 + 可选目标目录。 */
@Composable
private fun SaveToLinasDialog(
    entry: FileEntry,
    roots: List<FileRoot>,
    onDismiss: () -> Unit,
    onConfirm: (rootKey: String, dir: String) -> Unit,
) {
    var rootKey by remember {
        mutableStateOf(
            roots.firstOrNull { it.key == "@private" }?.key ?: roots.firstOrNull()?.key ?: ""
        )
    }
    var dir by remember { mutableStateOf("") }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("转存到我的空间") },
        text = {
            Column(Modifier.fillMaxWidth()) {
                Text(
                    "来源：${entry.name}（复制，不删除原文件）",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
                Spacer(Modifier.height(8.dp))
                Text("目标位置", style = MaterialTheme.typography.bodyMedium)
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                ) {
                    roots.forEach { root ->
                        FilterChip(
                            selected = rootKey == root.key,
                            onClick = { rootKey = root.key },
                            label = { Text(root.label.ifBlank { root.key }) },
                            modifier = Modifier.padding(end = 6.dp),
                        )
                    }
                }
                Spacer(Modifier.height(6.dp))
                OutlinedTextField(
                    value = dir,
                    onValueChange = { dir = it },
                    label = { Text("目标目录（空=根目录）") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
            }
        },
        confirmButton = {
            TextButton(
                onClick = { onConfirm(rootKey, dir) },
                enabled = rootKey.isNotBlank(),
            ) { Text("转存") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("取消") }
        },
    )
}

/** 移动或复制挂载条目到指定挂载目录。 */
@Composable
private fun CopyMountDialog(
    entry: FileEntry,
    fromMount: Long,
    targets: List<FileRoot>,
    onDismiss: () -> Unit,
    onConfirm: (toMount: Long, toPath: String, move: Boolean) -> Unit,
) {
    var toMount by remember {
        mutableStateOf(
            targets.firstOrNull { it.mountId == fromMount }?.mountId
                ?: targets.firstOrNull()?.mountId ?: 0L
        )
    }
    var toPath by remember { mutableStateOf("") }
    var move by remember { mutableStateOf(false) }
    val entryName = entry.name

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("复制/移动到挂载") },
        text = {
            Column(Modifier.fillMaxWidth()) {
                Text(
                    "条目：$entryName",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
                Spacer(Modifier.height(8.dp))
                Text("目标挂载", style = MaterialTheme.typography.bodyMedium)
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                ) {
                    targets.forEach { root ->
                        val mountId = root.mountId ?: return@forEach
                        FilterChip(
                            selected = toMount == mountId,
                            onClick = { toMount = mountId },
                            label = { Text(root.label.ifBlank { "#$mountId" }) },
                            modifier = Modifier.padding(end = 6.dp),
                        )
                    }
                }
                Spacer(Modifier.height(6.dp))
                OutlinedTextField(
                    value = toPath,
                    onValueChange = { toPath = it },
                    label = { Text("目标目录（空=根目录）") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                Spacer(Modifier.height(4.dp))
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Checkbox(checked = move, onCheckedChange = { move = it })
                    Text(if (move) "移动（源文件删除）" else "复制")
                }
            }
        },
        confirmButton = {
            TextButton(
                onClick = { onConfirm(toMount, toPath, move) },
                enabled = toMount > 0,
            ) { Text("确定") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("取消") }
        },
    )
}

/** 从我的网盘/本地文件夹上传条目到当前挂载目录（一行一个相对路径）。 */
@Composable
private fun PushToMountDialog(
    roots: List<FileRoot>,
    targetPath: String,
    onDismiss: () -> Unit,
    onConfirm: (rootKey: String, paths: List<String>) -> Unit,
) {
    var rootKey by remember {
        mutableStateOf(
            roots.firstOrNull { it.key == "@private" }?.key ?: roots.firstOrNull()?.key ?: ""
        )
    }
    var pathsText by remember { mutableStateOf("") }
    val paths = pathsText.lines().map { it.trim() }.filter { it.isNotEmpty() }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("从网盘上传到挂载点") },
        text = {
            Column(Modifier.fillMaxWidth()) {
                Text(
                    "目标目录：${targetPath.ifEmpty { "/" }}",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
                Spacer(Modifier.height(8.dp))
                Text("来源位置", style = MaterialTheme.typography.bodyMedium)
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                ) {
                    roots.forEach { root ->
                        FilterChip(
                            selected = rootKey == root.key,
                            onClick = { rootKey = root.key },
                            label = { Text(root.label.ifBlank { root.key }) },
                            modifier = Modifier.padding(end = 6.dp),
                        )
                    }
                }
                Spacer(Modifier.height(6.dp))
                OutlinedTextField(
                    value = pathsText,
                    onValueChange = { pathsText = it },
                    label = { Text("相对路径（一行一个，最多 64 项）") },
                    modifier = Modifier.fillMaxWidth().heightIn(min = 80.dp, max = 180.dp),
                )
            }
        },
        confirmButton = {
            TextButton(
                onClick = { onConfirm(rootKey, paths) },
                enabled = rootKey.isNotBlank() && paths.isNotEmpty() && paths.size <= 64,
            ) { Text("上传") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("取消") }
        },
    )
}

private fun mountJobKindLabel(kind: String): String = when (kind) {
    "save" -> "转存到空间"
    "push" -> "上传到挂载"
    else -> kind
}

private fun mountJobStateLabel(state: String): String = when (state) {
    "running" -> "进行中"
    "queued" -> "排队中"
    "done" -> "已完成"
    "failed" -> "失败"
    else -> state
}

/** 转存/上传任务列表：进行中每 2 秒自动刷新，失败显示原因。 */
@Composable
private fun MountTransferTasksDialog(
    load: suspend () -> List<MountSaveJob>,
    onDismiss: () -> Unit,
) {
    var loading by remember { mutableStateOf(true) }
    var failed by remember { mutableStateOf(false) }
    var tasks by remember { mutableStateOf<List<MountSaveJob>>(emptyList()) }
    var reload by remember { mutableIntStateOf(0) }

    LaunchedEffect(reload) {
        loading = true
        failed = false
        try {
            var list = load()
            tasks = list
            loading = false
            var rounds = 0
            while (list.any { it.state == "running" || it.state == "queued" } && rounds < 300) {
                delay(2000)
                rounds++
                list = load()
                tasks = list
            }
        } catch (e: Exception) {
            failed = true
            loading = false
        }
    }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("转存/上传任务") },
        text = {
            Column(Modifier.fillMaxWidth().heightIn(max = 420.dp)) {
                if (loading) {
                    LinearProgressIndicator(Modifier.fillMaxWidth())
                }
                if (failed) {
                    Text(
                        "读取任务失败",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                }
                if (!loading && !failed && tasks.isEmpty()) {
                    Text(
                        "暂无任务",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                }
                Column(Modifier.fillMaxWidth().verticalScroll(rememberScrollState())) {
                    tasks.forEach { job ->
                        Column(Modifier.fillMaxWidth().padding(vertical = 4.dp)) {
                            Text(
                                "${mountJobKindLabel(job.kind)} · ${job.name}",
                                style = MaterialTheme.typography.bodyMedium,
                                maxLines = 2,
                                overflow = TextOverflow.Ellipsis,
                            )
                            if (job.source.isNotBlank() || job.target.isNotBlank()) {
                                Text(
                                    "${job.source} → ${job.target}",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.outline,
                                    maxLines = 2,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }
                            val meta = buildList {
                                add(mountJobStateLabel(job.state))
                                if (job.totalBytes > 0) {
                                    add("${formatSize(job.doneBytes)} / ${formatSize(job.totalBytes)}")
                                } else if (job.doneBytes > 0) {
                                    add(formatSize(job.doneBytes))
                                }
                                if (job.createdAt > 0) add(formatStamp(job.createdAt))
                            }.joinToString(" · ")
                            Text(
                                meta,
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.outline,
                                maxLines = 2,
                                overflow = TextOverflow.Ellipsis,
                            )
                            if (job.state == "running" && job.totalBytes > 0) {
                                LinearProgressIndicator(
                                    progress = {
                                        (job.doneBytes.toFloat() / job.totalBytes)
                                            .coerceIn(0f, 1f)
                                    },
                                    modifier = Modifier.fillMaxWidth(),
                                )
                            }
                            if (job.error.isNotBlank()) {
                                Text(
                                    job.error,
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.error,
                                    maxLines = 2,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }
                        }
                        HorizontalDivider()
                    }
                }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("关闭") } },
        dismissButton = { TextButton(onClick = { reload += 1 }) { Text("刷新") } },
    )
}
