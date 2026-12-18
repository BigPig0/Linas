package com.linas.client.ui.rdesk

import androidx.activity.compose.BackHandler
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
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.MoreVert
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material3.AssistChip
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.ListItem
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.AlertDialog
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.linas.api.RdeskAddressEntry
import com.linas.api.RdeskPeer
import com.linas.client.ui.common.formatStamp

/** 一次会话的目标：nonce 让「退出后重新进入」拿到新的 ViewModel（避免复用已断开的实例）。 */
private data class SessionTarget(val peer: RdeskPeer, val password: String, val nonce: Long)

/**
 * 远程桌面入口：设备列表 → 连接页。
 *
 * 只使用普通用户可访问的接口：`/api/rdesk/peers`（自己的设备）、
 * `/api/rdesk/addressbook`（自己的官方地址簿）与 `/api/rdesk/credentials`
 * （自己的免密 hash）。没有免密 hash 时要求输密码。
 */
@Composable
fun RdeskDevicesScreen(
    onBack: () -> Unit,
    viewModel: RdeskDevicesViewModel = viewModel(factory = RdeskDevicesViewModel.Factory),
) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    var session by remember { mutableStateOf<SessionTarget?>(null) }
    var askPassword by remember { mutableStateOf<RdeskPeer?>(null) }
    var password by remember { mutableStateOf("") }
    var renameTarget by remember { mutableStateOf<RdeskPeer?>(null) }
    var renameText by remember { mutableStateOf("") }
    var deletePeerTarget by remember { mutableStateOf<RdeskPeer?>(null) }
    var deleteBookTarget by remember { mutableStateOf<RdeskAddressEntry?>(null) }

    val active = session
    if (active != null) {
        val key = "rdesk-${active.peer.id}-${active.nonce}"
        val sessionViewModel: RdeskViewModel = viewModel(
            key = key,
            factory = RdeskViewModel.factory(active.peer, active.password),
        )
        RdeskScreen(
            viewModel = sessionViewModel,
            onBack = {
                sessionViewModel.stop()
                session = null
            },
        )
        return
    }

    BackHandler { onBack() }

    Column(Modifier.fillMaxSize()) {
        Row(
            modifier = Modifier.fillMaxWidth().padding(horizontal = 4.dp, vertical = 4.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            IconButton(onClick = onBack) {
                Icon(Icons.Filled.ArrowBack, contentDescription = "返回")
            }
            Text("远程桌面", style = MaterialTheme.typography.titleMedium)
            Spacer(Modifier.weight(1f))
            IconButton(onClick = viewModel::load) {
                Icon(Icons.Filled.Refresh, contentDescription = "刷新")
            }
        }

        if (state.loading) {
            Box(Modifier.fillMaxWidth().padding(24.dp), contentAlignment = Alignment.Center) {
                CircularProgressIndicator()
            }
        }

        if (state.error != null) {
            Text(
                state.error.orEmpty(),
                color = MaterialTheme.colorScheme.error,
                style = MaterialTheme.typography.bodySmall,
                modifier = Modifier.padding(horizontal = 16.dp, vertical = 8.dp),
            )
        }

        if (!state.loading && state.error == null && state.peers.isEmpty() &&
            state.addressBook.isEmpty()
        ) {
            Text(
                "没有可远控的设备。在被控电脑上用 RustDesk 客户端把中继服务器指向本服务器" +
                    "并登录后，这里就会出现它。",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
                modifier = Modifier.padding(16.dp),
            )
        }

        val connect: (RdeskPeer) -> Unit = { peer ->
            if (state.savedCredentials.contains(peer.id)) {
                session = SessionTarget(peer, "", System.nanoTime())
            } else {
                password = ""
                askPassword = peer
            }
        }

        LazyColumn(Modifier.fillMaxSize()) {
            items(state.peers, key = { it.id }) { peer ->
                RdeskPeerRow(
                    peer = peer,
                    onClick = { connect(peer) },
                    onRename = {
                        renameTarget = peer
                        renameText = peer.alias
                    },
                    onDelete = { deletePeerTarget = peer },
                )
                HorizontalDivider()
            }
            if (state.addressBook.isNotEmpty()) {
                item(key = "ab-header") {
                    Text(
                        "地址簿",
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.outline,
                        modifier = Modifier.padding(start = 16.dp, top = 12.dp, bottom = 4.dp),
                    )
                }
                items(state.addressBook, key = { "ab-" + it.id }) { entry ->
                    val peer = entry.asPeer()
                    RdeskPeerRow(
                        peer = peer,
                        onClick = { connect(peer) },
                        onDelete = { deleteBookTarget = entry },
                    )
                    HorizontalDivider()
                }
            }
        }
    }

    askPassword?.let { peer ->
        AlertDialog(
            onDismissRequest = { askPassword = null },
            title = { Text("连接 ${peer.title}") },
            text = {
                Column {
                    Text(
                        "没有保存免密凭据，请输入该设备的 RustDesk 密码。",
                        style = MaterialTheme.typography.bodySmall,
                    )
                    Spacer(Modifier.height(8.dp))
                    OutlinedTextField(
                        value = password,
                        onValueChange = { password = it },
                        label = { Text("密码") },
                        singleLine = true,
                        visualTransformation = PasswordVisualTransformation(),
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            },
            confirmButton = {
                TextButton(
                    onClick = {
                        session = SessionTarget(peer, password, System.nanoTime())
                        askPassword = null
                    },
                    enabled = password.isNotEmpty(),
                ) { Text("连接") }
            },
            dismissButton = {
                TextButton(onClick = { askPassword = null }) { Text("取消") }
            },
        )
    }

    renameTarget?.let { peer ->
        AlertDialog(
            onDismissRequest = { if (!state.busy) renameTarget = null },
            title = { Text("重命名设备") },
            text = {
                OutlinedTextField(
                    value = renameText,
                    onValueChange = { renameText = it },
                    label = { Text("别名（留空清除）") },
                    singleLine = true,
                    enabled = !state.busy,
                    modifier = Modifier.fillMaxWidth(),
                )
            },
            confirmButton = {
                TextButton(
                    enabled = !state.busy,
                    onClick = {
                        viewModel.renamePeer(peer, renameText)
                        renameTarget = null
                    },
                ) { Text("保存") }
            },
            dismissButton = {
                TextButton(
                    enabled = !state.busy,
                    onClick = { renameTarget = null },
                ) { Text("取消") }
            },
        )
    }

    deletePeerTarget?.let { peer ->
        AlertDialog(
            onDismissRequest = { if (!state.busy) deletePeerTarget = null },
            title = { Text("移除设备") },
            text = {
                Text(
                    "从设备注册表移除「${peer.title}」？该设备的免密凭据也会清除；" +
                        "被控端重新上线后会自动重新注册。",
                )
            },
            confirmButton = {
                TextButton(
                    enabled = !state.busy,
                    onClick = {
                        viewModel.deletePeer(peer)
                        deletePeerTarget = null
                    },
                ) { Text("移除") }
            },
            dismissButton = {
                TextButton(
                    enabled = !state.busy,
                    onClick = { deletePeerTarget = null },
                ) { Text("取消") }
            },
        )
    }

    deleteBookTarget?.let { entry ->
        AlertDialog(
            onDismissRequest = { if (!state.busy) deleteBookTarget = null },
            title = { Text("从地址簿移除") },
            text = {
                Text("确定从地址簿移除「${entry.title}」？不会影响被控端设备。")
            },
            confirmButton = {
                TextButton(
                    enabled = !state.busy,
                    onClick = {
                        viewModel.deleteAddressEntry(entry)
                        deleteBookTarget = null
                    },
                ) { Text("移除") }
            },
            dismissButton = {
                TextButton(
                    enabled = !state.busy,
                    onClick = { deleteBookTarget = null },
                ) { Text("取消") }
            },
        )
    }
}

@Composable
private fun RdeskPeerRow(
    peer: RdeskPeer,
    onClick: () -> Unit,
    onRename: (() -> Unit)? = null,
    onDelete: (() -> Unit)? = null,
) {
    ListItem(
        headlineContent = { Text(peer.title, maxLines = 1, overflow = TextOverflow.Ellipsis) },
        supportingContent = {
            val seen = formatStamp(peer.lastSeen)
            Text(
                buildString {
                    append("ID ").append(peer.id)
                    if (peer.ip.isNotEmpty()) append(" · ").append(peer.ip)
                    if (peer.online && seen.isNotEmpty()) append(" · ").append(seen)
                },
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        },
        trailingContent = {
            Row(
                horizontalArrangement = Arrangement.spacedBy(4.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                if (peer.busy) AssistChip(onClick = {}, label = { Text("会话中") })
                Text(
                    if (peer.online) "在线" else "离线",
                    style = MaterialTheme.typography.labelMedium,
                    color = if (peer.online) {
                        MaterialTheme.colorScheme.primary
                    } else {
                        MaterialTheme.colorScheme.outline
                    },
                )
                if (onRename != null || onDelete != null) {
                    var menuOpen by remember { mutableStateOf(false) }
                    Box {
                        IconButton(onClick = { menuOpen = true }) {
                            Icon(Icons.Filled.MoreVert, contentDescription = "操作")
                        }
                        DropdownMenu(
                            expanded = menuOpen,
                            onDismissRequest = { menuOpen = false },
                        ) {
                            onRename?.let { action ->
                                DropdownMenuItem(
                                    text = { Text("重命名") },
                                    onClick = {
                                        menuOpen = false
                                        action()
                                    },
                                )
                            }
                            onDelete?.let { action ->
                                DropdownMenuItem(
                                    text = { Text("移除") },
                                    onClick = {
                                        menuOpen = false
                                        action()
                                    },
                                )
                            }
                        }
                    }
                }
            }
        },
        modifier = Modifier.fillMaxWidth().clickable(onClick = onClick),
    )
}
