package com.linas.client.ui.account

import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.KeyboardArrowRight
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.ListItem
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import com.linas.client.ui.backup.BackupScreen
import com.linas.client.ui.rdesk.RdeskDevicesScreen
import com.linas.client.ui.shares.SharesScreen
import com.linas.client.ui.trash.TrashScreen

@Composable
fun AccountScreen(username: String, role: String, server: String) {
    var page by rememberSaveable { mutableIntStateOf(PAGE_PROFILE) }
    when (page) {
        PAGE_SHARES -> SharesScreen(onBack = { page = PAGE_PROFILE })
        PAGE_BACKUP -> BackupScreen(onBack = { page = PAGE_PROFILE })
        PAGE_RDESK -> RdeskDevicesScreen(onBack = { page = PAGE_PROFILE })
        PAGE_TRASH -> TrashScreen(onBack = { page = PAGE_PROFILE })
        else -> Profile(
            username = username,
            role = role,
            server = server,
            onShares = { page = PAGE_SHARES },
            onBackup = { page = PAGE_BACKUP },
            onRdesk = { page = PAGE_RDESK },
            onTrash = { page = PAGE_TRASH },
        )
    }
}

@Composable
private fun Profile(
    username: String,
    role: String,
    server: String,
    onShares: () -> Unit,
    onBackup: () -> Unit,
    onRdesk: () -> Unit,
    onTrash: () -> Unit,
) {
    Column(Modifier.fillMaxSize()) {
        Column(Modifier.padding(24.dp)) {
            Text(
                username.ifEmpty { "未登录" },
                style = MaterialTheme.typography.headlineSmall,
            )
            Spacer(Modifier.height(8.dp))
            LabeledValue("角色", role.ifEmpty { "-" })
            LabeledValue("服务器", server)
        }
        HorizontalDivider()
        ListItem(
            headlineContent = { Text("照片备份") },
            supportingContent = { Text("自动把新照片上传到网盘") },
            trailingContent = { Icon(Icons.Filled.KeyboardArrowRight, contentDescription = null) },
            modifier = Modifier.fillMaxWidth().clickable(onClick = onBackup),
        )
        HorizontalDivider()
        ListItem(
            headlineContent = { Text("远程桌面") },
            supportingContent = { Text("连接本服务器中登记的电脑（RustDesk 设备）") },
            trailingContent = { Icon(Icons.Filled.KeyboardArrowRight, contentDescription = null) },
            modifier = Modifier.fillMaxWidth().clickable(onClick = onRdesk),
        )
        HorizontalDivider()
        ListItem(
            headlineContent = { Text("分享链接") },
            supportingContent = { Text("管理我创建的外链（复制、撤销）") },
            trailingContent = { Icon(Icons.Filled.KeyboardArrowRight, contentDescription = null) },
            modifier = Modifier.fillMaxWidth().clickable(onClick = onShares),
        )
        HorizontalDivider()
        ListItem(
            headlineContent = { Text("回收站") },
            supportingContent = { Text("还原或清理已删除的文件（网盘与共享）") },
            trailingContent = { Icon(Icons.Filled.KeyboardArrowRight, contentDescription = null) },
            modifier = Modifier.fillMaxWidth().clickable(onClick = onTrash),
        )
        HorizontalDivider()
    }
}

@Composable
private fun LabeledValue(label: String, value: String) {
    Spacer(Modifier.height(4.dp))
    Text(label, style = MaterialTheme.typography.labelMedium, color = MaterialTheme.colorScheme.outline)
    Text(value, style = MaterialTheme.typography.bodyMedium)
}

private const val PAGE_PROFILE = 0
private const val PAGE_SHARES = 1
private const val PAGE_BACKUP = 2
private const val PAGE_RDESK = 3
private const val PAGE_TRASH = 4
