package com.linas.client.ui.account

import androidx.activity.compose.BackHandler
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.linas.api.MediaConfig
import com.linas.api.ServerHealth
import com.linas.api.SystemInfo
import com.linas.client.ui.common.formatStamp

/** 服务器信息：健康状态（问题/警告/数据库检查）与基本信息（版本/运行时长/地址）。 */
@Composable
fun ServerInfoScreen(
    onBack: () -> Unit,
    viewModel: ServerInfoViewModel = viewModel(factory = ServerInfoViewModel.Factory),
) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }

    BackHandler { onBack() }
    LaunchedEffect(Unit) { viewModel.load() }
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
                    "服务器信息",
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
            Column(
                Modifier
                    .weight(1f)
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState()),
            ) {
                state.health?.let { HealthSection(it) }
                state.system?.let { SystemSection(it) }
                state.media?.let { MediaSection(it) }
                Spacer(Modifier.height(24.dp))
            }
        }
        SnackbarHost(snackbar, Modifier.align(Alignment.BottomCenter).padding(16.dp))
    }
}

@Composable
private fun HealthSection(health: ServerHealth) {
    val ok = health.status.equals("ok", ignoreCase = true)
    Column(Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 8.dp)) {
        Text(
            "运行状态",
            style = MaterialTheme.typography.labelLarge,
            color = MaterialTheme.colorScheme.primary,
        )
        Spacer(Modifier.height(4.dp))
        Text(
            if (ok) "正常" else "降级（degraded）",
            style = MaterialTheme.typography.titleMedium,
            color = if (ok) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.error,
        )
        if (health.issues.isNotEmpty()) {
            Spacer(Modifier.height(4.dp))
            health.issues.forEach { issue ->
                Text(
                    "· $issue",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.error,
                )
            }
        }
        if (health.warnings.isNotEmpty()) {
            Spacer(Modifier.height(4.dp))
            health.warnings.forEach { warning ->
                Text(
                    "· $warning",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.secondary,
                )
            }
        }
        val checked = formatStamp(health.db.checkedAt)
        if (checked.isNotEmpty() || health.db.missingThumbs > 0) {
            Spacer(Modifier.height(6.dp))
            val dbText = buildList {
                if (health.db.quickCheck.isNotBlank()) {
                    add("数据库检查：${health.db.quickCheck}")
                }
                if (checked.isNotEmpty()) add("于 $checked")
                if (health.db.missingThumbs > 0) add("缩略图缺失 ${health.db.missingThumbs}")
            }.joinToString(" · ")
            Text(
                dbText,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
            )
        }
    }
    HorizontalDivider()
}

@Composable
private fun MediaSection(media: MediaConfig) {
    Column(Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 8.dp)) {
        Text(
            "媒体整理",
            style = MaterialTheme.typography.labelLarge,
            color = MaterialTheme.colorScheme.primary,
        )
        Spacer(Modifier.height(4.dp))
        InfoLine("自动整理", if (media.autoOrganize) "已开启" else "未开启")
        if (media.autoOrganize) {
            InfoLine(
                "收件箱共享",
                media.inboxShare.ifBlank { "未映射到共享（管理员需把收件箱目录加入共享）" },
            )
        }
    }
    HorizontalDivider()
}

@Composable
private fun SystemSection(system: SystemInfo) {
    Column(Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 8.dp)) {
        Text(
            "基本信息",
            style = MaterialTheme.typography.labelLarge,
            color = MaterialTheme.colorScheme.primary,
        )
        Spacer(Modifier.height(4.dp))
        InfoLine("应用", listOf(system.app, system.version).filter { it.isNotBlank() }
            .joinToString(" "))
        InfoLine("运行时长", formatUptime(system.uptime))
        InfoLine(
            "地址",
            buildString {
                append(system.scheme.ifBlank { if (system.tls) "https" else "http" })
                append("://")
                append(system.host.ifBlank { "-" })
                if (system.port > 0) append(":").append(system.port)
            },
        )
        InfoLine("TLS", if (system.tls) "已启用" else "未启用")
        InfoLine("要求登录", if (system.authRequired) "是" else "否")
        if (system.user.isNotBlank()) InfoLine("当前用户", system.user)
        if (system.runtime.media > 0) InfoLine("媒体条目", "${system.runtime.media}")
    }
    HorizontalDivider()
}

@Composable
private fun InfoLine(label: String, value: String) {
    if (value.isBlank()) return
    Row(Modifier.fillMaxWidth().padding(vertical = 2.dp)) {
        Text(
            label,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.outline,
            modifier = Modifier.padding(end = 12.dp),
        )
        Text(value, style = MaterialTheme.typography.bodySmall)
    }
}

/** 秒 → `3 天 2 小时 5 分` / `12 分 30 秒`。 */
private fun formatUptime(seconds: Long): String {
    if (seconds <= 0) return "-"
    val days = seconds / 86400
    val hours = (seconds % 86400) / 3600
    val minutes = (seconds % 3600) / 60
    return buildList {
        if (days > 0) add("$days 天")
        if (hours > 0) add("$hours 小时")
        if (minutes > 0 || (days == 0L && hours == 0L)) add("$minutes 分")
    }.joinToString(" ")
}
