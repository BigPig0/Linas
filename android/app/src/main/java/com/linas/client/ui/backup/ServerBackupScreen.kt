package com.linas.client.ui.backup

import androidx.activity.compose.BackHandler
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Checkbox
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
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.linas.api.BackupHistoryItem
import com.linas.api.BackupTaskItem
import com.linas.api.BackupVerifyStatus
import com.linas.api.FileEntry
import com.linas.client.ui.common.formatSize
import com.linas.client.ui.common.formatStamp

/** 服务器备份：查看备份任务、立即执行/取消/完整校验与历史（普通用户可用子集）。 */
@Composable
fun ServerBackupScreen(
    onBack: () -> Unit,
    viewModel: ServerBackupViewModel = viewModel(factory = ServerBackupViewModel.Factory),
) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }
    var restorePaths by remember { mutableStateOf<List<String>?>(null) }
    val browseTask = state.browseTask

    BackHandler {
        if (browseTask != null) viewModel.browseUp() else onBack()
    }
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
        Column(Modifier.fillMaxSize()) {
            Row(
                modifier = Modifier.fillMaxWidth().padding(horizontal = 4.dp, vertical = 4.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                IconButton(onClick = {
                    if (browseTask != null) viewModel.browseUp() else onBack()
                }) {
                    Icon(Icons.Filled.ArrowBack, contentDescription = "返回")
                }
                Text(
                    if (browseTask != null) "浏览备份 · ${browseTask.name}" else "服务器备份",
                    style = MaterialTheme.typography.titleMedium,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                IconButton(onClick = {
                    if (browseTask != null) viewModel.reloadBrowse() else viewModel.refresh()
                }) {
                    Icon(Icons.Filled.Refresh, contentDescription = "刷新")
                }
            }
            if (state.loading || state.browseLoading) {
                LinearProgressIndicator(Modifier.fillMaxWidth())
            }
            if (browseTask != null) {
                BrowseContent(
                    state = state,
                    onOpenDir = viewModel::browseOpenDir,
                    onVersion = viewModel::browseSelectVersion,
                    onDownload = viewModel::downloadFile,
                    onRestore = { paths -> restorePaths = paths },
                )
            } else if (state.tasks.isEmpty() && !state.loading) {
                Box(
                    Modifier.weight(1f).fillMaxWidth(),
                    contentAlignment = Alignment.Center,
                ) {
                    Text(
                        "暂无备份任务（任务由管理员在网页端创建）",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                }
            } else {
                LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                    items(state.tasks, key = { it.id }) { task ->
                        BackupTaskRow(
                            task = task,
                            busy = state.busy,
                            onRun = { viewModel.runTask(task) },
                            onCancel = { viewModel.cancelTask(task) },
                            onVerify = { viewModel.verifyTask(task) },
                            onVerifyResult = { viewModel.openVerify(task) },
                            onHistory = { viewModel.openHistory(task) },
                            onBrowse = { viewModel.openBrowse(task) },
                        )
                        HorizontalDivider()
                    }
                }
            }
        }
        SnackbarHost(snackbar, Modifier.align(Alignment.BottomCenter).padding(16.dp))
    }

    val historyTask = state.historyTask
    if (historyTask != null) {
        HistoryDialog(
            task = historyTask,
            loading = state.historyLoading,
            items = state.history,
            onDismiss = viewModel::closeHistory,
        )
    }

    val verifyTask = state.verifyTask
    if (verifyTask != null) {
        VerifyDialog(
            task = verifyTask,
            loading = state.verifyLoading,
            status = state.verify,
            history = state.verifyHistory,
            historyLoading = state.verifyHistoryLoading,
            onDismiss = viewModel::closeVerify,
        )
    }

    val pathsToRestore = restorePaths
    if (pathsToRestore != null) {
        RestoreDialog(
            paths = pathsToRestore,
            busy = state.busy,
            onDismiss = { restorePaths = null },
            onConfirm = { target, overwrite ->
                viewModel.restore(pathsToRestore, target, overwrite) {
                    restorePaths = null
                }
            },
        )
    }
}

/** 备份内容列表：版本选择、路径导航、逐项下载/恢复与整目录/整备份恢复。 */
@Composable
private fun ColumnScope.BrowseContent(
    state: ServerBackupUiState,
    onOpenDir: (FileEntry) -> Unit,
    onVersion: (String) -> Unit,
    onDownload: (FileEntry) -> Unit,
    onRestore: (List<String>) -> Unit,
) {
    val browse = state.browse
    Column(Modifier.weight(1f).fillMaxWidth()) {
        if (browse != null && browse.versions.isNotEmpty()) {
            LazyRow(
                modifier = Modifier.fillMaxWidth(),
                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 4.dp),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                items(browse.versions, key = { it }) { version ->
                    FilterChip(
                        selected = state.browseVersion == version,
                        onClick = { onVersion(version) },
                        label = { Text(version) },
                    )
                }
            }
        }
        Row(
            modifier = Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 2.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                "位置：/" + state.browsePath,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            if (state.browsePath.isNotEmpty()) {
                TextButton(onClick = { onRestore(listOf(state.browsePath)) }) {
                    Text("恢复此目录…")
                }
            }
            TextButton(onClick = { onRestore(listOf("")) }) { Text("恢复全部…") }
        }
        HorizontalDivider()
        val entries = browse?.entries.orEmpty()
        if (entries.isEmpty() && !state.browseLoading) {
            Box(
                Modifier.weight(1f).fillMaxWidth(),
                contentAlignment = Alignment.Center,
            ) {
                Text(
                    if (browse == null) "暂无可浏览内容" else "空目录",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
            }
        } else {
            LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                items(entries, key = { it.name }) { entry ->
                    val relPath = if (state.browsePath.isEmpty()) {
                        entry.name
                    } else {
                        "${state.browsePath}/${entry.name}"
                    }
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .clickable(enabled = entry.isDir) { onOpenDir(entry) }
                            .padding(start = 16.dp, end = 4.dp, top = 8.dp, bottom = 8.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Column(Modifier.weight(1f)) {
                            Text(
                                entry.name,
                                style = MaterialTheme.typography.bodyLarge,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                            val meta = buildList {
                                add(if (entry.isDir) "文件夹" else formatSize(entry.size))
                                formatStamp(entry.mtime).takeIf { it.isNotEmpty() }?.let { add(it) }
                            }.joinToString(" · ")
                            Text(
                                meta,
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.outline,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                        if (!entry.isDir) {
                            TextButton(onClick = { onDownload(entry) }) { Text("下载") }
                        }
                        TextButton(onClick = { onRestore(listOf(relPath)) }) { Text("恢复") }
                    }
                    HorizontalDivider()
                }
            }
        }
    }
}

/** 恢复目标目录与是否覆盖；目标为服务器上的绝对路径，保留备份内相对路径。 */
@Composable
private fun RestoreDialog(
    paths: List<String>,
    busy: Boolean,
    onDismiss: () -> Unit,
    onConfirm: (target: String, overwrite: Boolean) -> Unit,
) {
    var target by remember { mutableStateOf("") }
    var overwrite by remember { mutableStateOf(false) }
    val scopeText = when {
        paths.isEmpty() || paths == listOf("") -> "整个备份"
        paths.size == 1 -> paths.first()
        else -> "${paths.size} 项"
    }
    AlertDialog(
        onDismissRequest = { if (!busy) onDismiss() },
        title = { Text("从备份恢复") },
        text = {
            Column(Modifier.fillMaxWidth()) {
                Text(
                    "恢复内容：$scopeText",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
                Spacer(Modifier.height(8.dp))
                OutlinedTextField(
                    value = target,
                    onValueChange = { target = it },
                    label = { Text("恢复目标目录（服务器路径）") },
                    singleLine = true,
                    enabled = !busy,
                    modifier = Modifier.fillMaxWidth(),
                )
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .clickable(enabled = !busy) { overwrite = !overwrite }
                        .padding(vertical = 4.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Checkbox(
                        checked = overwrite,
                        onCheckedChange = { overwrite = it },
                        enabled = !busy,
                    )
                    Spacer(Modifier.width(6.dp))
                    Text("覆盖已存在的文件（取消 = 跳过）")
                }
            }
        },
        confirmButton = {
            TextButton(
                onClick = { onConfirm(target, overwrite) },
                enabled = !busy && target.isNotBlank(),
            ) { Text("开始恢复") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss, enabled = !busy) { Text("取消") }
        },
    )
}

@Composable
private fun BackupTaskRow(
    task: BackupTaskItem,
    busy: Boolean,
    onRun: () -> Unit,
    onCancel: () -> Unit,
    onVerify: () -> Unit,
    onVerifyResult: () -> Unit,
    onHistory: () -> Unit,
    onBrowse: () -> Unit,
) {
    Column(
        modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 10.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Text(
                task.name.ifEmpty { "未命名任务" },
                style = MaterialTheme.typography.bodyLarge,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            val tags = buildList {
                if (!task.enabled) add("已停用")
                if (task.snapshot) add("版本化")
                if (task.mirror) add("镜像")
                if (task.verify) add("写后校验")
            }
            if (tags.isNotEmpty()) {
                Text(
                    tags.joinToString(" · "),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.outline,
                )
            }
        }
        Spacer(Modifier.height(2.dp))
        Text(
            "${task.source} → ${task.target}",
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.outline,
            maxLines = 2,
            overflow = TextOverflow.Ellipsis,
        )
        if (task.running) {
            Spacer(Modifier.height(6.dp))
            Text(
                if (task.cancelling) "正在取消…" else "备份中…",
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.primary,
            )
            Spacer(Modifier.height(4.dp))
            LinearProgressIndicator(Modifier.fillMaxWidth())
            Spacer(Modifier.height(4.dp))
            val progress = listOfNotNull(
                "文件 ${task.runFiles}",
                "已传 ${formatSize(task.runBytes)}".takeIf { task.runBytes > 0 },
                task.runCurrent.takeIf { it.isNotBlank() }?.let { "当前：$it" },
            ).joinToString(" · ")
            Text(
                progress,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
        if (task.verifying) {
            Spacer(Modifier.height(4.dp))
            Text(
                "完整校验中…",
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.primary,
            )
        }
        val lastStamp = formatStamp(task.lastRun)
        if (lastStamp.isNotEmpty()) {
            Spacer(Modifier.height(4.dp))
            val duration = if (task.lastDurationMs > 0) {
                if (task.lastDurationMs >= 1000) {
                    "${task.lastDurationMs / 1000} 秒"
                } else {
                    "${task.lastDurationMs} 毫秒"
                }
            } else {
                ""
            }
            val summary = buildList {
                add("上次 $lastStamp")
                if (duration.isNotEmpty()) add("耗时 $duration")
                add("复制 ${task.copied}")
                if (task.skipped > 0) add("跳过 ${task.skipped}")
                if (task.deleted > 0) add("清理 ${task.deleted}")
                if (task.bytes > 0) add(formatSize(task.bytes))
                if (task.verified > 0) add("校验 ${task.verified}")
                if (task.retries > 0) add("重试 ${task.retries}")
            }.joinToString(" · ")
            Text(
                summary,
                style = MaterialTheme.typography.bodySmall,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
            )
        }
        val lastError = task.error
        if (!lastError.isNullOrBlank()) {
            Spacer(Modifier.height(2.dp))
            Text(
                "上次错误：$lastError",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.error,
                maxLines = 3,
                overflow = TextOverflow.Ellipsis,
            )
        }
        Row(
            modifier = Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.End,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            TextButton(onClick = onBrowse) { Text("浏览") }
            if (task.running) {
                TextButton(
                    onClick = onCancel,
                    enabled = !busy && !task.cancelling,
                ) { Text("取消") }
            } else {
                TextButton(
                    onClick = onRun,
                    enabled = !busy,
                ) { Text("立即执行") }
            }
            if (task.verify && !task.running) {
                TextButton(
                    onClick = onVerify,
                    enabled = !busy && !task.verifying,
                ) { Text("校验") }
            }
            if (task.verifying || task.lastRun > 0) {
                TextButton(onClick = onVerifyResult) { Text("校验结果") }
            }
            TextButton(onClick = onHistory) { Text("历史") }
        }
    }
}

@Composable
private fun HistoryDialog(
    task: String,
    loading: Boolean,
    items: List<BackupHistoryItem>,
    onDismiss: () -> Unit,
) {
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("备份历史 · $task") },
        text = {
            Column(Modifier.fillMaxWidth()) {
                if (loading) {
                    LinearProgressIndicator(Modifier.fillMaxWidth())
                } else if (items.isEmpty()) {
                    Text(
                        "暂无历史记录",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                }
                Column(
                    Modifier
                        .fillMaxWidth()
                        .heightIn(max = 380.dp)
                        .verticalScroll(rememberScrollState()),
                ) {
                    items.forEach { item ->
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Text(
                                if (item.ok) "成功" else "失败",
                                style = MaterialTheme.typography.labelMedium,
                                color = if (item.ok) {
                                    MaterialTheme.colorScheme.primary
                                } else {
                                    MaterialTheme.colorScheme.error
                                },
                            )
                            Spacer(Modifier.width(8.dp))
                            Text(
                                formatStamp(item.started),
                                style = MaterialTheme.typography.bodySmall,
                                modifier = Modifier.weight(1f),
                            )
                        }
                        val counts = buildList {
                            add("复制 ${item.copied}")
                            if (item.skipped > 0) add("跳过 ${item.skipped}")
                            if (item.deleted > 0) add("清理 ${item.deleted}")
                            if (item.bytes > 0) add(formatSize(item.bytes))
                            if (item.verified > 0) add("校验 ${item.verified}")
                        }.joinToString(" · ")
                        Text(
                            counts,
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.outline,
                        )
                        if (item.error.isNotBlank()) {
                            Text(
                                item.error,
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.error,
                                maxLines = 4,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                        Spacer(Modifier.height(8.dp))
                        HorizontalDivider()
                        Spacer(Modifier.height(8.dp))
                    }
                }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("关闭") } },
    )
}

@Composable
private fun VerifyDialog(
    task: String,
    loading: Boolean,
    status: BackupVerifyStatus?,
    history: List<BackupVerifyStatus>,
    historyLoading: Boolean,
    onDismiss: () -> Unit,
) {
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("校验结果 · $task") },
        text = {
            Column(Modifier.fillMaxWidth()) {
                if (loading) {
                    LinearProgressIndicator(Modifier.fillMaxWidth())
                } else if (status == null || !status.found) {
                    Text(
                        "尚无校验记录",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                } else {
                    if (status.running) {
                        val total = status.total.coerceAtLeast(1)
                        LinearProgressIndicator(
                            progress = { (status.checked.toFloat() / total).coerceIn(0f, 1f) },
                            modifier = Modifier.fillMaxWidth(),
                        )
                        Spacer(Modifier.height(4.dp))
                        Text(
                            "校验中 ${status.checked}/${status.total}",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.outline,
                        )
                    } else {
                        Text(
                            if (status.okAll) "全部通过" else "发现问题",
                            style = MaterialTheme.typography.titleSmall,
                            color = if (status.okAll) {
                                MaterialTheme.colorScheme.primary
                            } else {
                                MaterialTheme.colorScheme.error
                            },
                        )
                        val stamp = formatStamp(if (status.finished > 0) status.finished else status.started)
                        if (stamp.isNotEmpty()) {
                            Text(
                                "完成于 $stamp",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.outline,
                            )
                        }
                    }
                    Spacer(Modifier.height(6.dp))
                    val counts = buildList {
                        add("总数 ${status.total}")
                        add("已检 ${status.checked}")
                        add("正常 ${status.ok}")
                        if (status.mismatch > 0) add("不一致 ${status.mismatch}")
                        if (status.missing > 0) add("缺失 ${status.missing}")
                        if (status.sizeMismatch > 0) add("大小不符 ${status.sizeMismatch}")
                        if (status.noDigest > 0) add("无摘要 ${status.noDigest}")
                        if (status.unreadable > 0) add("不可读 ${status.unreadable}")
                        if (status.extra > 0) add("多余 ${status.extra}")
                        add("坏块 ${status.badBlocks}/${status.blockChecked}")
                        if (status.bytes > 0) add(formatSize(status.bytes))
                    }.joinToString(" · ")
                    Text(counts, style = MaterialTheme.typography.bodySmall)
                    if (status.error.isNotBlank()) {
                        Spacer(Modifier.height(4.dp))
                        Text(
                            status.error,
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.error,
                        )
                    }
                    if (status.problems.isNotEmpty()) {
                        Spacer(Modifier.height(6.dp))
                        val truncated = if (status.problemsTruncated > 0) "，已截断" else ""
                        Text(
                            "问题明细（${status.problems.size}$truncated）",
                            style = MaterialTheme.typography.labelMedium,
                            color = MaterialTheme.colorScheme.outline,
                        )
                        Column(
                            Modifier
                                .fillMaxWidth()
                                .heightIn(max = 220.dp)
                                .verticalScroll(rememberScrollState()),
                        ) {
                            status.problems.take(100).forEach { line ->
                                Text(
                                    line.replace('\t', ' '),
                                    style = MaterialTheme.typography.bodySmall,
                                    maxLines = 2,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }
                        }
                    }
                }
                Spacer(Modifier.height(8.dp))
                HorizontalDivider()
                Spacer(Modifier.height(6.dp))
                Text(
                    "历史校验（最近 ${history.size} 次）",
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.outline,
                )
                if (historyLoading) {
                    Spacer(Modifier.height(4.dp))
                    LinearProgressIndicator(Modifier.fillMaxWidth())
                } else if (history.isEmpty()) {
                    Text(
                        "暂无历史校验记录",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                } else {
                    Column(
                        Modifier
                            .fillMaxWidth()
                            .heightIn(max = 200.dp)
                            .verticalScroll(rememberScrollState()),
                    ) {
                        history.take(20).forEach { item ->
                            val stamp = formatStamp(
                                if (item.finished > 0) item.finished else item.started
                            )
                            Text(
                                (if (item.okAll) "通过" else "有问题") +
                                    if (stamp.isNotEmpty()) " · $stamp" else "",
                                style = MaterialTheme.typography.bodySmall,
                                color = if (item.okAll) {
                                    MaterialTheme.colorScheme.primary
                                } else {
                                    MaterialTheme.colorScheme.error
                                },
                            )
                            Text(
                                "总数 ${item.total} · 坏块 ${item.badBlocks}/${item.blockChecked}" +
                                    if (item.mismatch + item.missing + item.unreadable + item.extra > 0) {
                                        " · 问题 ${item.mismatch + item.missing + item.unreadable + item.extra}"
                                    } else {
                                        ""
                                    },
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
