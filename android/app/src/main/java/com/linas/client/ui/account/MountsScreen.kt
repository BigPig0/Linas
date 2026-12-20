package com.linas.client.ui.account

import androidx.activity.compose.BackHandler
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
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
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Checkbox
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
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
import androidx.compose.ui.platform.LocalUriHandler
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.input.VisualTransformation
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.linas.api.MountBody
import com.linas.api.MountEntry
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonObject
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import java.util.UUID

private data class MountField(
    val key: String,
    val label: String,
    val def: String = "",
    val password: Boolean = false,
    val checkbox: Boolean = false,
)

private data class MountDriverSpec(
    val id: String,
    val label: String,
    val fields: List<MountField>,
)

/** 与网页端 `MOUNT_DRIVERS` 一致（普通用户不提供 local）。 */
private val MOUNT_DRIVERS = listOf(
    MountDriverSpec(
        "webdav", "WebDAV", listOf(
            MountField("url", "地址（http/https，含路径）", "http://127.0.0.1:8090/dav/public"),
            MountField("username", "用户名"),
            MountField("password", "密码", password = true),
            MountField("root", "子目录（可选）"),
        ),
    ),
    MountDriverSpec(
        "aliyun", "阿里云盘", listOf(
            MountField("refreshToken", "刷新令牌（refresh_token）"),
            MountField("clientId", "应用 client_id"),
            MountField("clientSecret", "应用 client_secret", password = true),
            MountField("redirectUri", "OAuth 回调地址（与开放平台一致）"),
            MountField("renewApi", "令牌刷新服务（无自有应用时用 OpenList）",
                "https://api.oplist.org/alicloud/renewapi"),
            MountField("accessToken", "访问令牌（可选）", password = true),
            MountField("driveId", "资源库 drive_id（可选）"),
            MountField("rootFileId", "根目录 file_id（默认 root）", "root"),
        ),
    ),
    MountDriverSpec(
        "onedrive", "OneDrive", listOf(
            MountField("refreshToken", "刷新令牌（refresh_token）"),
            MountField("clientId", "应用 client_id"),
            MountField("clientSecret", "应用 client_secret", password = true),
            MountField("accessToken", "访问令牌（可选）", password = true),
            MountField("tenant", "租户（默认 common）", "common"),
            MountField("driveId", "驱动器 id（可选，默认个人盘）"),
            MountField("root", "子目录（可选，如 /Linas）"),
        ),
    ),
    MountDriverSpec(
        "google", "Google Drive", listOf(
            MountField("refreshToken", "刷新令牌（refresh_token）"),
            MountField("clientId", "应用 client_id"),
            MountField("clientSecret", "应用 client_secret", password = true),
            MountField("accessToken", "访问令牌（可选）", password = true),
            MountField("rootFolderId", "根目录 id（默认 root）", "root"),
            MountField("driveId", "共享盘 id（可选）"),
        ),
    ),
    MountDriverSpec(
        "baidu", "百度网盘", listOf(
            MountField("clientId", "AppKey（client_id）"),
            MountField("clientSecret", "SecretKey（client_secret）", password = true),
            MountField("refreshToken", "刷新令牌（refresh_token）"),
            MountField("accessToken", "访问令牌（可选）", password = true),
            MountField("rootDir", "挂载根目录（默认 /）", "/"),
        ),
    ),
    MountDriverSpec(
        "sftp", "SFTP", listOf(
            MountField("host", "主机"),
            MountField("port", "端口（默认 22）", "22"),
            MountField("username", "用户名"),
            MountField("password", "密码", password = true),
            MountField("root", "根目录（可选）"),
        ),
    ),
    MountDriverSpec(
        "smb", "SMB", listOf(
            MountField("host", "主机"),
            MountField("port", "端口（默认 445）", "445"),
            MountField("share", "共享名"),
            MountField("username", "用户名"),
            MountField("password", "密码", password = true),
            MountField("domain", "域（可选）"),
            MountField("root", "共享内子目录（可选）"),
        ),
    ),
    MountDriverSpec(
        "s3", "S3 对象存储", listOf(
            MountField("endpoint", "Endpoint（http/https）", "http://127.0.0.1:9000"),
            MountField("region", "Region", "us-east-1"),
            MountField("bucket", "Bucket"),
            MountField("accessKey", "Access Key"),
            MountField("secretKey", "Secret Key", password = true),
            MountField("root", "前缀（可选）"),
            MountField("pathStyle", "使用 Path-Style（MinIO 建议开启）", "true",
                checkbox = true),
        ),
    ),
    MountDriverSpec(
        "123pan", "123pan", listOf(
            MountField("username", "账号（手机号/邮箱）"),
            MountField("password", "密码", password = true),
            MountField("token", "访问令牌（可选，二选一）", password = true),
            MountField("rootParentId", "根目录 fileId（默认 0）", "0"),
        ),
    ),
    MountDriverSpec(
        "quark", "夸克网盘", listOf(
            MountField("appId", "应用 AppID"),
            MountField("signKey", "签名密钥 SignKey", password = true),
            MountField("redirectUri", "OAuth 回调地址（与开放平台一致，可选）"),
            MountField("refreshToken", "刷新令牌（refresh_token）"),
            MountField("deviceId", "设备 ID（公共授权自动填入，可选）"),
            MountField("renewApi", "令牌刷新服务",
                "https://api.oplist.org/quarkyun/renewapi"),
            MountField("accessToken", "访问令牌（可选）", password = true),
            MountField("rootParentId", "根目录 fid（默认 0）", "0"),
        ),
    ),
    MountDriverSpec(
        "115", "115 网盘", listOf(
            MountField("accessToken", "access_token", password = true),
            MountField("refreshToken", "refresh_token（可选，自动续期）", password = true),
            MountField("rootParentId", "根目录 cid（默认 0）", "0"),
        ),
    ),
    MountDriverSpec(
        "ftp", "FTP / FTPS", listOf(
            MountField("host", "主机"),
            MountField("port", "端口", "21"),
            MountField("username", "用户名"),
            MountField("password", "密码", password = true),
            MountField("root", "根目录（可选）"),
            MountField("tls", "使用 FTPS（TLS）", "false", checkbox = true),
        ),
    ),
)

/** 挂载点管理：列出自己的网盘挂载，新增/编辑/删除与连接测试。 */
@Composable
fun MountsScreen(
    onBack: () -> Unit,
    viewModel: MountsViewModel = viewModel(factory = MountsViewModel.Factory),
) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }
    var editOpen by remember { mutableStateOf(false) }
    var editing by remember { mutableStateOf<MountEntry?>(null) }
    var deleteTarget by remember { mutableStateOf<MountEntry?>(null) }

    BackHandler { onBack() }
    LaunchedEffect(state.error, editOpen) {
        state.error?.let {
            if (!editOpen) {
                snackbar.showSnackbar(it)
                viewModel.consumeError()
            }
        }
    }
    LaunchedEffect(state.message) {
        state.message?.let {
            snackbar.showSnackbar(it)
            viewModel.consumeMessage()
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
                    "挂载点管理",
                    style = MaterialTheme.typography.titleMedium,
                    modifier = Modifier.weight(1f),
                )
                TextButton(onClick = {
                    editing = null
                    editOpen = true
                }) { Text("添加") }
                IconButton(onClick = viewModel::load) {
                    Icon(Icons.Filled.Refresh, contentDescription = "刷新")
                }
            }
            if (state.loading) {
                LinearProgressIndicator(Modifier.fillMaxWidth())
            }
            if (state.mounts.isEmpty() && !state.loading) {
                Box(Modifier.weight(1f).fillMaxWidth(), contentAlignment = Alignment.Center) {
                    Text(
                        "暂无挂载点（点右上角「添加」接入自己的网盘）",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                }
            } else {
                LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                    items(state.mounts, key = { it.id }) { mount ->
                        MountRow(
                            mount = mount,
                            busy = state.saving,
                            onTest = { viewModel.testMount(mount) },
                            onEdit = {
                                editing = mount
                                editOpen = true
                            },
                            onDelete = { deleteTarget = mount },
                        )
                        HorizontalDivider()
                    }
                }
            }
        }
        SnackbarHost(snackbar, Modifier.align(Alignment.BottomCenter).padding(16.dp))
    }

    if (editOpen) {
        MountEditDialog(
            mount = editing,
            busy = state.saving,
            error = state.error,
            viewModel = viewModel,
            onDismiss = { if (!state.saving) editOpen = false },
            onSave = { body ->
                viewModel.saveMount(body) { editOpen = false }
            },
        )
    }

    deleteTarget?.let { target ->
        AlertDialog(
            onDismissRequest = { if (!state.saving) deleteTarget = null },
            title = { Text("删除挂载") },
            text = {
                Text(
                    "确定删除「${target.name}」？只移除 Linas 中的挂载配置，不会删除远端文件。",
                )
            },
            confirmButton = {
                TextButton(
                    enabled = !state.saving,
                    onClick = {
                        viewModel.deleteMount(target)
                        deleteTarget = null
                    },
                ) { Text("删除") }
            },
            dismissButton = {
                TextButton(
                    enabled = !state.saving,
                    onClick = { deleteTarget = null },
                ) { Text("取消") }
            },
        )
    }

    state.testingName?.let { name ->
        AlertDialog(
            onDismissRequest = {},
            title = { Text("连接测试") },
            text = {
                Column(Modifier.fillMaxWidth()) {
                    LinearProgressIndicator(Modifier.fillMaxWidth())
                    Spacer(Modifier.height(8.dp))
                    Text("正在测试「$name」的连接…", style = MaterialTheme.typography.bodySmall)
                }
            },
            confirmButton = {},
        )
    }

    state.testResult?.let { outcome ->
        AlertDialog(
            onDismissRequest = viewModel::clearTest,
            title = { Text("连接测试 · ${outcome.name}") },
            text = {
                Column(Modifier.fillMaxWidth()) {
                    Text(
                        if (outcome.result.ok) "连接成功" else "连接失败",
                        style = MaterialTheme.typography.titleSmall,
                        color = if (outcome.result.ok) {
                            MaterialTheme.colorScheme.primary
                        } else {
                            MaterialTheme.colorScheme.error
                        },
                    )
                    if (outcome.result.detail.isNotBlank()) {
                        Spacer(Modifier.height(6.dp))
                        Text(
                            outcome.result.detail,
                            style = MaterialTheme.typography.bodySmall,
                        )
                    }
                }
            },
            confirmButton = {
                TextButton(onClick = viewModel::clearTest) { Text("关闭") }
            },
        )
    }
}

@Composable
private fun MountRow(
    mount: MountEntry,
    busy: Boolean,
    onTest: () -> Unit,
    onEdit: () -> Unit,
    onDelete: () -> Unit,
) {
    Column(
        Modifier.fillMaxWidth().padding(start = 16.dp, end = 8.dp, top = 8.dp, bottom = 4.dp),
    ) {
        Text(
            mount.name,
            style = MaterialTheme.typography.bodyLarge,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
        Text(
            if (mount.driver == "local") {
                "本地文件夹（由管理员配置）"
            } else {
                mountSummary(mount)
            },
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.outline,
            maxLines = 2,
            overflow = TextOverflow.Ellipsis,
        )
        if (mount.driver != "local") {
            Row(
                modifier = Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.End,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                TextButton(onClick = onTest, enabled = !busy) { Text("测试") }
                TextButton(onClick = onEdit, enabled = !busy) { Text("编辑") }
                TextButton(onClick = onDelete, enabled = !busy) { Text("删除") }
            }
        } else {
            Spacer(Modifier.height(8.dp))
        }
    }
}

@Composable
private fun MountEditDialog(
    mount: MountEntry?,
    busy: Boolean,
    error: String?,
    viewModel: MountsViewModel,
    onDismiss: () -> Unit,
    onSave: (MountBody) -> Unit,
) {
    val initialConfig = remember(mount?.id) { parseConfig(mount?.config.orEmpty()) }
    var driver by remember {
        mutableStateOf(
            mount?.driver?.takeIf { it.isNotEmpty() && it != "local" } ?: "webdav"
        )
    }
    var name by remember { mutableStateOf(mount?.name.orEmpty()) }
    var readOnly by remember { mutableStateOf(mount?.readOnly ?: false) }
    var enabled by remember { mutableStateOf(mount?.enabled ?: true) }
    var values by remember { mutableStateOf(initialConfig) }
    var tokenCode by remember { mutableStateOf("") }
    var tokenState by remember { mutableStateOf("") }
    var tokenError by remember { mutableStateOf(false) }
    var tokenBusy by remember { mutableStateOf(false) }
    var agentSession by remember { mutableStateOf("") }
    var agentUrl by remember { mutableStateOf("") }
    var agentState by remember { mutableStateOf("") }
    var agentError by remember { mutableStateOf(false) }
    var agentSuccess by remember { mutableStateOf(false) }
    var agentBusy by remember { mutableStateOf(false) }
    val scope = rememberCoroutineScope()
    val uriHandler = LocalUriHandler.current
    val spec = driverSpec(driver)

    LaunchedEffect(agentSession) {
        val session = agentSession
        var waitMs = 1500L
        while (session.isNotEmpty() && agentSession == session) {
            delay(waitMs)
            try {
                val result = viewModel.pollQuarkAgent(session)
                waitMs = 1500L
                when (result.status) {
                    "ok" -> {
                        val patch = buildMap {
                            put("refreshToken", result.refreshToken)
                            if (result.accessToken.isNotBlank()) {
                                put("accessToken", result.accessToken)
                            }
                            if (result.deviceId.isNotBlank()) {
                                put("deviceId", result.deviceId)
                            }
                            put("appId", "")
                            put("signKey", "")
                            put("redirectUri", "")
                            put("renewApi", "")
                        }
                        values = values + patch
                        agentSession = ""
                        agentUrl = ""
                        agentError = false
                        agentSuccess = true
                        agentState = "授权成功，刷新令牌和设备 ID 已填入；请保存挂载"
                    }
                    "expired" -> {
                        agentSession = ""
                        agentUrl = ""
                        agentError = true
                        agentSuccess = false
                        agentState = "授权已过期，请重新生成链接"
                    }
                    "error" -> {
                        agentSession = ""
                        agentUrl = ""
                        agentError = true
                        agentSuccess = false
                        agentState = "授权失败：" + result.detail.ifEmpty { "未知错误" }
                    }
                    else -> {
                        agentError = false
                        agentSuccess = false
                        agentState = "等待授权…"
                    }
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                waitMs = 2500L
                agentError = true
                agentSuccess = false
                agentState = "状态查询失败，重试中…"
            }
        }
    }

    AlertDialog(
        onDismissRequest = { if (!busy) onDismiss() },
        title = { Text(if (mount == null) "添加挂载" else "编辑挂载") },
        text = {
            Column(
                Modifier
                    .fillMaxWidth()
                    .heightIn(max = 460.dp)
                    .verticalScroll(rememberScrollState()),
            ) {
                OutlinedTextField(
                    value = name,
                    onValueChange = { name = it },
                    label = { Text("名称") },
                    singleLine = true,
                    enabled = !busy,
                    modifier = Modifier.fillMaxWidth(),
                )
                Spacer(Modifier.height(8.dp))
                Text(
                    "驱动",
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.outline,
                )
                Row(
                    modifier = Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    MOUNT_DRIVERS.forEach { item ->
                        FilterChip(
                            selected = driver == item.id,
                            onClick = {
                                if (driver != item.id) {
                                    driver = item.id
                                    values = emptyMap()
                                    tokenCode = ""
                                    tokenState = ""
                                    tokenError = false
                                    agentSession = ""
                                    agentUrl = ""
                                    agentState = ""
                                    agentError = false
                                    agentSuccess = false
                                }
                            },
                            enabled = !busy && !tokenBusy && !agentBusy,
                            label = { Text(item.label) },
                        )
                    }
                }
                Spacer(Modifier.height(4.dp))
                spec.fields.forEach { field ->
                    val raw = values[field.key] ?: field.def
                    if (field.checkbox) {
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clickable(enabled = !busy) {
                                    values = values + (field.key to
                                        if (raw == "true") "false" else "true")
                                }
                                .padding(vertical = 2.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Checkbox(
                                checked = raw == "true",
                                onCheckedChange = { checked ->
                                    values = values + (field.key to
                                        if (checked) "true" else "false")
                                },
                                enabled = !busy,
                            )
                            Spacer(Modifier.width(6.dp))
                            Text(field.label, style = MaterialTheme.typography.bodySmall)
                        }
                    } else {
                        OutlinedTextField(
                            value = raw,
                            onValueChange = { values = values + (field.key to it) },
                            label = { Text(field.label) },
                            singleLine = true,
                            enabled = !busy,
                            visualTransformation = if (field.password) {
                                PasswordVisualTransformation()
                            } else {
                                VisualTransformation.None
                            },
                            modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp),
                        )
                    }
                }
                if (driver == "quark") {
                    Spacer(Modifier.height(6.dp))
                    Text(
                        "公共应用授权（推荐，无需 AppID/SignKey）",
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.outline,
                    )
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        TextButton(
                            enabled = !busy && !tokenBusy && !agentBusy,
                            onClick = {
                                agentBusy = true
                                agentError = false
                                agentSuccess = false
                                agentUrl = ""
                                agentSession = ""
                                agentState = "正在生成授权链接…"
                                scope.launch {
                                    try {
                                        val result = viewModel.startQuarkAgent()
                                        if (result.session.isEmpty() || result.url.isEmpty()) {
                                            throw IllegalStateException("服务未返回授权链接")
                                        }
                                        if (result.deviceId.isNotBlank()) {
                                            values = values + ("deviceId" to result.deviceId)
                                        }
                                        agentSession = result.session
                                        agentUrl = result.url
                                        agentState = "请打开授权页登录并确认…"
                                        if (runCatching { uriHandler.openUri(result.url) }.isFailure) {
                                            agentState = "请点「打开夸克授权页」登录并确认…"
                                        }
                                    } catch (e: CancellationException) {
                                        throw e
                                    } catch (e: Exception) {
                                        agentError = true
                                        agentState = "生成失败：" + (e.message ?: "未知错误")
                                    } finally {
                                        agentBusy = false
                                    }
                                }
                            },
                        ) {
                            Text(if (agentSession.isNotEmpty()) "重新生成授权链接" else "生成授权链接")
                        }
                        if (agentUrl.isNotEmpty()) {
                            TextButton(
                                enabled = !agentBusy,
                                onClick = {
                                    runCatching { uriHandler.openUri(agentUrl) }
                                },
                            ) { Text("打开夸克授权页") }
                        }
                        if (agentBusy || agentSession.isNotEmpty()) {
                            CircularProgressIndicator(
                                modifier = Modifier.size(18.dp),
                                strokeWidth = 2.dp,
                            )
                        }
                    }
                    if (agentState.isNotEmpty()) {
                        Text(
                            agentState,
                            style = MaterialTheme.typography.bodySmall,
                            color = when {
                                agentError -> MaterialTheme.colorScheme.error
                                agentSuccess -> MaterialTheme.colorScheme.primary
                                else -> MaterialTheme.colorScheme.outline
                            },
                        )
                    }
                    Text(
                        "在浏览器登录夸克并确认后自动填入刷新令牌和设备 ID；请保持本页打开。",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                    Spacer(Modifier.height(4.dp))
                }
                if (driver == "aliyun" || driver == "baidu" || driver == "quark") {
                    Spacer(Modifier.height(6.dp))
                    Text(
                        if (driver == "quark") "自有应用：授权码换取令牌（可选）"
                        else "授权码换取令牌（可选）",
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.outline,
                    )
                    OutlinedTextField(
                        value = tokenCode,
                        onValueChange = { tokenCode = it },
                        label = { Text("授权码（code）") },
                        singleLine = true,
                        enabled = !busy && !tokenBusy,
                        modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp),
                    )
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        TextButton(
                            enabled = !busy && !tokenBusy && agentSession.isEmpty() &&
                                tokenCode.isNotBlank(),
                            onClick = {
                                val form = spec.fields.associate { field ->
                                    field.key to (values[field.key] ?: field.def)
                                }
                                tokenBusy = true
                                tokenError = false
                                tokenState = "换取中…"
                                scope.launch {
                                    try {
                                        val result = viewModel.exchangeToken(driver, form, tokenCode)
                                        val patch = buildMap {
                                            put("refreshToken", result.refreshToken)
                                            if (result.accessToken.isNotBlank()) {
                                                put("accessToken", result.accessToken)
                                            }
                                            if (driver == "quark") {
                                                // 自有应用授权：清掉公共授权的设备 ID 与在线刷新地址
                                                put("deviceId", "")
                                                put("renewApi", "")
                                            }
                                        }
                                        values = values + patch
                                        tokenCode = ""
                                        tokenError = false
                                        tokenState = "已获取刷新令牌（已填入上方）"
                                    } catch (e: CancellationException) {
                                        throw e
                                    } catch (e: Exception) {
                                        tokenError = true
                                        tokenState = e.message ?: "换取失败"
                                    } finally {
                                        tokenBusy = false
                                    }
                                }
                            },
                        ) { Text("换取并填入令牌") }
                        if (tokenBusy) {
                            CircularProgressIndicator(
                                modifier = Modifier.size(18.dp),
                                strokeWidth = 2.dp,
                            )
                        }
                    }
                    if (tokenState.isNotEmpty()) {
                        Text(
                            tokenState,
                            style = MaterialTheme.typography.bodySmall,
                            color = when {
                                tokenError -> MaterialTheme.colorScheme.error
                                tokenState == "换取中…" -> MaterialTheme.colorScheme.outline
                                else -> MaterialTheme.colorScheme.primary
                            },
                        )
                    }
                    Spacer(Modifier.height(4.dp))
                }
                Spacer(Modifier.height(4.dp))
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .clickable(enabled = !busy) { readOnly = !readOnly }
                        .padding(vertical = 2.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Checkbox(
                        checked = readOnly,
                        onCheckedChange = { readOnly = it },
                        enabled = !busy,
                    )
                    Spacer(Modifier.width(6.dp))
                    Text("只读挂载", style = MaterialTheme.typography.bodySmall)
                }
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .clickable(enabled = !busy) { enabled = !enabled }
                        .padding(vertical = 2.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Checkbox(
                        checked = enabled,
                        onCheckedChange = { enabled = it },
                        enabled = !busy,
                    )
                    Spacer(Modifier.width(6.dp))
                    Text("启用", style = MaterialTheme.typography.bodySmall)
                }
                error?.let {
                    Spacer(Modifier.height(6.dp))
                    Text(
                        it,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                }
            }
        },
        confirmButton = {
            TextButton(
                enabled = !busy && name.isNotBlank(),
                onClick = {
                    val config = encodeConfig(
                        spec.fields.associate { field ->
                            field.key to (values[field.key] ?: field.def)
                        }
                    )
                    val mountPath = mount?.mountPath?.takeIf { it.isNotEmpty() }
                        ?: ("/m/" + System.currentTimeMillis().toString(36) +
                            UUID.randomUUID().toString().take(4))
                    onSave(
                        MountBody(
                            id = mount?.id ?: 0,
                            name = name.trim(),
                            mountPath = mountPath,
                            driver = driver,
                            config = config,
                            readOnly = if (readOnly) 1 else 0,
                            enabled = if (enabled) 1 else 0,
                            sort = mount?.sort ?: 0,
                        )
                    )
                },
            ) { Text("保存") }
        },
        dismissButton = {
            TextButton(enabled = !busy, onClick = onDismiss) { Text("取消") }
        },
    )
}

private fun driverSpec(id: String): MountDriverSpec =
    MOUNT_DRIVERS.firstOrNull { it.id == id } ?: MOUNT_DRIVERS.first()

private fun driverLabel(id: String): String = when (id) {
    "local" -> "本地文件夹"
    else -> MOUNT_DRIVERS.firstOrNull { it.id == id }?.label ?: id
}

private fun parseConfig(raw: String): Map<String, String> {
    if (raw.isBlank()) return emptyMap()
    val obj = runCatching { Json.parseToJsonElement(raw) as? JsonObject }.getOrNull()
        ?: return emptyMap()
    return obj.mapValues { (_, element) ->
        if (element is JsonNull) "" else (element as? JsonPrimitive)?.content.orEmpty()
    }
}

private fun encodeConfig(values: Map<String, String>): String {
    val obj = buildJsonObject {
        values.forEach { (key, value) -> put(key, JsonPrimitive(value)) }
    }
    return obj.toString()
}

private fun mountSummary(mount: MountEntry): String {
    val cfg = parseConfig(mount.config)
    val parts = buildList {
        val flags = buildList {
            if (!mount.enabled) add("已停用")
            if (mount.readOnly) add("只读")
        }
        add(driverLabel(mount.driver) + if (flags.isEmpty()) "" else " · " + flags.joinToString(" · "))
        val target = cfg["url"]?.takeIf { it.isNotBlank() }
            ?: cfg["endpoint"]?.takeIf { it.isNotBlank() }
            ?: cfg["host"]?.takeIf { it.isNotBlank() }?.let { host ->
                val port = cfg["port"]?.takeIf { it.isNotBlank() }?.let { ":$it" }.orEmpty()
                val share = cfg["share"]?.takeIf { it.isNotBlank() }?.let { "/$it" }.orEmpty()
                host + port + share
            }
            ?: cfg["username"]?.takeIf { it.isNotBlank() }?.let { "账号 $it" }
        if (!target.isNullOrBlank()) add(target)
    }
    return parts.joinToString(" · ")
}
