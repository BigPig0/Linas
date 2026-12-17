package com.linas.client.ui.backup

import androidx.activity.compose.BackHandler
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
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.linas.api.BackupHistoryItem
import com.linas.api.BackupTaskItem
import com.linas.api.BackupVerifyStatus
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

    BackHandler { onBack() }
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
                IconButton(onClick = onBack) {
                    Icon(Icons.Filled.ArrowBack, contentDescription = "返回")
                }
                Text(
                    "服务器备份",
                    style = MaterialTheme.typography.titleMedium,
                    modifier = Modifier.weight(1f),
                )
                IconButton(onClick = viewModel::refresh) {
                    Icon(Icons.Filled.Refresh, contentDescription = "刷新")
                }
            }
            if (state.loading) {
                LinearProgressIndicator(Modifier.fillMaxWidth())
            }
            if (state.tasks.isEmpty() && !state.loading) {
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
            onDismiss = viewModel::closeVerify,
        )
    }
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
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.End,
            verticalAlignment = Alignment.CenterVertically,
        ) {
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
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("关闭") } },
    )
}
