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
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Add
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.Create
import androidx.compose.material.icons.filled.MoreVert
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material3.AlertDialog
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
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.content.ContextCompat
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.linas.api.FileEntry
import com.linas.api.FileRoot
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

    BackHandler(enabled = state.root != null) {
        if (state.path.isEmpty()) viewModel.closeRoot() else viewModel.up()
    }

    val pendingDownload = remember { mutableStateOf<FileEntry?>(null) }
    val permissionLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.RequestPermission()
    ) { granted ->
        val entry = pendingDownload.value
        pendingDownload.value = null
        if (granted && entry != null) {
            viewModel.download(entry)
        } else if (!granted) {
            scope.launch { snackbar.showSnackbar("需要存储权限才能保存到下载目录") }
        }
    }
    val onDownload: (FileEntry) -> Unit = { entry ->
        val legacyPermission = Build.VERSION.SDK_INT <= Build.VERSION_CODES.P &&
            ContextCompat.checkSelfPermission(
                context,
                Manifest.permission.WRITE_EXTERNAL_STORAGE,
            ) != PackageManager.PERMISSION_GRANTED
        if (legacyPermission) {
            pendingDownload.value = entry
            permissionLauncher.launch(Manifest.permission.WRITE_EXTERNAL_STORAGE)
        } else {
            viewModel.download(entry)
        }
    }

    Box(Modifier.fillMaxSize()) {
        when {
            state.root == null -> RootList(
                state = state,
                onOpen = viewModel::openRoot,
                onRefresh = viewModel::loadRoots,
            )
            else -> Browser(
                state = state,
                viewModel = viewModel,
                context = context,
                onDownload = onDownload,
            )
        }
        SnackbarHost(
            hostState = snackbar,
            modifier = Modifier.align(Alignment.BottomCenter).padding(16.dp),
        )
    }
}

@Composable
private fun RootList(
    state: FilesUiState,
    onOpen: (FileRoot) -> Unit,
    onRefresh: () -> Unit,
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
) {
    var creating by remember { mutableStateOf(false) }
    var renameTarget by remember { mutableStateOf<FileEntry?>(null) }
    var deleteTarget by remember { mutableStateOf<FileEntry?>(null) }
    var shareTarget by remember { mutableStateOf<FileEntry?>(null) }

    val uploadLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.OpenDocument()
    ) { uri ->
        if (uri != null) viewModel.upload(uri)
    }

    Column(Modifier.fillMaxSize()) {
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
            IconButton(
                onClick = { uploadLauncher.launch(arrayOf("*/*")) },
                enabled = state.writable && !state.uploading,
            ) {
                Icon(Icons.Filled.Add, contentDescription = "上传")
            }
            IconButton(onClick = { creating = true }, enabled = state.writable) {
                Icon(Icons.Filled.Create, contentDescription = "新建文件夹")
            }
            IconButton(onClick = { viewModel.refresh() }) {
                Icon(Icons.Filled.Refresh, contentDescription = "刷新")
            }
        }

        if (state.loading) {
            LinearProgressIndicator(Modifier.fillMaxWidth())
        }

        if (state.uploading) {
            val fraction = if (state.uploadTotal > 0) {
                (state.uploadDone.toFloat() / state.uploadTotal).coerceIn(0f, 1f)
            } else {
                0f
            }
            LinearProgressIndicator(
                progress = { fraction },
                modifier = Modifier.fillMaxWidth(),
            )
            Text(
                "正在上传 ${state.uploadName} · ${(fraction * 100).toInt()}%",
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
                        canShare = state.root?.canShareLink == true,
                        onRename = { renameTarget = entry },
                        onShare = { shareTarget = entry },
                        onDelete = { deleteTarget = entry },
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
        ShareDialog(
            name = entry.name,
            onDismiss = { shareTarget = null },
            onConfirm = { password, expiresSec ->
                shareTarget = null
                viewModel.createShareLink(entry, password, expiresSec)
            },
        )
    }

    state.shareLink?.let { link ->
        ShareResultDialog(
            url = viewModel.shareUrl(link.url),
            hasPassword = link.hasPassword,
            onDismiss = viewModel::consumeShareLink,
        )
    }
}

@Composable
private fun FileRow(
    entry: FileEntry,
    onClick: () -> Unit,
    canShare: Boolean,
    onRename: () -> Unit,
    onShare: () -> Unit,
    onDelete: () -> Unit,
) {
    var menuOpen by remember { mutableStateOf(false) }

    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onClick)
            .padding(horizontal = 16.dp, vertical = 12.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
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
                DropdownMenuItem(
                    text = { Text("重命名") },
                    onClick = {
                        menuOpen = false
                        onRename()
                    },
                )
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
    onDismiss: () -> Unit,
    onConfirm: (password: String, expiresSec: Long) -> Unit,
) {
    var password by remember { mutableStateOf("") }
    var expiry by remember { mutableIntStateOf(0) }
    var customDays by remember { mutableStateOf("") }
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
            }
        },
        confirmButton = {
            TextButton(
                onClick = { expiresSec?.let { onConfirm(password, it) } },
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
