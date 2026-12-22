package com.linas.client.ui.trash

import androidx.activity.compose.BackHandler
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.MoreVert
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Checkbox
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Surface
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
import com.linas.api.TrashEntry
import com.linas.client.ui.common.formatSize
import com.linas.client.ui.common.formatStamp

/**
 * 回收站：网盘与可读共享的跨根列表（`/api/trash/all`）。
 * 本地文件夹（`mount:`）没有回收站，不会出现在这里。
 */
@Composable
fun TrashScreen(
    onBack: () -> Unit,
    viewModel: TrashViewModel = viewModel(factory = TrashViewModel.Factory),
) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }
    var restoreTarget by remember { mutableStateOf<TrashEntry?>(null) }
    var purgeTarget by remember { mutableStateOf<TrashEntry?>(null) }
    var clearTarget by remember { mutableStateOf<String?>(null) }
    var batchRestore by remember { mutableStateOf(false) }
    var batchPurge by remember { mutableStateOf(false) }
    val selectable = remember(state.entries) { state.entries.filter { it.writable } }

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
                if (state.selecting) {
                    IconButton(onClick = viewModel::exitSelecting) {
                        Icon(Icons.Filled.Close, contentDescription = "退出多选")
                    }
                    Text(
                        "已选 ${state.selected.size} 项",
                        style = MaterialTheme.typography.titleMedium,
                        modifier = Modifier.weight(1f),
                    )
                    val allSelected = selectable.isNotEmpty() &&
                        selectable.all { trashKey(it) in state.selected }
                    TextButton(
                        onClick = { viewModel.selectAll(selectable.map(::trashKey)) },
                        enabled = selectable.isNotEmpty(),
                    ) { Text(if (allSelected) "取消全选" else "全选") }
                    TextButton(
                        onClick = { batchRestore = true },
                        enabled = state.selected.isNotEmpty(),
                    ) { Text("还原") }
                    TextButton(
                        onClick = { batchPurge = true },
                        enabled = state.selected.isNotEmpty(),
                    ) { Text("删除") }
                } else {
                    IconButton(onClick = onBack) {
                        Icon(Icons.Filled.ArrowBack, contentDescription = "返回")
                    }
                    Text(
                        "回收站",
                        style = MaterialTheme.typography.titleMedium,
                        modifier = Modifier.weight(1f),
                    )
                    if (selectable.isNotEmpty()) {
                        TextButton(onClick = viewModel::startSelecting) { Text("多选") }
                    }
                    IconButton(onClick = viewModel::load) {
                        Icon(Icons.Filled.Refresh, contentDescription = "刷新")
                    }
                }
            }

            if (state.loading) {
                LinearProgressIndicator(Modifier.fillMaxWidth())
            }

            if (!state.enabled) {
                Surface(
                    color = MaterialTheme.colorScheme.surfaceVariant,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        "服务端已关闭回收站：新的删除会直接永久删除，已有条目仍可还原或清理。",
                        style = MaterialTheme.typography.bodySmall,
                        modifier = Modifier.padding(horizontal = 16.dp, vertical = 10.dp),
                    )
                }
            }

            val groups = state.entries.groupBy { it.share }
            if (groups.isEmpty() && !state.loading) {
                Box(Modifier.weight(1f).fillMaxWidth(), contentAlignment = Alignment.Center) {
                    Text("回收站是空的", color = MaterialTheme.colorScheme.outline)
                }
            } else {
                LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                    groups.forEach { (share, entries) ->
                        item(key = "share:$share") {
                            SectionHeader(
                                share = share,
                                count = entries.size,
                                canClear = entries.any { it.writable },
                                onClear = { clearTarget = share },
                            )
                            HorizontalDivider()
                        }
                        items(entries, key = { "$share/${it.id}" }) { entry ->
                            TrashRow(
                                entry = entry,
                                selecting = state.selecting,
                                selected = trashKey(entry) in state.selected,
                                onToggleSelected = { viewModel.toggleSelected(entry) },
                                onRestore = { restoreTarget = entry },
                                onPurge = { purgeTarget = entry },
                            )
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

    restoreTarget?.let { entry ->
        AlertDialog(
            onDismissRequest = { restoreTarget = null },
            title = { Text("还原") },
            text = {
                Text(
                    "把「${pathLabel(entry)}」还原到原位置？" +
                        "如果原位置已有同名文件，还原会失败。",
                )
            },
            confirmButton = {
                TextButton(onClick = {
                    restoreTarget = null
                    viewModel.restore(entry)
                }) { Text("还原") }
            },
            dismissButton = {
                TextButton(onClick = { restoreTarget = null }) { Text("取消") }
            },
        )
    }

    purgeTarget?.let { entry ->
        AlertDialog(
            onDismissRequest = { purgeTarget = null },
            title = { Text("彻底删除") },
            text = { Text("「${pathLabel(entry)}」将被永久删除，无法恢复。") },
            confirmButton = {
                TextButton(onClick = {
                    purgeTarget = null
                    viewModel.purge(entry)
                }) { Text("删除") }
            },
            dismissButton = {
                TextButton(onClick = { purgeTarget = null }) { Text("取消") }
            },
        )
    }

    if (batchRestore) {
        AlertDialog(
            onDismissRequest = { batchRestore = false },
            title = { Text("还原所选") },
            text = { Text("把所选的 ${state.selected.size} 项还原到原位置？若原位置已有同名文件会失败。") },
            confirmButton = {
                TextButton(onClick = {
                    batchRestore = false
                    viewModel.restoreSelected(
                        state.entries.filter { trashKey(it) in state.selected }
                    )
                }) { Text("还原") }
            },
            dismissButton = {
                TextButton(onClick = { batchRestore = false }) { Text("取消") }
            },
        )
    }

    if (batchPurge) {
        AlertDialog(
            onDismissRequest = { batchPurge = false },
            title = { Text("彻底删除所选") },
            text = { Text("所选的 ${state.selected.size} 项将被永久删除，无法恢复。") },
            confirmButton = {
                TextButton(onClick = {
                    batchPurge = false
                    viewModel.purgeSelected(
                        state.entries.filter { trashKey(it) in state.selected }
                    )
                }) { Text("删除") }
            },
            dismissButton = {
                TextButton(onClick = { batchPurge = false }) { Text("取消") }
            },
        )
    }

    clearTarget?.let { share ->
        val count = state.entries.count { it.share == share }
        AlertDialog(
            onDismissRequest = { clearTarget = null },
            title = { Text("清空回收站") },
            text = { Text("清空「${shareLabel(share)}」下的 $count 个条目？此操作无法恢复。") },
            confirmButton = {
                TextButton(onClick = {
                    clearTarget = null
                    viewModel.clear(share)
                }) { Text("清空") }
            },
            dismissButton = {
                TextButton(onClick = { clearTarget = null }) { Text("取消") }
            },
        )
    }
}

@Composable
private fun SectionHeader(
    share: String,
    count: Int,
    canClear: Boolean,
    onClear: () -> Unit,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .padding(start = 16.dp, end = 4.dp, top = 10.dp, bottom = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Column(Modifier.weight(1f)) {
            Text(shareLabel(share), style = MaterialTheme.typography.titleSmall)
            Text(
                "$count 项",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
            )
        }
        if (canClear) {
            TextButton(onClick = onClear) { Text("清空") }
        }
    }
}

@Composable
private fun TrashRow(
    entry: TrashEntry,
    selecting: Boolean,
    selected: Boolean,
    onToggleSelected: () -> Unit,
    onRestore: () -> Unit,
    onPurge: () -> Unit,
) {
    var menuOpen by remember { mutableStateOf(false) }

    Row(
        modifier = Modifier
            .fillMaxWidth()
            .then(
                if (selecting && entry.writable) {
                    Modifier.clickable(onClick = onToggleSelected)
                } else {
                    Modifier
                }
            )
            .padding(start = 16.dp, end = 4.dp, top = 10.dp, bottom = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        if (selecting) {
            Checkbox(
                checked = selected,
                onCheckedChange = null,
                enabled = entry.writable,
            )
            Spacer(Modifier.width(4.dp))
        }
        Column(Modifier.weight(1f)) {
            Text(
                pathLabel(entry),
                style = MaterialTheme.typography.bodyLarge,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                metaText(entry),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
        if (!selecting && entry.writable) {
            Box {
                IconButton(onClick = { menuOpen = true }) {
                    Icon(Icons.Filled.MoreVert, contentDescription = "更多")
                }
                DropdownMenu(expanded = menuOpen, onDismissRequest = { menuOpen = false }) {
                    DropdownMenuItem(
                        text = { Text("还原") },
                        onClick = {
                            menuOpen = false
                            onRestore()
                        },
                    )
                    DropdownMenuItem(
                        text = { Text("彻底删除") },
                        onClick = {
                            menuOpen = false
                            onPurge()
                        },
                    )
                }
            }
        }
    }
}

private fun shareLabel(share: String): String =
    if (share.isEmpty() || share == "@private") "我的网盘" else share

private fun pathLabel(entry: TrashEntry): String =
    entry.path.trim('/').ifEmpty { "/" }

private fun metaText(entry: TrashEntry): String {
    val parts = buildList {
        add(if (entry.isDir) "文件夹" else formatSize(entry.size))
        val stamp = formatStamp(entry.ts)
        if (stamp.isNotEmpty()) add("$stamp 删除")
    }
    return parts.joinToString(" · ")
}
