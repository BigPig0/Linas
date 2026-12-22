package com.linas.client.ui.backup

import android.Manifest
import android.content.pm.PackageManager
import android.os.Build
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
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
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.ListItem
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Switch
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
import androidx.core.content.ContextCompat
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.linas.client.ui.common.formatStamp
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

@Composable
fun BackupScreen(
    onBack: () -> Unit,
    viewModel: BackupViewModel = viewModel(factory = BackupViewModel.Factory),
) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }
    val scope = rememberCoroutineScope()
    val context = LocalContext.current
    var rootMenu by remember { mutableStateOf(false) }
    var confirmRebuild by remember { mutableStateOf(false) }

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

    // 备份跑在 WorkManager 里，界面停留时轮询本地进度即可看到完成情况
    LaunchedEffect(Unit) {
        while (true) {
            delay(5_000)
            viewModel.refreshStatus()
        }
    }

    fun mediaPermission(): String =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            Manifest.permission.READ_MEDIA_IMAGES
        } else {
            Manifest.permission.READ_EXTERNAL_STORAGE
        }

    fun granted(): Boolean =
        ContextCompat.checkSelfPermission(context, mediaPermission()) ==
            PackageManager.PERMISSION_GRANTED

    val permissionLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.RequestPermission()
    ) { ok ->
        if (ok) {
            viewModel.setEnabled(true)
        } else {
            scope.launch { snackbar.showSnackbar("未授予相册权限，无法自动备份") }
        }
    }

    fun toggle(enabled: Boolean) {
        if (!enabled) {
            viewModel.setEnabled(false)
            return
        }
        if (granted()) viewModel.setEnabled(true) else permissionLauncher.launch(mediaPermission())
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
                Text("照片备份", style = MaterialTheme.typography.titleMedium)
            }

            if (state.loadingRoots) {
                LinearProgressIndicator(Modifier.fillMaxWidth())
            }

            Column(Modifier.weight(1f).verticalScroll(rememberScrollState())) {
                ListItem(
                    headlineContent = { Text("自动备份") },
                    supportingContent = {
                        Text("新照片自动上传；首次开启会按时间顺序补传相册里尚未上传的照片")
                    },
                    trailingContent = {
                        Switch(checked = state.enabled, onCheckedChange = ::toggle)
                    },
                )
                HorizontalDivider()

                Box {
                    ListItem(
                        headlineContent = { Text("目标位置") },
                        supportingContent = {
                            val label = state.roots.firstOrNull { it.key == state.rootKey }?.label
                            Text(
                                label ?: if (state.roots.isEmpty()) "没有可写入的网盘或共享" else "未选择",
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        },
                        modifier = Modifier
                            .fillMaxWidth()
                            .clickable(enabled = state.roots.isNotEmpty()) { rootMenu = true },
                    )
                    DropdownMenu(expanded = rootMenu, onDismissRequest = { rootMenu = false }) {
                        state.roots.forEach { root ->
                            DropdownMenuItem(
                                text = { Text(root.label) },
                                onClick = {
                                    rootMenu = false
                                    viewModel.setRoot(root.key)
                                },
                            )
                        }
                    }
                }
                HorizontalDivider()

                Column(Modifier.padding(horizontal = 16.dp, vertical = 8.dp)) {
                    OutlinedTextField(
                        value = state.destPath,
                        onValueChange = viewModel::setDestPath,
                        label = { Text("保存到（相对路径）") },
                        supportingText = { Text("照片会按「年-月」再分子目录") },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
                HorizontalDivider()

                ListItem(
                    headlineContent = { Text("仅 Wi-Fi 上传") },
                    supportingContent = { Text("移动网络下等待 Wi-Fi 再传") },
                    trailingContent = {
                        Switch(checked = state.wifiOnly, onCheckedChange = viewModel::setWifiOnly)
                    },
                )
                HorizontalDivider()

                ListItem(
                    headlineContent = { Text("仅充电时上传") },
                    supportingContent = { Text("未接电源时等待充电再传") },
                    trailingContent = {
                        Switch(
                            checked = state.chargingOnly,
                            onCheckedChange = viewModel::setChargingOnly,
                        )
                    },
                )
                HorizontalDivider()

                Row(
                    modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 12.dp),
                    horizontalArrangement = Arrangement.spacedBy(12.dp),
                ) {
                    OutlinedButton(
                        onClick = viewModel::backupNow,
                        enabled = state.enabled,
                        modifier = Modifier.weight(1f),
                    ) { Text("立即备份") }
                    OutlinedButton(
                        onClick = { confirmRebuild = true },
                        enabled = state.enabled,
                        modifier = Modifier.weight(1f),
                    ) { Text("重新备份全部") }
                }

                Column(Modifier.padding(horizontal = 16.dp, vertical = 8.dp)) {
                    Text("状态", style = MaterialTheme.typography.labelMedium, color = MaterialTheme.colorScheme.outline)
                    Spacer(Modifier.height(4.dp))
                    Text(
                        "已上传 ${state.uploadedCount} 张",
                        style = MaterialTheme.typography.bodyMedium,
                    )
                    val lastRun = formatStamp(state.lastRunAt)
                    Text(
                        if (lastRun.isEmpty()) "尚未备份过" else "上次备份：$lastRun",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                    if (state.lastError.isNotEmpty()) {
                        Spacer(Modifier.height(4.dp))
                        Text(
                            "最近错误：${state.lastError}",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.error,
                        )
                    }
                }
            }
        }

        SnackbarHost(
            hostState = snackbar,
            modifier = Modifier.align(Alignment.BottomCenter).padding(16.dp),
        )
    }

    if (confirmRebuild) {
        AlertDialog(
            onDismissRequest = { confirmRebuild = false },
            title = { Text("重新备份全部") },
            text = {
                Text("将清空已备份进度，从最早的照片开始重新上传。服务端已有同名文件会被覆盖，可能产生重复流量。")
            },
            confirmButton = {
                TextButton(onClick = {
                    confirmRebuild = false
                    viewModel.rebuildAll()
                }) { Text("重新备份") }
            },
            dismissButton = {
                TextButton(onClick = { confirmRebuild = false }) { Text("取消") }
            },
        )
    }
}
