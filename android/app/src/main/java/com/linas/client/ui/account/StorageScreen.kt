package com.linas.client.ui.account

import androidx.activity.compose.BackHandler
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
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.CircularProgressIndicator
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
import com.linas.api.DiskInfo
import com.linas.api.RaidArray
import com.linas.api.SmartInfo
import com.linas.api.StorageHealth
import com.linas.client.ui.common.formatSize

/** 存储与磁盘：容量、健康摘要（可打开 SMART 明细）与 RAID 只读状态。 */
@Composable
fun StorageScreen(
    onBack: () -> Unit,
    viewModel: StorageViewModel = viewModel(factory = StorageViewModel.Factory),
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
                    "存储与磁盘",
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
            val raid = state.raid
            LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                item(key = "disks-title") {
                    SectionTitle("磁盘容量")
                }
                if (state.disks.isEmpty() && !state.loading) {
                    item(key = "disks-empty") {
                        EmptyHint("未发现磁盘或挂载点")
                    }
                }
                items(state.disks, key = { "disk-" + it.name + "-" + it.mountPoint }) { disk ->
                    DiskRow(
                        disk = disk,
                        health = state.health.firstOrNull { it.device == disk.name },
                        onSmart = { viewModel.loadSmart(disk.name) },
                    )
                    HorizontalDivider()
                }
                item(key = "raid-title") {
                    SectionTitle("RAID 阵列")
                }
                if (raid == null) {
                    if (!state.loading) {
                        item(key = "raid-empty") { EmptyHint("无 RAID 信息") }
                    }
                } else {
                    if (raid.count == 0) {
                        item(key = "raid-none") { EmptyHint("未检测到 RAID 阵列") }
                    }
                    if (raid.note.isNotBlank()) {
                        item(key = "raid-note") {
                            Text(
                                raid.note,
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.outline,
                                modifier = Modifier.fillMaxWidth()
                                    .padding(horizontal = 16.dp, vertical = 4.dp),
                            )
                        }
                    }
                    items(raid.arrays, key = { "raid-" + it.name }) { array ->
                        RaidRow(array)
                        HorizontalDivider()
                    }
                }
            }
        }
        SnackbarHost(snackbar, Modifier.align(Alignment.BottomCenter).padding(16.dp))
    }

    val smart = state.smart
    if (smart != null || state.smartLoading || state.smartError != null) {
        SmartDialog(
            smart = smart,
            loading = state.smartLoading,
            error = state.smartError,
            onDismiss = viewModel::closeSmart,
        )
    }
}

@Composable
private fun SectionTitle(title: String) {
    Text(
        title,
        style = MaterialTheme.typography.labelLarge,
        color = MaterialTheme.colorScheme.primary,
        modifier = Modifier.fillMaxWidth().padding(start = 16.dp, top = 14.dp, bottom = 6.dp),
    )
}

@Composable
private fun EmptyHint(text: String) {
    Text(
        text,
        style = MaterialTheme.typography.bodySmall,
        color = MaterialTheme.colorScheme.outline,
        modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 8.dp),
    )
}

@Composable
private fun DiskRow(disk: DiskInfo, health: StorageHealth?, onSmart: () -> Unit) {
    Column(
        modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 10.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Column(Modifier.weight(1f)) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Text(
                        disk.name.ifEmpty { "未命名设备" },
                        style = MaterialTheme.typography.bodyLarge,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    if (disk.removable) {
                        Spacer(Modifier.width(6.dp))
                        Text(
                            "可移动",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.secondary,
                        )
                    }
                }
                Text(
                    listOf(disk.mountPoint, disk.fsType)
                        .filter { it.isNotBlank() }
                        .joinToString(" · "),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            Column(horizontalAlignment = Alignment.End) {
                Text(
                    "${formatSize(disk.used)} / ${formatSize(disk.total)}",
                    style = MaterialTheme.typography.bodySmall,
                )
                Text(
                    "可用 ${formatSize(disk.free)}",
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.outline,
                )
            }
        }
        Spacer(Modifier.height(6.dp))
        LinearProgressIndicator(
            progress = { disk.usedFraction.coerceIn(0f, 1f) },
            modifier = Modifier.fillMaxWidth(),
        )
        Spacer(Modifier.height(6.dp))
        Row(verticalAlignment = Alignment.CenterVertically) {
            val healthText = when {
                health == null -> "健康状态未知"
                !health.available -> "SMART 不可用"
                health.health.isBlank() -> "SMART 正常"
                health.health.equals("UNKNOWN", ignoreCase = true) -> "SMART 未知"
                else -> "SMART ${health.health}"
            }
            val bad = health != null && health.available &&
                health.health.isNotBlank() &&
                !health.health.equals("PASSED", ignoreCase = true) &&
                !health.health.equals("OK", ignoreCase = true) &&
                !health.health.equals("UNKNOWN", ignoreCase = true)
            val extras = buildList {
                health?.temperature?.let { add("${it}°C") }
                health?.reallocatedSectors?.takeIf { it > 0 }?.let { add("重映射 $it") }
                health?.pendingSectors?.takeIf { it > 0 }?.let { add("待映射 $it") }
            }.joinToString(" · ")
            Text(
                if (extras.isEmpty()) healthText else "$healthText · $extras",
                style = MaterialTheme.typography.bodySmall,
                color = if (bad) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.outline,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            TextButton(onClick = onSmart) { Text("SMART 详情") }
        }
    }
}

@Composable
private fun RaidRow(array: RaidArray) {
    Column(
        modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 10.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Text(
                array.name.ifEmpty { "未命名阵列" },
                style = MaterialTheme.typography.bodyLarge,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            Text(
                array.status.ifEmpty { "UNKNOWN" },
                style = MaterialTheme.typography.labelMedium,
                color = if (array.status.equals("clean", ignoreCase = true) ||
                    array.status.equals("active", ignoreCase = true)
                ) {
                    MaterialTheme.colorScheme.primary
                } else {
                    MaterialTheme.colorScheme.error
                },
            )
        }
        Text(
            listOf(
                array.level.takeIf { it.isNotBlank() }?.let { "级别 $it" }.orEmpty(),
                "设备 ${array.activeDevices}/${array.totalDevices}",
            ).filter { it.isNotBlank() }.joinToString(" · "),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.outline,
        )
        if (array.detail.isNotBlank()) {
            Spacer(Modifier.height(2.dp))
            Text(
                array.detail,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
            )
        }
    }
}

@Composable
private fun SmartDialog(
    smart: SmartInfo?,
    loading: Boolean,
    error: String?,
    onDismiss: () -> Unit,
) {
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("SMART 详情") },
        text = {
            Column(Modifier.fillMaxWidth()) {
                if (loading) {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        CircularProgressIndicator(
                            modifier = Modifier.width(18.dp).height(18.dp),
                            strokeWidth = 2.dp,
                        )
                        Text("正在采样，请稍候…", style = MaterialTheme.typography.bodySmall)
                    }
                }
                if (error != null) {
                    Text(
                        error,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                }
                if (smart != null) {
                    SmartLine("设备", smart.device.ifEmpty { "-" })
                    smart.model.takeIf { it.isNotBlank() }?.let { SmartLine("型号", it) }
                    SmartLine(
                        "可用性",
                        if (smart.available) "可用" else "不可用",
                    )
                    SmartLine(
                        "健康",
                        smart.health.ifEmpty { if (smart.available) "正常" else "未知" },
                    )
                    smart.temperature?.let { SmartLine("温度", "$it°C") }
                    smart.powerOnHours?.let { SmartLine("通电时长", "$it 小时") }
                    smart.reallocatedSectors?.let { SmartLine("重映射扇区", it.toString()) }
                    smart.pendingSectors?.let { SmartLine("待映射扇区", it.toString()) }
                    smart.mediaErrors?.let { SmartLine("介质错误", it.toString()) }
                    if (smart.detail.isNotBlank()) {
                        SmartLine("说明", smart.detail)
                    }
                }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("关闭") } },
    )
}

@Composable
private fun SmartLine(label: String, value: String) {
    Row(Modifier.fillMaxWidth().padding(vertical = 2.dp)) {
        Text(
            label,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.outline,
            modifier = Modifier.width(84.dp),
        )
        Text(
            value,
            style = MaterialTheme.typography.bodySmall,
            modifier = Modifier.weight(1f),
        )
    }
}
