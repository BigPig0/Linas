package com.linas.client.ui.shares

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.MoreVert
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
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
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.linas.api.MountShareLink
import com.linas.api.ShareLink
import com.linas.api.ShareTarget
import com.linas.client.ui.common.formatStamp
import kotlinx.coroutines.launch

@Composable
fun SharesScreen(
    onBack: () -> Unit,
    viewModel: SharesViewModel = viewModel(factory = SharesViewModel.Factory),
) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }
    val scope = rememberCoroutineScope()
    val context = LocalContext.current
    var revokeTarget by remember { mutableStateOf<ShareLink?>(null) }
    var detailTarget by remember { mutableStateOf<ShareLink?>(null) }
    var mountRevokeTarget by remember { mutableStateOf<MountShareLink?>(null) }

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

    fun copy(link: ShareLink) {
        val clipboard = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
        clipboard?.setPrimaryClip(ClipData.newPlainText("分享链接", viewModel.url(link)))
        scope.launch { snackbar.showSnackbar("已复制链接") }
    }

    fun copyMount(link: MountShareLink) {
        val clipboard = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
        clipboard?.setPrimaryClip(ClipData.newPlainText("分享链接", viewModel.mountUrl(link)))
        scope.launch { snackbar.showSnackbar("已复制链接") }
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
                    "分享链接",
                    style = MaterialTheme.typography.titleMedium,
                    modifier = Modifier.weight(1f),
                )
                IconButton(onClick = viewModel::load) {
                    Icon(Icons.Filled.Refresh, contentDescription = "刷新")
                }
            }

            if (state.loading) {
                LinearProgressIndicator(Modifier.fillMaxWidth())
            }

            if (state.links.isEmpty() && state.mountLinks.isEmpty() &&
                state.targets.isEmpty() && !state.loading
            ) {
                Box(Modifier.weight(1f).fillMaxWidth(), contentAlignment = Alignment.Center) {
                    Text("暂无分享链接", color = MaterialTheme.colorScheme.outline)
                }
            } else {
                LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                    items(state.links, key = { it.id }) { link ->
                        LinkRow(
                            link = link,
                            url = viewModel.url(link),
                            onOpen = { detailTarget = link },
                            onCopy = { copy(link) },
                            onRevoke = { revokeTarget = link },
                        )
                        HorizontalDivider()
                    }
                    if (state.mountLinks.isNotEmpty()) {
                        item(key = "mount-header") {
                            Text(
                                "挂载点分享",
                                style = MaterialTheme.typography.labelMedium,
                                color = MaterialTheme.colorScheme.outline,
                                modifier = Modifier.padding(start = 16.dp, top = 12.dp, bottom = 4.dp),
                            )
                        }
                        items(state.mountLinks, key = { "mount-" + it.token }) { link ->
                            MountLinkRow(
                                link = link,
                                url = viewModel.mountUrl(link),
                                onCopy = { copyMount(link) },
                                onRevoke = { mountRevokeTarget = link },
                            )
                            HorizontalDivider()
                        }
                    }
                    if (state.targets.isNotEmpty()) {
                        item(key = "target-header") {
                            Text(
                                "可访问的协议共享",
                                style = MaterialTheme.typography.labelMedium,
                                color = MaterialTheme.colorScheme.outline,
                                modifier = Modifier.padding(start = 16.dp, top = 12.dp, bottom = 4.dp),
                            )
                        }
                        items(state.targets, key = { "target-" + it.id }) { target ->
                            ShareTargetRow(target)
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

    revokeTarget?.let { link ->
        AlertDialog(
            onDismissRequest = { revokeTarget = null },
            title = { Text("撤销分享") },
            text = {
                Text(
                    "撤销后该链接立即失效：" +
                        link.path.ifEmpty { "/" },
                )
            },
            confirmButton = {
                TextButton(onClick = {
                    revokeTarget = null
                    viewModel.revoke(link)
                }) { Text("撤销") }
            },
            dismissButton = {
                TextButton(onClick = { revokeTarget = null }) { Text("取消") }
            },
        )
    }

    mountRevokeTarget?.let { link ->
        AlertDialog(
            onDismissRequest = { mountRevokeTarget = null },
            title = { Text("撤销分享") },
            text = {
                Text("撤销后该链接立即失效：挂载 #${link.mount} ${link.path.ifEmpty { "/" }}")
            },
            confirmButton = {
                TextButton(onClick = {
                    mountRevokeTarget = null
                    viewModel.revokeMount(link)
                }) { Text("撤销") }
            },
            dismissButton = {
                TextButton(onClick = { mountRevokeTarget = null }) { Text("取消") }
            },
        )
    }

    detailTarget?.let { link ->
        val url = viewModel.url(link)
        AlertDialog(
            onDismissRequest = { detailTarget = null },
            title = { Text("分享链接详情") },
            text = {
                Column {
                    SelectionContainer {
                        Text(url, style = MaterialTheme.typography.bodyMedium)
                    }
                    DetailLine("位置", pathLabel(link))
                    DetailLine("状态", linkState(link))
                    DetailLine(
                        "创建",
                        buildString {
                            append(link.createdBy.ifEmpty { "-" })
                            val created = formatStamp(link.createdAt)
                            if (created.isNotEmpty()) append(" · ").append(created)
                        },
                    )
                    DetailLine(
                        "有效期",
                        if (link.expiresAt > 0) "${formatStamp(link.expiresAt)} 到期" else "永久有效",
                    )
                    DetailLine("下载", "${link.downloads} 次")
                    DetailLine("口令", if (link.hasPassword) "有（访问者需输入）" else "无")
                }
            },
            confirmButton = {
                TextButton(onClick = { copy(link) }) { Text("复制链接") }
            },
            dismissButton = {
                Row {
                    TextButton(onClick = {
                        detailTarget = null
                        revokeTarget = link
                    }) { Text("撤销") }
                    TextButton(onClick = { detailTarget = null }) { Text("关闭") }
                }
            },
        )
    }
}

/** 挂载点分享链接行：路径、完整 URL、过期/下载次数，菜单只有复制与撤销。 */
@Composable
private fun MountLinkRow(
    link: MountShareLink,
    url: String,
    onCopy: () -> Unit,
    onRevoke: () -> Unit,
) {
    var menuOpen by remember { mutableStateOf(false) }
    val meta = buildList {
        add(
            if (link.expireAt > 0) "${formatStamp(link.expireAt)} 过期" else "永久有效"
        )
        if (link.maxDownloads > 0) {
            add("下载 ${link.downloads}/${link.maxDownloads} 次")
        } else {
            add("下载 ${link.downloads} 次")
        }
    }.joinToString(" · ")

    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onCopy)
            .padding(start = 16.dp, end = 4.dp, top = 10.dp, bottom = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Column(Modifier.weight(1f)) {
            Text(
                "挂载 #${link.mount} ${link.path.ifEmpty { "/" }}",
                style = MaterialTheme.typography.bodyLarge,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                url,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.primary,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                meta,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
        Box {
            IconButton(onClick = { menuOpen = true }) {
                Icon(Icons.Filled.MoreVert, contentDescription = "更多")
            }
            DropdownMenu(expanded = menuOpen, onDismissRequest = { menuOpen = false }) {
                DropdownMenuItem(
                    text = { Text("复制链接") },
                    onClick = {
                        menuOpen = false
                        onCopy()
                    },
                )
                DropdownMenuItem(
                    text = { Text("撤销") },
                    onClick = {
                        menuOpen = false
                        onRevoke()
                    },
                )
            }
        }
    }
}

@Composable
private fun LinkRow(
    link: ShareLink,
    url: String,
    onOpen: () -> Unit,
    onCopy: () -> Unit,
    onRevoke: () -> Unit,
) {
    var menuOpen by remember { mutableStateOf(false) }

    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onOpen)
            .padding(start = 16.dp, end = 4.dp, top = 10.dp, bottom = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Column(Modifier.weight(1f)) {
            Text(
                pathLabel(link),
                style = MaterialTheme.typography.bodyLarge,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                url,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.primary,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                metaText(link),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
        Box {
            IconButton(onClick = { menuOpen = true }) {
                Icon(Icons.Filled.MoreVert, contentDescription = "更多")
            }
            DropdownMenu(expanded = menuOpen, onDismissRequest = { menuOpen = false }) {
                DropdownMenuItem(
                    text = { Text("复制链接") },
                    onClick = {
                        menuOpen = false
                        onCopy()
                    },
                )
                DropdownMenuItem(
                    text = { Text("撤销") },
                    onClick = {
                        menuOpen = false
                        onRevoke()
                    },
                )
            }
        }
    }
}

private fun pathLabel(link: ShareLink): String {
    val prefix = if (link.share == "@private") "我的网盘" else link.share
    val path = link.path.trim('/')
    return if (path.isEmpty()) prefix else "$prefix / $path"
}

private fun metaText(link: ShareLink): String {
    val parts = buildList {
        add(if (link.hasPassword) "有口令" else "无口令")
        add(if (link.expiresAt > 0) "${formatStamp(link.expiresAt)} 过期" else "永久有效")
        add("下载 ${link.downloads} 次")
    }
    return parts.joinToString(" · ")
}

@Composable
private fun DetailLine(label: String, value: String) {
    Row(Modifier.fillMaxWidth().padding(top = 6.dp)) {
        Text(
            label,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.outline,
            modifier = Modifier.width(56.dp),
        )
        Text(value, style = MaterialTheme.typography.bodySmall)
    }
}

private fun linkState(link: ShareLink): String = when {
    !link.enabled -> "已失效"
    link.expiresAt > 0 && link.expiresAt * 1000 <= System.currentTimeMillis() -> "已过期"
    else -> "有效"
}

@Composable
private fun ShareTargetRow(target: ShareTarget) {
    Column(Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 8.dp)) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Text(
                target.name.ifEmpty { "未命名共享" },
                style = MaterialTheme.typography.bodyLarge,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            Text(
                protocolLabel(target.protocol),
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.primary,
            )
        }
        val parts = buildList {
            add(if (target.canWrite) "可读写" else "只读")
            if (target.protocol.equals("smb", ignoreCase = true) && target.smbEncrypt) {
                add("SMB 加密")
            }
            if (target.guestOk) add("允许来宾")
            if (!target.pathExists) add("服务器目录不可用")
        }
        Text(
            parts.joinToString(" · "),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.outline,
        )
    }
}

private fun protocolLabel(protocol: String): String = when (protocol.lowercase()) {
    "smb" -> "SMB"
    "ftp" -> "FTP"
    "sftp" -> "SFTP"
    "webdav" -> "WebDAV"
    else -> protocol.uppercase()
}
