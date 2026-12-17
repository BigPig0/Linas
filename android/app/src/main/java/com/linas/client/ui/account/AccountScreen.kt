package com.linas.client.ui.account

import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.KeyboardArrowRight
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.ListItem
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.RadioButton
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import com.linas.client.ui.backup.BackupScreen
import com.linas.client.ui.backup.ServerBackupScreen
import com.linas.client.ui.rdesk.RdeskDevicesScreen
import com.linas.client.ui.shares.SharesScreen
import com.linas.client.ui.theme.AppTheme
import com.linas.client.ui.theme.ThemeMode
import com.linas.client.ui.trash.TrashScreen

@Composable
fun AccountScreen(username: String, role: String, server: String) {
    var page by rememberSaveable { mutableIntStateOf(PAGE_PROFILE) }
    when (page) {
        PAGE_SHARES -> SharesScreen(onBack = { page = PAGE_PROFILE })
        PAGE_BACKUP -> BackupScreen(onBack = { page = PAGE_PROFILE })
        PAGE_RDESK -> RdeskDevicesScreen(onBack = { page = PAGE_PROFILE })
        PAGE_TRASH -> TrashScreen(onBack = { page = PAGE_PROFILE })
        PAGE_PASSWORD -> ChangePasswordScreen(onBack = { page = PAGE_PROFILE })
        PAGE_SESSIONS -> SessionsScreen(onBack = { page = PAGE_PROFILE })
        PAGE_TWO_FACTOR -> TwoFactorScreen(onBack = { page = PAGE_PROFILE })
        PAGE_TOKENS -> ApiTokensScreen(onBack = { page = PAGE_PROFILE })
        PAGE_STORAGE -> StorageScreen(onBack = { page = PAGE_PROFILE })
        PAGE_SERVER_BACKUP -> ServerBackupScreen(onBack = { page = PAGE_PROFILE })
        PAGE_SERVER_INFO -> ServerInfoScreen(onBack = { page = PAGE_PROFILE })
        PAGE_MOUNTS -> MountsScreen(onBack = { page = PAGE_PROFILE })
        else -> Profile(
            username = username,
            role = role,
            server = server,
            onShares = { page = PAGE_SHARES },
            onBackup = { page = PAGE_BACKUP },
            onRdesk = { page = PAGE_RDESK },
            onTrash = { page = PAGE_TRASH },
            onPassword = { page = PAGE_PASSWORD },
            onSessions = { page = PAGE_SESSIONS },
            onTwoFactor = { page = PAGE_TWO_FACTOR },
            onApiTokens = { page = PAGE_TOKENS },
            onStorage = { page = PAGE_STORAGE },
            onServerBackup = { page = PAGE_SERVER_BACKUP },
            onServerInfo = { page = PAGE_SERVER_INFO },
            onMounts = { page = PAGE_MOUNTS },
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
    onPassword: () -> Unit,
    onSessions: () -> Unit,
    onTwoFactor: () -> Unit,
    onApiTokens: () -> Unit,
    onStorage: () -> Unit,
    onServerBackup: () -> Unit,
    onServerInfo: () -> Unit,
    onMounts: () -> Unit,
) {
    var themeOpen by remember { mutableStateOf(false) }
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
            headlineContent = { Text("外观") },
            supportingContent = { Text("主题：${AppTheme.mode.label}") },
            trailingContent = { Icon(Icons.Filled.KeyboardArrowRight, contentDescription = null) },
            modifier = Modifier.fillMaxWidth().clickable { themeOpen = true },
        )
        HorizontalDivider()
        ListItem(
            headlineContent = { Text("照片备份") },
            supportingContent = { Text("自动把新照片上传到网盘") },
            trailingContent = { Icon(Icons.Filled.KeyboardArrowRight, contentDescription = null) },
            modifier = Modifier.fillMaxWidth().clickable(onClick = onBackup),
        )
        HorizontalDivider()
        ListItem(
            headlineContent = { Text("挂载点管理") },
            supportingContent = { Text("管理自己的网盘挂载（WebDAV / FTP / SMB / S3 / 云盘）") },
            trailingContent = { Icon(Icons.Filled.KeyboardArrowRight, contentDescription = null) },
            modifier = Modifier.fillMaxWidth().clickable(onClick = onMounts),
        )
        HorizontalDivider()
        ListItem(
            headlineContent = { Text("服务器备份") },
            supportingContent = { Text("查看备份任务、立即执行/取消、完整校验与历史") },
            trailingContent = { Icon(Icons.Filled.KeyboardArrowRight, contentDescription = null) },
            modifier = Modifier.fillMaxWidth().clickable(onClick = onServerBackup),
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
        ListItem(
            headlineContent = { Text("登录设备") },
            supportingContent = { Text("查看在线会话，下线不认识的设备") },
            trailingContent = { Icon(Icons.Filled.KeyboardArrowRight, contentDescription = null) },
            modifier = Modifier.fillMaxWidth().clickable(onClick = onSessions),
        )
        HorizontalDivider()
        ListItem(
            headlineContent = { Text("两步验证") },
            supportingContent = { Text("启用或关闭 TOTP 动态验证码") },
            trailingContent = { Icon(Icons.Filled.KeyboardArrowRight, contentDescription = null) },
            modifier = Modifier.fillMaxWidth().clickable(onClick = onTwoFactor),
        )
        HorizontalDivider()
        ListItem(
            headlineContent = { Text("修改密码") },
            supportingContent = { Text("修改登录密码（其它设备会被下线）") },
            trailingContent = { Icon(Icons.Filled.KeyboardArrowRight, contentDescription = null) },
            modifier = Modifier.fillMaxWidth().clickable(onClick = onPassword),
        )
        HorizontalDivider()
        ListItem(
            headlineContent = { Text("API 令牌") },
            supportingContent = { Text("创建只读/完全访问令牌给脚本或第三方客户端") },
            trailingContent = { Icon(Icons.Filled.KeyboardArrowRight, contentDescription = null) },
            modifier = Modifier.fillMaxWidth().clickable(onClick = onApiTokens),
        )
        HorizontalDivider()
        ListItem(
            headlineContent = { Text("存储与磁盘") },
            supportingContent = { Text("容量、SMART 健康与 RAID 状态") },
            trailingContent = { Icon(Icons.Filled.KeyboardArrowRight, contentDescription = null) },
            modifier = Modifier.fillMaxWidth().clickable(onClick = onStorage),
        )
        HorizontalDivider()
        ListItem(
            headlineContent = { Text("服务器信息") },
            supportingContent = { Text("运行状态、版本与运行时长") },
            trailingContent = { Icon(Icons.Filled.KeyboardArrowRight, contentDescription = null) },
            modifier = Modifier.fillMaxWidth().clickable(onClick = onServerInfo),
        )
        HorizontalDivider()
    }
    if (themeOpen) {
        ThemeDialog(onDismiss = { themeOpen = false })
    }
}

/** 外观：主题三选一，选中即生效（本地保存，重装前一直有效）。 */
@Composable
private fun ThemeDialog(onDismiss: () -> Unit) {
    val context = LocalContext.current
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("外观") },
        text = {
            Column {
                ThemeMode.entries.forEach { option ->
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .clickable {
                                AppTheme.set(context, option)
                                onDismiss()
                            }
                            .padding(vertical = 4.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        RadioButton(
                            selected = AppTheme.mode == option,
                            onClick = {
                                AppTheme.set(context, option)
                                onDismiss()
                            },
                        )
                        Text(option.label, style = MaterialTheme.typography.bodyMedium)
                    }
                }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("关闭") } },
    )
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
private const val PAGE_PASSWORD = 5
private const val PAGE_SESSIONS = 6
private const val PAGE_TWO_FACTOR = 7
private const val PAGE_TOKENS = 8
private const val PAGE_STORAGE = 9
private const val PAGE_SERVER_BACKUP = 10
private const val PAGE_SERVER_INFO = 11
private const val PAGE_MOUNTS = 12
