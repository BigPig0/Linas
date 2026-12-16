package com.linas.client.ui.downloads

import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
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
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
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
                        if (state.tasks.isEmpty()) "任务" else "任务（${state.tasks.size}）",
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

                if (state.loading) {
                    LinearProgressIndicator(Modifier.fillMaxWidth())
                }

                if (state.tasks.isEmpty() && !state.loading) {
                    Box(Modifier.weight(1f).fillMaxWidth(), contentAlignment = Alignment.Center) {
                        Text(
                            "暂无下载任务，点右下角添加直链或磁力链接",
                            color = MaterialTheme.colorScheme.outline,
                        )
                    }
                } else {
                    LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                        items(state.tasks, key = { it.id }) { task ->
                            TaskRow(
                                task = task,
                                onPause = { viewModel.pause(task) },
                                onResume = { viewModel.resume(task) },
                                onRetry = { viewModel.retry(task) },
                                onCancel = { viewModel.cancel(task) },
                                onDelete = { deleteTarget = task },
                            )
                            HorizontalDivider()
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

    if (creating) {
        CreateDialog(
            roots = state.roots,
            btAvailable = state.bt,
            onDismiss = { creating = false },
            onConfirm = { kind, source, root, path, paused ->
                creating = false
                viewModel.create(kind, source, root, path, paused)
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
    onConfirm: (kind: String, source: String, root: String, path: String, paused: Boolean) -> Unit,
) {
    var kind by remember { mutableStateOf("http") }
    var source by remember { mutableStateOf("") }
    var rootKey by remember { mutableStateOf(roots.firstOrNull { it.writable }?.key.orEmpty()) }
    var path by remember { mutableStateOf("") }
    var paused by remember { mutableStateOf(false) }
    var rootMenu by remember { mutableStateOf(false) }

    val writable = roots.filter { it.writable }
    val rootLabel = writable.firstOrNull { it.key == rootKey }?.let { root ->
        if (root.freeBytes > 0) "${root.label}（剩余 ${formatSize(root.freeBytes)}）" else root.label
    } ?: "选择保存位置"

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
            }
        },
        confirmButton = {
            TextButton(
                onClick = { onConfirm(kind, source, rootKey, path, paused) },
                enabled = source.isNotBlank() && rootKey.isNotEmpty(),
            ) { Text("添加") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("取消") }
        },
    )
}

private fun statusText(task: DownloadTask): String {
    val label = when (task.status) {
        "queued" -> "排队中"
        "fetching_metadata" -> "获取元数据"
        "downloading" -> "下载中"
        "paused" -> "已暂停"
        "moving" -> "整理文件"
        "done" -> "已完成"
        "failed" -> "失败"
        "cancelled" -> "已取消"
        else -> task.status
    }
    if (task.status == "failed") {
        val reason = task.error.orEmpty()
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
