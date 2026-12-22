package com.linas.client.ui.downloads

import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.text.KeyboardOptions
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
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Add
import androidx.compose.material.icons.filled.MoreVert
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Checkbox
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.FilterChip
import androidx.compose.material3.FloatingActionButton
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Switch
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
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.linas.api.DownloadDetail
import com.linas.api.DownloadFileEntry
import com.linas.api.DownloadPeer
import com.linas.api.DownloadRootInfo
import com.linas.api.DownloadTask
import com.linas.client.ui.common.formatEta
import com.linas.client.ui.common.formatSize
import com.linas.client.ui.common.formatStamp
import java.util.Locale

@Composable
fun DownloadsScreen(viewModel: DownloadsViewModel = viewModel(factory = DownloadsViewModel.Factory)) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }
    var creating by remember { mutableStateOf(false) }
    var deleteTarget by remember { mutableStateOf<DownloadTask?>(null) }
    var menuOpen by remember { mutableStateOf(false) }
    var sortMenuOpen by remember { mutableStateOf(false) }
    var clearWithData by remember { mutableStateOf(false) }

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

    Box(Modifier.fillMaxSize()) {
        when {
            !state.enabled -> Hint(
                title = "离线下载未启用",
                detail = "管理员可在服务端开启 [Download] enabled 后使用",
            )
            else -> Column(Modifier.fillMaxSize()) {
                Row(
                    modifier = Modifier.fillMaxWidth().padding(horizontal = 4.dp, vertical = 4.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        if (state.total == 0) "任务" else "任务（${state.total}）",
                        style = MaterialTheme.typography.titleMedium,
                        modifier = Modifier.padding(start = 12.dp).weight(1f),
                    )
                    if (!state.engineReady) {
                        Text(
                            "引擎未就绪",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.error,
                        )
                    }
                    Box {
                        TextButton(onClick = { sortMenuOpen = true }) {
                            Text("排序：${downloadSortLabel(state.sort)}")
                        }
                        DropdownMenu(
                            expanded = sortMenuOpen,
                            onDismissRequest = { sortMenuOpen = false },
                        ) {
                            DOWNLOAD_SORT_KEYS.forEach { key ->
                                DropdownMenuItem(
                                    text = {
                                        Text(
                                            if (key == state.sort) {
                                                "${downloadSortLabel(key)}（当前）"
                                            } else {
                                                downloadSortLabel(key)
                                            }
                                        )
                                    },
                                    onClick = {
                                        sortMenuOpen = false
                                        viewModel.setSort(key)
                                    },
                                )
                            }
                        }
                    }
                    Box {
                        IconButton(onClick = { menuOpen = true }) {
                            Icon(Icons.Filled.MoreVert, contentDescription = "更多操作")
                        }
                        DropdownMenu(
                            expanded = menuOpen,
                            onDismissRequest = { menuOpen = false },
                        ) {
                            DropdownMenuItem(
                                text = { Text("全部暂停") },
                                onClick = {
                                    menuOpen = false
                                    viewModel.pauseAll()
                                },
                            )
                            DropdownMenuItem(
                                text = { Text("全部继续") },
                                onClick = {
                                    menuOpen = false
                                    viewModel.resumeAll()
                                },
                            )
                            DropdownMenuItem(
                                text = { Text("清理已完成/已取消/失败的任务") },
                                onClick = {
                                    menuOpen = false
                                    viewModel.clearFinished(false)
                                },
                            )
                            DropdownMenuItem(
                                text = { Text("清理并删除对应文件") },
                                onClick = {
                                    menuOpen = false
                                    clearWithData = true
                                },
                            )
                        }
                    }
                    IconButton(onClick = viewModel::reload) {
                        Icon(Icons.Filled.Refresh, contentDescription = "刷新")
                    }
                }

                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState())
                        .padding(horizontal = 8.dp),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    DOWNLOAD_STATUS_OPTIONS.forEach { (value, label) ->
                        FilterChip(
                            selected = state.status == value,
                            onClick = { viewModel.setStatus(value) },
                            label = { Text(label) },
                        )
                    }
                }

                if (state.loading) {
                    LinearProgressIndicator(Modifier.fillMaxWidth())
                }

                if (state.tasks.isEmpty() && !state.loading) {
                    Box(Modifier.weight(1f).fillMaxWidth(), contentAlignment = Alignment.Center) {
                        Text(
                            if (state.status.isEmpty()) {
                                "暂无下载任务，点右下角添加直链或磁力链接"
                            } else {
                                "当前筛选条件下没有任务"
                            },
                            color = MaterialTheme.colorScheme.outline,
                        )
                    }
                } else {
                    LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                        items(state.tasks, key = { it.id }) { task ->
                            TaskRow(
                                task = task,
                                onDetail = { viewModel.openDetail(task) },
                                onPause = { viewModel.pause(task) },
                                onResume = { viewModel.resume(task) },
                                onRetry = { viewModel.retry(task) },
                                onCancel = { viewModel.cancel(task) },
                                onDelete = { deleteTarget = task },
                            )
                            HorizontalDivider()
                        }
                        if (state.tasks.size < state.total) {
                            item(key = "load-more") {
                                Box(
                                    modifier = Modifier.fillMaxWidth().padding(16.dp),
                                    contentAlignment = Alignment.Center,
                                ) {
                                    OutlinedButton(
                                        onClick = viewModel::loadMore,
                                        enabled = !state.loadingMore,
                                    ) {
                                        Text(
                                            if (state.loadingMore) {
                                                "加载中…"
                                            } else {
                                                "加载更多（已显示 ${state.tasks.size} / ${state.total}）"
                                            }
                                        )
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        if (state.enabled) {
            FloatingActionButton(
                onClick = { creating = true },
                modifier = Modifier.align(Alignment.BottomEnd).padding(20.dp),
            ) {
                Icon(Icons.Filled.Add, contentDescription = "新建下载")
            }
        }

        SnackbarHost(
            hostState = snackbar,
            modifier = Modifier.align(Alignment.BottomCenter).padding(start = 16.dp, end = 16.dp, bottom = 88.dp),
        )
    }

    if (state.detailId != null) {
        DownloadDetailDialog(
            state = state,
            onDismiss = viewModel::closeDetail,
            onRefresh = viewModel::refreshDetail,
            onToggleFile = viewModel::toggleFile,
            onLimits = viewModel::setLimits,
        )
    }

    if (creating) {
        CreateDialog(
            roots = state.roots,
            btAvailable = state.bt,
            onDismiss = { creating = false },
            onConfirm = { kind, source, root, path, paused, extra ->
                creating = false
                viewModel.create(kind, source, root, path, paused, extra)
            },
        )
    }

    if (clearWithData) {
        AlertDialog(
            onDismissRequest = { clearWithData = false },
            title = { Text("清理并删除文件") },
            text = {
                Text(
                    "会删除所有已完成/已取消/失败任务及其已下载的文件，" +
                        "网盘或磁盘上的其它文件不受影响。此操作不可撤销。"
                )
            },
            confirmButton = {
                TextButton(onClick = {
                    clearWithData = false
                    viewModel.clearFinished(true)
                }) { Text("删除") }
            },
            dismissButton = {
                TextButton(onClick = { clearWithData = false }) { Text("取消") }
            },
        )
    }

    deleteTarget?.let { task ->
        DeleteDialog(
            task = task,
            onDismiss = { deleteTarget = null },
            onConfirm = { deleteData ->
                deleteTarget = null
                viewModel.remove(task, deleteData)
            },
        )
    }
}

@Composable
private fun Hint(title: String, detail: String) {
    Box(Modifier.fillMaxSize().padding(32.dp), contentAlignment = Alignment.Center) {
        Column(horizontalAlignment = Alignment.CenterHorizontally) {
            Text(title, style = MaterialTheme.typography.titleMedium)
            Spacer(Modifier.height(8.dp))
            Text(
                detail,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
            )
        }
    }
}

@Composable
private fun TaskRow(
    task: DownloadTask,
    onDetail: () -> Unit,
    onPause: () -> Unit,
    onResume: () -> Unit,
    onRetry: () -> Unit,
    onCancel: () -> Unit,
    onDelete: () -> Unit,
) {
    var menuOpen by remember { mutableStateOf(false) }

    Column(Modifier.fillMaxWidth().padding(start = 16.dp, end = 4.dp, top = 10.dp, bottom = 10.dp)) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Column(Modifier.weight(1f)) {
                Text(
                    task.name.ifEmpty { task.source },
                    style = MaterialTheme.typography.bodyLarge,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    statusText(task),
                    style = MaterialTheme.typography.bodySmall,
                    color = if (task.status == "failed") {
                        MaterialTheme.colorScheme.error
                    } else {
                        MaterialTheme.colorScheme.outline
                    },
                )
            }
            Box {
                IconButton(onClick = { menuOpen = true }) {
                    Icon(Icons.Filled.MoreVert, contentDescription = "更多")
                }
                DropdownMenu(expanded = menuOpen, onDismissRequest = { menuOpen = false }) {
                    DropdownMenuItem(
                        text = { Text("详情") },
                        onClick = {
                            menuOpen = false
                            onDetail()
                        },
                    )
                    if (task.active && task.status != "moving") {
                        DropdownMenuItem(
                            text = { Text("暂停") },
                            onClick = {
                                menuOpen = false
                                onPause()
                            },
                        )
                    }
                    if (task.status == "paused") {
                        DropdownMenuItem(
                            text = { Text("继续") },
                            onClick = {
                                menuOpen = false
                                onResume()
                            },
                        )
                    }
                    if (task.status == "failed") {
                        DropdownMenuItem(
                            text = { Text("重试") },
                            onClick = {
                                menuOpen = false
                                onRetry()
                            },
                        )
                    }
                    if (task.status != "done" && task.status != "cancelled") {
                        DropdownMenuItem(
                            text = { Text("取消") },
                            onClick = {
                                menuOpen = false
                                onCancel()
                            },
                        )
                    }
                    DropdownMenuItem(
                        text = { Text("删除任务") },
                        onClick = {
                            menuOpen = false
                            onDelete()
                        },
                    )
                }
            }
        }

        if (task.active || task.status == "paused") {
            Spacer(Modifier.height(6.dp))
            LinearProgressIndicator(
                progress = { task.percent / 100f },
                modifier = Modifier.fillMaxWidth().padding(end = 12.dp),
            )
        }

        val info = infoText(task)
        if (info.isNotEmpty()) {
            Spacer(Modifier.height(4.dp))
            Text(
                info,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.padding(end = 12.dp),
            )
        }
    }
}

@Composable
private fun DeleteDialog(
    task: DownloadTask,
    onDismiss: () -> Unit,
    onConfirm: (Boolean) -> Unit,
) {
    var deleteData by remember { mutableStateOf(false) }
    val hasFile = task.status == "done" || task.status == "failed"
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("删除任务") },
        text = {
            Column {
                Text("确认删除「${task.name.ifEmpty { task.source }}」？")
                if (hasFile) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .clickable { deleteData = !deleteData }
                            .padding(top = 8.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Checkbox(checked = deleteData, onCheckedChange = { deleteData = it })
                        Text("同时删除已下载的文件", style = MaterialTheme.typography.bodyMedium)
                    }
                }
            }
        },
        confirmButton = {
            TextButton(onClick = { onConfirm(deleteData) }) { Text("删除") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("取消") }
        },
    )
}

@Composable
private fun CreateDialog(
    roots: List<DownloadRootInfo>,
    btAvailable: Boolean,
    onDismiss: () -> Unit,
    onConfirm: (
        kind: String,
        source: String,
        root: String,
        path: String,
        paused: Boolean,
        extra: DownloadExtraOptions,
    ) -> Unit,
) {
    var kind by remember { mutableStateOf("http") }
    var source by remember { mutableStateOf("") }
    var rootKey by remember { mutableStateOf(roots.firstOrNull { it.writable }?.key.orEmpty()) }
    var path by remember { mutableStateOf("") }
    var paused by remember { mutableStateOf(false) }
    var rootMenu by remember { mutableStateOf(false) }
    var advanced by remember { mutableStateOf(false) }
    var dlText by remember { mutableStateOf("") }
    var ulText by remember { mutableStateOf("") }
    var userAgent by remember { mutableStateOf("") }
    var referer by remember { mutableStateOf("") }
    var sha256 by remember { mutableStateOf("") }
    var sequential by remember { mutableStateOf(false) }
    var seedAfterComplete by remember { mutableStateOf(false) }
    var seedRatioText by remember { mutableStateOf("") }
    var seedHoursText by remember { mutableStateOf("") }
    var seedMinutesText by remember { mutableStateOf("") }

    val writable = roots.filter { it.writable }
    val rootLabel = writable.firstOrNull { it.key == rootKey }?.let { root ->
        if (root.freeBytes > 0) "${root.label}（剩余 ${formatSize(root.freeBytes)}）" else root.label
    } ?: "选择保存位置"
    val downloadLimit = kbpsToBytes(dlText)
    val uploadLimit = kbpsToBytes(ulText)
    val normalizedSha = normalizeSha256(sha256)
    val shaOk = normalizedSha != null
    val ratioTrim = seedRatioText.trim()
    val parsedRatio = if (ratioTrim.isEmpty()) null else parseSeedRatio(ratioTrim)
    val ratioOk = ratioTrim.isEmpty() || parsedRatio != null
    val hoursTrim = seedHoursText.trim()
    val minutesTrim = seedMinutesText.trim()
    val seedTimeBlank = hoursTrim.isEmpty() && minutesTrim.isEmpty()
    val parsedTime = if (seedTimeBlank) null else parseSeedTimeLimit(hoursTrim, minutesTrim)
    val timeOk = seedTimeBlank || parsedTime != null
    val canSubmit = source.isNotBlank() && rootKey.isNotEmpty() &&
        downloadLimit != null && uploadLimit != null &&
        ratioOk && timeOk && (kind != "http" || shaOk)

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("新建下载") },
        text = {
            Column(Modifier.verticalScroll(rememberScrollState())) {
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    FilterChip(
                        selected = kind == "http",
                        onClick = { kind = "http" },
                        label = { Text("HTTP 直链") },
                    )
                    FilterChip(
                        selected = kind == "bt",
                        onClick = { kind = "bt" },
                        label = { Text("磁力链接") },
                        enabled = btAvailable,
                    )
                }
                Spacer(Modifier.height(8.dp))
                OutlinedTextField(
                    value = source,
                    onValueChange = { source = it },
                    label = { Text(if (kind == "http") "下载地址" else "磁力链接") },
                    placeholder = {
                        Text(if (kind == "http") "https://example.com/file.iso" else "magnet:?xt=urn:btih:...")
                    },
                    singleLine = false,
                    maxLines = 3,
                    modifier = Modifier.fillMaxWidth(),
                )
                Spacer(Modifier.height(8.dp))
                Box {
                    OutlinedButton(
                        onClick = { rootMenu = true },
                        enabled = writable.isNotEmpty(),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Text(rootLabel, maxLines = 1, overflow = TextOverflow.Ellipsis)
                    }
                    DropdownMenu(expanded = rootMenu, onDismissRequest = { rootMenu = false }) {
                        writable.forEach { root ->
                            DropdownMenuItem(
                                text = {
                                    Text(
                                        if (root.freeBytes > 0) {
                                            "${root.label}（剩余 ${formatSize(root.freeBytes)}）"
                                        } else {
                                            root.label
                                        },
                                    )
                                },
                                onClick = {
                                    rootKey = root.key
                                    rootMenu = false
                                },
                            )
                        }
                    }
                }
                Spacer(Modifier.height(8.dp))
                OutlinedTextField(
                    value = path,
                    onValueChange = { path = it },
                    label = { Text("子目录（可空）") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                Row(
                    modifier = Modifier.fillMaxWidth().padding(top = 8.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text("添加后暂停", style = MaterialTheme.typography.bodyMedium, modifier = Modifier.weight(1f))
                    Switch(checked = paused, onCheckedChange = { paused = it })
                }
                TextButton(onClick = { advanced = !advanced }) {
                    Text(if (advanced) "收起高级选项" else "高级选项（限速 / 请求头 / 做种）")
                }
                if (advanced) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        OutlinedTextField(
                            value = dlText,
                            onValueChange = { dlText = it.filter(Char::isDigit).take(9) },
                            label = { Text("下载限速 KB/s") },
                            placeholder = { Text("0=默认") },
                            singleLine = true,
                            keyboardOptions = KeyboardOptions(
                                keyboardType = KeyboardType.Number,
                            ),
                            modifier = Modifier.weight(1f),
                        )
                        if (kind == "bt") {
                            OutlinedTextField(
                                value = ulText,
                                onValueChange = { ulText = it.filter(Char::isDigit).take(9) },
                                label = { Text("上传限速 KB/s") },
                                placeholder = { Text("0=默认") },
                                singleLine = true,
                                keyboardOptions = KeyboardOptions(
                                    keyboardType = KeyboardType.Number,
                                ),
                                modifier = Modifier.weight(1f),
                            )
                        }
                    }
                    if (kind == "http") {
                        Spacer(Modifier.height(8.dp))
                        OutlinedTextField(
                            value = userAgent,
                            onValueChange = {
                                userAgent = it.replace('\n', ' ').replace('\r', ' ').take(256)
                            },
                            label = { Text("User-Agent（可空）") },
                            singleLine = true,
                            modifier = Modifier.fillMaxWidth(),
                        )
                        Spacer(Modifier.height(8.dp))
                        OutlinedTextField(
                            value = referer,
                            onValueChange = {
                                referer = it.replace('\n', ' ').replace('\r', ' ').take(1024)
                            },
                            label = { Text("Referer（可空）") },
                            singleLine = true,
                            modifier = Modifier.fillMaxWidth(),
                        )
                        Spacer(Modifier.height(8.dp))
                        OutlinedTextField(
                            value = sha256,
                            onValueChange = { sha256 = it.trim() },
                            label = { Text("SHA-256 校验（可空）") },
                            singleLine = true,
                            isError = !shaOk,
                            modifier = Modifier.fillMaxWidth(),
                        )
                        if (!shaOk) {
                            Text(
                                "SHA-256 需为 64 位十六进制",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.error,
                            )
                        }
                    } else {
                        Row(
                            modifier = Modifier.fillMaxWidth().padding(top = 8.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Text(
                                "顺序下载",
                                style = MaterialTheme.typography.bodyMedium,
                                modifier = Modifier.weight(1f),
                            )
                            Switch(checked = sequential, onCheckedChange = { sequential = it })
                        }
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Text(
                                "完成后继续做种",
                                style = MaterialTheme.typography.bodyMedium,
                                modifier = Modifier.weight(1f),
                            )
                            Switch(
                                checked = seedAfterComplete,
                                onCheckedChange = { seedAfterComplete = it },
                            )
                        }
                        Spacer(Modifier.height(8.dp))
                        OutlinedTextField(
                            value = seedRatioText,
                            onValueChange = {
                                seedRatioText = it.filter { ch -> ch in '0'..'9' || ch == '.' }.take(10)
                            },
                            label = { Text("做种分享率上限（可空）") },
                            placeholder = { Text("留空=全局，0=不限") },
                            singleLine = true,
                            isError = !ratioOk,
                            keyboardOptions = KeyboardOptions(
                                keyboardType = KeyboardType.Decimal,
                            ),
                            modifier = Modifier.fillMaxWidth(),
                        )
                        if (!ratioOk) {
                            Text(
                                "分享率需为非负数",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.error,
                            )
                        }
                        Spacer(Modifier.height(8.dp))
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            OutlinedTextField(
                                value = seedHoursText,
                                onValueChange = { seedHoursText = it.filter { ch -> ch in '0'..'9' }.take(6) },
                                label = { Text("做种时长 小时") },
                                placeholder = { Text("留空=全局") },
                                singleLine = true,
                                isError = !timeOk,
                                keyboardOptions = KeyboardOptions(
                                    keyboardType = KeyboardType.Number,
                                ),
                                modifier = Modifier.weight(1f),
                            )
                            OutlinedTextField(
                                value = seedMinutesText,
                                onValueChange = { seedMinutesText = it.filter { ch -> ch in '0'..'9' }.take(6) },
                                label = { Text("分钟") },
                                placeholder = { Text("0") },
                                singleLine = true,
                                isError = !timeOk,
                                keyboardOptions = KeyboardOptions(
                                    keyboardType = KeyboardType.Number,
                                ),
                                modifier = Modifier.weight(1f),
                            )
                        }
                        Text(
                            if (timeOk) {
                                "做种上限留空沿用全局；分享率或时长为 0 表示不按该维度限制。"
                            } else {
                                "做种时长过大，请填写更小的值"
                            },
                            style = MaterialTheme.typography.bodySmall,
                            color = if (timeOk) {
                                MaterialTheme.colorScheme.outline
                            } else {
                                MaterialTheme.colorScheme.error
                            },
                        )
                    }
                }
            }
        },
        confirmButton = {
            TextButton(
                onClick = {
                    onConfirm(
                        kind,
                        source,
                        rootKey,
                        path,
                        paused,
                        DownloadExtraOptions(
                            sequential = kind == "bt" && sequential,
                            downloadLimit = downloadLimit ?: 0,
                            uploadLimit = if (kind == "bt") uploadLimit ?: 0 else 0,
                            seedAfterComplete = kind == "bt" && seedAfterComplete,
                            seedRatioLimit = if (kind == "bt") parsedRatio else null,
                            seedTimeLimit = if (kind == "bt") parsedTime else null,
                            userAgent = if (kind == "http") userAgent.trim() else "",
                            referer = if (kind == "http") referer.trim() else "",
                            sha256 = if (kind == "http") normalizedSha.orEmpty() else "",
                        ),
                    )
                },
                enabled = canSubmit,
            ) { Text("添加") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("取消") }
        },
    )
}

private val DOWNLOAD_STATUS_OPTIONS = listOf(
    "" to "全部",
    "downloading" to "下载中",
    "paused" to "已暂停",
    "done" to "已完成",
    "failed" to "失败",
    "cancelled" to "已取消",
    "queued" to "排队中",
    "fetching_metadata" to "获取元数据",
    "moving" to "整理文件",
)

private val DOWNLOAD_SORT_KEYS = listOf("latest", "oldest", "name", "size", "progress", "rate")

private fun statusText(task: DownloadTask): String = statusLabel(task.status, task.error)

private fun statusLabel(status: String, error: String?): String {
    val label = when (status) {
        "queued" -> "排队中"
        "fetching_metadata" -> "获取元数据"
        "downloading" -> "下载中"
        "paused" -> "已暂停"
        "moving" -> "整理文件"
        "done" -> "已完成"
        "failed" -> "失败"
        "cancelled" -> "已取消"
        else -> status
    }
    if (status == "failed") {
        val reason = error.orEmpty()
        return if (reason.isEmpty()) label else "$label：$reason"
    }
    return label
}

private fun infoText(task: DownloadTask): String {
    val percent = String.format(Locale.getDefault(), "%.1f%%", task.percent)
    return when (task.status) {
        "downloading", "queued", "fetching_metadata", "moving", "paused" -> {
            val parts = buildList {
                add("$percent · ${formatSize(task.downloadedBytes)} / ${formatSize(task.totalBytes)}")
                if (task.downloadRate > 0) add("${formatSize(task.downloadRate)}/s")
                if (task.etaSeconds > 0) add("剩余 ${formatEta(task.etaSeconds)}")
            }
            parts.joinToString(" · ")
        }
        "done" -> {
            val parts = buildList {
                add(formatSize(task.totalBytes))
                val time = formatStamp(task.finishedAt)
                if (time.isNotEmpty()) add(time)
                task.finalPath?.takeIf { it.isNotBlank() }?.let { add(it) }
            }
            parts.joinToString(" · ")
        }
        else -> formatSize(task.downloadedBytes)
    }
}

/** 详情里的 peer 一行：地址 · 客户端 · 进度 · 上下行。 */
private fun peerText(peer: DownloadPeer): String {
    val parts = buildList {
        add(peer.address.ifEmpty { "未知地址" })
        if (peer.client.isNotBlank()) add(peer.client)
        add(String.format(Locale.getDefault(), "%.0f%%", (peer.progress * 100).coerceIn(0.0, 100.0)))
        if (peer.downloadRate > 0) add("↓ ${formatSize(peer.downloadRate)}/s")
        if (peer.uploadRate > 0) add("↑ ${formatSize(peer.uploadRate)}/s")
        if (peer.seed) add("做种")
    }
    return parts.joinToString(" · ")
}

/** 详情里的文件一行：已下载 / 总大小（百分比）。 */
private fun fileText(file: DownloadFileEntry): String {
    if (file.size <= 0) return formatSize(file.downloaded)
    val percent = (file.downloaded.toDouble() / file.size * 100).coerceIn(0.0, 100.0)
    return String.format(
        Locale.getDefault(),
        "%s / %s（%.0f%%）",
        formatSize(file.downloaded),
        formatSize(file.size),
        percent,
    )
}

private fun limitsText(detail: DownloadDetail): String {
    val down = if (detail.downloadLimit > 0) "${formatSize(detail.downloadLimit)}/s" else "全局"
    val up = if (detail.uploadLimit > 0) "${formatSize(detail.uploadLimit)}/s" else "全局"
    return "下载 $down · 上传 $up"
}

/** 做种时长上限展示：负=全局，0=不限，否则按小时/分钟/秒。 */
internal fun seedDurationText(seconds: Double): String {
    if (seconds < 0) return "全局"
    val total = seconds.toLong()
    if (total <= 0) return "不限"
    val hours = total / 3600
    val minutes = (total % 3600) / 60
    val secs = total % 60
    return when {
        hours > 0 && minutes > 0 -> "${hours}小时${minutes}分钟"
        hours > 0 && secs > 0 -> "${hours}小时${secs}秒"
        hours > 0 -> "${hours}小时"
        minutes > 0 && secs > 0 -> "${minutes}分钟${secs}秒"
        minutes > 0 -> "${minutes}分钟"
        else -> "${secs}秒"
    }
}

/** 做种上限一行：负值沿用全局，0 表示该维度不限。 */
internal fun seedLimitText(ratio: Double, timeSeconds: Double): String {
    val ratioLabel = when {
        ratio < 0 -> "全局"
        ratio == 0.0 -> "不限"
        else -> String.format(Locale.US, "%.2f", ratio)
    }
    return "分享率 $ratioLabel · 时长 ${seedDurationText(timeSeconds)}"
}

@Composable
private fun DetailRow(label: String, value: String) {
    if (value.isBlank()) return
    Row(Modifier.fillMaxWidth().padding(vertical = 2.dp)) {
        Text(
            label,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.outline,
            modifier = Modifier.width(64.dp),
        )
        Text(value, style = MaterialTheme.typography.bodySmall)
    }
}

/** 任务详情：基本信息、限速、BT 文件勾选、peer 与 tracker。 */
@Composable
private fun DownloadDetailDialog(
    state: DownloadsUiState,
    onDismiss: () -> Unit,
    onRefresh: () -> Unit,
    onToggleFile: (Int) -> Unit,
    onLimits: (Long, Long) -> Unit,
) {
    val detail = state.detail
    var editingLimits by remember(detail?.id) { mutableStateOf(false) }
    var dlText by remember(detail?.id) { mutableStateOf("") }
    var ulText by remember(detail?.id) { mutableStateOf("") }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("任务详情") },
        text = {
            if (detail == null) {
                Column(Modifier.fillMaxWidth()) {
                    if (state.detailLoading) {
                        LinearProgressIndicator(Modifier.fillMaxWidth())
                        Spacer(Modifier.height(8.dp))
                        Text("正在读取任务详情…", style = MaterialTheme.typography.bodySmall)
                    } else {
                        Text("读取失败，请关闭后重试", style = MaterialTheme.typography.bodySmall)
                    }
                }
            } else {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .heightIn(max = 420.dp)
                        .verticalScroll(rememberScrollState()),
                ) {
                    Text(
                        detail.name.ifEmpty { detail.source },
                        style = MaterialTheme.typography.titleSmall,
                    )
                    Text(
                        statusLabel(detail.status, detail.error),
                        style = MaterialTheme.typography.bodySmall,
                        color = if (detail.status == "failed") {
                            MaterialTheme.colorScheme.error
                        } else {
                            MaterialTheme.colorScheme.outline
                        },
                    )
                    if (detail.active || detail.status == "paused") {
                        Spacer(Modifier.height(6.dp))
                        LinearProgressIndicator(
                            progress = { detail.percent / 100f },
                            modifier = Modifier.fillMaxWidth(),
                        )
                    }
                    Spacer(Modifier.height(8.dp))
                    DetailRow("类型", if (detail.kind == "bt") "磁力 / BT" else "HTTP 直链")
                    DetailRow(
                        "保存到",
                        detail.destRoot + (if (detail.destPath.isBlank()) ":/" else ":/${detail.destPath}"),
                    )
                    detail.finalPath?.takeIf { it.isNotBlank() }?.let { DetailRow("最终路径", it) }
                    DetailRow("暂存", detail.stagingPath)
                    DetailRow("来源", detail.source)
                    DetailRow(
                        "大小",
                        "${formatSize(detail.downloadedBytes)} / ${formatSize(detail.totalBytes)}",
                    )
                    if (detail.uploadedBytes > 0) {
                        DetailRow("已上传", formatSize(detail.uploadedBytes))
                    }
                    if (detail.downloadRate > 0 || detail.uploadRate > 0) {
                        DetailRow(
                            "速度",
                            "↓ ${formatSize(detail.downloadRate)}/s · ↑ ${formatSize(detail.uploadRate)}/s",
                        )
                    }
                    if (detail.ratio > 0) {
                        DetailRow(
                            "分享率",
                            String.format(Locale.getDefault(), "%.2f", detail.ratio),
                        )
                    }
                    if (detail.etaSeconds > 0) {
                        DetailRow("剩余", formatEta(detail.etaSeconds))
                    }
                    DetailRow("限速", limitsText(detail))
                    if (detail.kind == "bt") {
                        DetailRow(
                            "做种上限",
                            seedLimitText(detail.seedRatioLimit, detail.seedTimeLimit),
                        )
                    }
                    detail.userAgent?.takeIf { it.isNotBlank() }?.let { DetailRow("UA", it) }
                    detail.referer?.takeIf { it.isNotBlank() }?.let { DetailRow("Referer", it) }
                    detail.sha256?.takeIf { it.isNotBlank() }?.let { DetailRow("SHA-256", it) }
                    if (detail.btState.isNotBlank()) {
                        DetailRow(
                            "BT 状态",
                            detail.btState + if (detail.seeding) "（做种中）" else "",
                        )
                    }
                    DetailRow("创建", formatStamp(detail.createdAt))
                    DetailRow("开始", formatStamp(detail.startedAt))
                    DetailRow("完成", formatStamp(detail.finishedAt))
                    DetailRow("更新", formatStamp(detail.updatedAt))

                    Row(
                        modifier = Modifier.fillMaxWidth().padding(top = 4.dp),
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        TextButton(onClick = onRefresh) { Text("刷新") }
                        TextButton(onClick = {
                            if (!editingLimits) {
                                dlText = (detail.downloadLimit / 1024).toString()
                                ulText = (detail.uploadLimit / 1024).toString()
                            }
                            editingLimits = !editingLimits
                        }) { Text(if (editingLimits) "收起限速" else "调整限速") }
                    }

                    if (editingLimits) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            OutlinedTextField(
                                value = dlText,
                                onValueChange = { dlText = it.filter(Char::isDigit) },
                                label = { Text("下载 KB/s") },
                                singleLine = true,
                                keyboardOptions = KeyboardOptions(
                                    keyboardType = KeyboardType.Number,
                                ),
                                modifier = Modifier.weight(1f),
                            )
                            OutlinedTextField(
                                value = ulText,
                                onValueChange = { ulText = it.filter(Char::isDigit) },
                                label = { Text("上传 KB/s") },
                                singleLine = true,
                                keyboardOptions = KeyboardOptions(
                                    keyboardType = KeyboardType.Number,
                                ),
                                modifier = Modifier.weight(1f),
                            )
                        }
                        Text(
                            "填 0 表示跟随全局限速；对进行中的任务立即生效。",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.outline,
                        )
                        TextButton(onClick = {
                            val down = (dlText.toLongOrNull() ?: 0L).coerceAtLeast(0L) * 1024
                            val up = (ulText.toLongOrNull() ?: 0L).coerceAtLeast(0L) * 1024
                            editingLimits = false
                            onLimits(down, up)
                        }) { Text("保存限速") }
                    }

                    if (detail.files.isNotEmpty()) {
                        Spacer(Modifier.height(8.dp))
                        HorizontalDivider()
                        Spacer(Modifier.height(4.dp))
                        Text(
                            "文件（${detail.files.count { it.selected }}/${detail.files.size}）",
                            style = MaterialTheme.typography.bodyMedium,
                        )
                        detail.files.forEach { file ->
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                verticalAlignment = Alignment.CenterVertically,
                            ) {
                                Checkbox(
                                    checked = file.selected,
                                    onCheckedChange = { onToggleFile(file.index) },
                                )
                                Column(Modifier.weight(1f)) {
                                    Text(
                                        file.path,
                                        style = MaterialTheme.typography.bodySmall,
                                        maxLines = 2,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                    Text(
                                        fileText(file),
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.outline,
                                        maxLines = 1,
                                    )
                                }
                            }
                        }
                        Text(
                            "取消勾选会跳过对应文件；已下载的任务重新勾选会补齐缺失部分。",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.outline,
                        )
                    }

                    if (detail.peers.isNotEmpty()) {
                        Spacer(Modifier.height(8.dp))
                        HorizontalDivider()
                        Spacer(Modifier.height(4.dp))
                        Text(
                            "连接（${detail.peers.size}）",
                            style = MaterialTheme.typography.bodyMedium,
                        )
                        val shown = detail.peers.take(20)
                        shown.forEach { peer ->
                            Text(
                                peerText(peer),
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.outline,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                        if (detail.peers.size > shown.size) {
                            Text(
                                "还有 ${detail.peers.size - shown.size} 个连接",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.outline,
                            )
                        }
                    }

                    if (detail.trackers.isNotEmpty()) {
                        Spacer(Modifier.height(8.dp))
                        HorizontalDivider()
                        Spacer(Modifier.height(4.dp))
                        Text(
                            "Tracker（${detail.trackers.size}）",
                            style = MaterialTheme.typography.bodyMedium,
                        )
                        val shown = detail.trackers.take(10)
                        shown.forEach { tracker ->
                            Text(
                                tracker,
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.outline,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                        if (detail.trackers.size > shown.size) {
                            Text(
                                "还有 ${detail.trackers.size - shown.size} 个 tracker",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.outline,
                            )
                        }
                    }
                }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("关闭") } },
    )
}
