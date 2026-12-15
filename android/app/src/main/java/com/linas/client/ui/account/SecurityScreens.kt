package com.linas.client.ui.account

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.linas.api.ApiTokenInfo
import com.linas.api.SessionInfo
import com.linas.client.ui.common.formatStamp

/** 修改密码：`POST /api/password {oldPassword,newPassword}`。 */
@Composable
fun ChangePasswordScreen(
    onBack: () -> Unit,
    viewModel: SecurityViewModel = viewModel(factory = SecurityViewModel.Factory),
) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }
    var oldPassword by remember { mutableStateOf("") }
    var newPassword by remember { mutableStateOf("") }
    var confirm by remember { mutableStateOf("") }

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

    val mismatch = confirm.isNotEmpty() && newPassword != confirm
    val canSubmit = !state.busy && oldPassword.isNotEmpty() &&
        newPassword.isNotEmpty() && newPassword == confirm

    Box(Modifier.fillMaxSize()) {
        Column(Modifier.fillMaxSize()) {
            PageHeader("修改密码", onBack)
            Column(Modifier.padding(20.dp)) {
                PasswordField(oldPassword, { oldPassword = it }, "原密码")
                Spacer(Modifier.height(12.dp))
                PasswordField(newPassword, { newPassword = it }, "新密码")
                Spacer(Modifier.height(12.dp))
                PasswordField(confirm, { confirm = it }, "确认新密码", isError = mismatch)
                if (mismatch) {
                    Spacer(Modifier.height(4.dp))
                    Text(
                        "两次输入的新密码不一致",
                        color = MaterialTheme.colorScheme.error,
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
                Spacer(Modifier.height(16.dp))
                Text(
                    "修改成功后，该账号在其它设备上的登录会话会被下线（当前设备保留）。",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
                Spacer(Modifier.height(20.dp))
                Button(
                    onClick = { viewModel.changePassword(oldPassword, newPassword) },
                    enabled = canSubmit,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    if (state.busy) {
                        CircularProgressIndicator(Modifier.size(18.dp), strokeWidth = 2.dp)
                    } else {
                        Text("修改密码")
                    }
                }
            }
        }
        SnackbarHost(snackbar, Modifier.align(Alignment.BottomCenter).padding(16.dp))
    }
}

/** 登录设备：`GET /api/sessions`、`DELETE /api/sessions?id=`。 */
@Composable
fun SessionsScreen(
    onBack: () -> Unit,
    viewModel: SecurityViewModel = viewModel(factory = SecurityViewModel.Factory),
) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }

    BackHandler { onBack() }
    LaunchedEffect(Unit) { viewModel.loadSessions() }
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
            PageHeader("登录设备", onBack, onRefresh = viewModel::loadSessions)
            if (state.loadingSessions) {
                LinearProgressIndicator(Modifier.fillMaxWidth())
            }
            if (state.sessions.isEmpty() && !state.loadingSessions) {
                Box(
                    Modifier.weight(1f).fillMaxWidth(),
                    contentAlignment = Alignment.Center,
                ) {
                    Text("暂无在线会话", color = MaterialTheme.colorScheme.outline)
                }
            } else {
                LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                    items(state.sessions, key = { it.id }) { session ->
                        SessionRow(session, onKick = { viewModel.kickSession(session) })
                        HorizontalDivider()
                    }
                }
            }
        }
        SnackbarHost(snackbar, Modifier.align(Alignment.BottomCenter).padding(16.dp))
    }
}

@Composable
private fun SessionRow(session: SessionInfo, onKick: () -> Unit) {
    Row(
        modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Column(Modifier.weight(1f)) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Text(
                    session.ip.ifEmpty { "未知地址" },
                    style = MaterialTheme.typography.bodyLarge,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                if (session.current) {
                    Spacer(Modifier.width(8.dp))
                    Text(
                        "当前设备",
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.primary,
                    )
                }
            }
            val who = buildList {
                if (session.user.isNotEmpty()) add(session.user)
                if (session.role.isNotEmpty()) add(session.role)
            }.joinToString(" · ")
            if (who.isNotEmpty()) {
                Text(
                    who,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
            }
            val times = buildList {
                formatStamp(session.createdAt).takeIf { it.isNotEmpty() }?.let { add("登录 $it") }
                formatStamp(session.lastSeenAt).takeIf { it.isNotEmpty() }?.let { add("最近 $it") }
                formatStamp(session.expiresAt).takeIf { it.isNotEmpty() }?.let { add("到期 $it") }
            }.joinToString(" · ")
            if (times.isNotEmpty()) {
                Text(
                    times,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
        if (!session.current) {
            TextButton(onClick = onKick) { Text("下线") }
        }
    }
}

/** 两步验证：状态 / 启用（展示密钥 + 验证码 + 恢复码）/ 关闭（密码 + 验证码）。 */
@Composable
fun TwoFactorScreen(
    onBack: () -> Unit,
    viewModel: SecurityViewModel = viewModel(factory = SecurityViewModel.Factory),
) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }
    val context = LocalContext.current
    var code by remember { mutableStateOf("") }
    var password by remember { mutableStateOf("") }
    var disableCode by remember { mutableStateOf("") }

    BackHandler { onBack() }
    LaunchedEffect(Unit) { viewModel.loadTwoFactor() }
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
            PageHeader("两步验证", onBack, onRefresh = viewModel::loadTwoFactor)
            if (state.loadingTwoFactor) {
                LinearProgressIndicator(Modifier.fillMaxWidth())
            }
            Column(
                Modifier
                    .weight(1f)
                    .verticalScroll(rememberScrollState())
                    .padding(20.dp),
            ) {
                when {
                    state.recoveryCodes.isNotEmpty() -> {
                        Text("恢复码（只显示一次）", style = MaterialTheme.typography.titleMedium)
                        Spacer(Modifier.height(8.dp))
                        Text(
                            "请抄下或复制保存；手机丢失时可用恢复码登录。",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.outline,
                        )
                        Spacer(Modifier.height(12.dp))
                        Surface(
                            color = MaterialTheme.colorScheme.surfaceVariant,
                            shape = RoundedCornerShape(8.dp),
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Column(Modifier.padding(12.dp)) {
                                state.recoveryCodes.forEach { line ->
                                    SelectionContainer {
                                        Text(
                                            line,
                                            fontFamily = FontFamily.Monospace,
                                            style = MaterialTheme.typography.bodyMedium,
                                        )
                                    }
                                }
                            }
                        }
                        Spacer(Modifier.height(12.dp))
                        Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            OutlinedButton(onClick = {
                                val clip = context.getSystemService(Context.CLIPBOARD_SERVICE)
                                    as? ClipboardManager
                                clip?.setPrimaryClip(
                                    ClipData.newPlainText(
                                        "linas-recovery",
                                        state.recoveryCodes.joinToString("\n"),
                                    )
                                )
                            }) { Text("复制恢复码") }
                            Button(onClick = viewModel::clearRecoveryCodes) { Text("我已保存") }
                        }
                    }
                    state.twoFactorSetup != null -> {
                        val setup = state.twoFactorSetup!!
                        Text(
                            "用认证器 App（如 Google Authenticator）添加以下密钥：",
                            style = MaterialTheme.typography.bodyMedium,
                        )
                        Spacer(Modifier.height(10.dp))
                        Text(
                            "密钥（Base32）",
                            style = MaterialTheme.typography.labelMedium,
                            color = MaterialTheme.colorScheme.outline,
                        )
                        SelectionContainer {
                            Text(
                                setup.secret,
                                fontFamily = FontFamily.Monospace,
                                style = MaterialTheme.typography.bodyMedium,
                            )
                        }
                        Spacer(Modifier.height(10.dp))
                        Text(
                            "otpauth 链接",
                            style = MaterialTheme.typography.labelMedium,
                            color = MaterialTheme.colorScheme.outline,
                        )
                        SelectionContainer {
                            Text(
                                setup.otpauth,
                                fontFamily = FontFamily.Monospace,
                                style = MaterialTheme.typography.bodySmall,
                            )
                        }
                        Spacer(Modifier.height(16.dp))
                        OutlinedTextField(
                            value = code,
                            onValueChange = { input ->
                                code = input.filter(Char::isDigit).take(6)
                            },
                            label = { Text("6 位验证码") },
                            singleLine = true,
                            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                            modifier = Modifier.fillMaxWidth(),
                        )
                        Spacer(Modifier.height(12.dp))
                        Button(
                            onClick = { viewModel.enableTwoFactor(code) },
                            enabled = !state.loadingTwoFactor && code.length == 6,
                            modifier = Modifier.fillMaxWidth(),
                        ) { Text("启用两步验证") }
                        Spacer(Modifier.height(8.dp))
                        TextButton(
                            onClick = viewModel::cancelTwoFactorSetup,
                            enabled = !state.loadingTwoFactor,
                        ) { Text("取消") }
                    }
                    state.twoFactorEnabled -> {
                        Text("两步验证已启用", style = MaterialTheme.typography.titleMedium)
                        Spacer(Modifier.height(6.dp))
                        Text(
                            "登录时除用户名和密码外，还需要输入认证器生成的 6 位验证码。",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.outline,
                        )
                        Spacer(Modifier.height(20.dp))
                        Text("关闭两步验证", style = MaterialTheme.typography.titleSmall)
                        Spacer(Modifier.height(8.dp))
                        PasswordField(password, { password = it }, "当前密码")
                        Spacer(Modifier.height(10.dp))
                        OutlinedTextField(
                            value = disableCode,
                            onValueChange = { input ->
                                disableCode = input.filter(Char::isDigit).take(6)
                            },
                            label = { Text("当前验证码") },
                            singleLine = true,
                            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                            modifier = Modifier.fillMaxWidth(),
                        )
                        Spacer(Modifier.height(12.dp))
                        OutlinedButton(
                            onClick = { viewModel.disableTwoFactor(password, disableCode) },
                            enabled = !state.loadingTwoFactor && password.isNotEmpty() &&
                                disableCode.length == 6,
                            modifier = Modifier.fillMaxWidth(),
                        ) { Text("关闭两步验证") }
                    }
                    else -> {
                        Text("未启用两步验证", style = MaterialTheme.typography.titleMedium)
                        Spacer(Modifier.height(6.dp))
                        Text(
                            "启用后登录需要额外输入认证器（TOTP）生成的动态验证码。",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.outline,
                        )
                        Spacer(Modifier.height(20.dp))
                        Button(
                            onClick = viewModel::startTwoFactorSetup,
                            enabled = !state.loadingTwoFactor,
                            modifier = Modifier.fillMaxWidth(),
                        ) { Text("开始设置") }
                    }
                }
            }
        }
        SnackbarHost(snackbar, Modifier.align(Alignment.BottomCenter).padding(16.dp))
    }
}

@Composable
private fun PageHeader(title: String, onBack: () -> Unit, onRefresh: (() -> Unit)? = null) {
    Row(
        modifier = Modifier.fillMaxWidth().padding(horizontal = 4.dp, vertical = 4.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        IconButton(onClick = onBack) {
            Icon(Icons.Filled.ArrowBack, contentDescription = "返回")
        }
        Text(
            title,
            style = MaterialTheme.typography.titleMedium,
            modifier = Modifier.weight(1f),
        )
        if (onRefresh != null) {
            IconButton(onClick = onRefresh) {
                Icon(Icons.Filled.Refresh, contentDescription = "刷新")
            }
        }
    }
}

@Composable
private fun PasswordField(
    value: String,
    onChange: (String) -> Unit,
    label: String,
    isError: Boolean = false,
) {
    OutlinedTextField(
        value = value,
        onValueChange = onChange,
        label = { Text(label) },
        singleLine = true,
        isError = isError,
        visualTransformation = PasswordVisualTransformation(),
        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Password),
        modifier = Modifier.fillMaxWidth(),
    )
}


private fun scopeLabel(scope: String): String = when (scope) {
    "read" -> "只读"
    "ai" -> "AI 结果读写"
    else -> "完全访问"
}

/** API 令牌：列表 / 创建（完整令牌仅展示一次）/ 撤销。 */
@Composable
fun ApiTokensScreen(
    onBack: () -> Unit,
    viewModel: SecurityViewModel = viewModel(factory = SecurityViewModel.Factory),
) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }
    val context = LocalContext.current
    var creating by remember { mutableStateOf(false) }
    var revokeTarget by remember { mutableStateOf<ApiTokenInfo?>(null) }

    BackHandler { onBack() }
    LaunchedEffect(Unit) { viewModel.loadApiTokens() }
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
            PageHeader("API 令牌", onBack, onRefresh = viewModel::loadApiTokens)
            if (state.loadingTokens) {
                LinearProgressIndicator(Modifier.fillMaxWidth())
            }
            Text(
                "供脚本或第三方客户端访问本服务器；完整令牌只在创建时显示一次。",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
                modifier = Modifier.padding(horizontal = 16.dp, vertical = 4.dp),
            )
            Button(
                onClick = { creating = true },
                enabled = !state.loadingTokens,
                modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 6.dp),
            ) { Text("新建令牌") }
            Spacer(Modifier.height(6.dp))
            if (state.apiTokens.isEmpty() && !state.loadingTokens) {
                Box(
                    Modifier.weight(1f).fillMaxWidth(),
                    contentAlignment = Alignment.Center,
                ) {
                    Text("暂无 API 令牌", color = MaterialTheme.colorScheme.outline)
                }
            } else {
                LazyColumn(Modifier.weight(1f).fillMaxWidth()) {
                    items(state.apiTokens, key = { it.id }) { token ->
                        TokenRow(token, onRevoke = { revokeTarget = token })
                        HorizontalDivider()
                    }
                }
            }
        }
        SnackbarHost(snackbar, Modifier.align(Alignment.BottomCenter).padding(16.dp))
    }

    if (creating) {
        CreateTokenDialog(
            onDismiss = { creating = false },
            onConfirm = { name, scope, expiresSec ->
                creating = false
                viewModel.createApiToken(name, scope, expiresSec)
            },
        )
    }

    state.createdToken?.let { created ->
        AlertDialog(
            onDismissRequest = viewModel::consumeCreatedToken,
            title = { Text("令牌已创建（只显示一次）") },
            text = {
                Column {
                    Text(
                        "请立即复制保存；关闭后无法再次查看完整令牌。",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                    Spacer(Modifier.height(8.dp))
                    SelectionContainer {
                        Text(
                            created.token,
                            fontFamily = FontFamily.Monospace,
                            style = MaterialTheme.typography.bodySmall,
                        )
                    }
                    Spacer(Modifier.height(8.dp))
                    val expiry = if (created.expiresAt > 0) {
                        formatStamp(created.expiresAt) + " 到期"
                    } else {
                        "永久有效"
                    }
                    Text(
                        "权限：${scopeLabel(created.scope)} · 有效期：$expiry",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.outline,
                    )
                }
            },
            confirmButton = {
                TextButton(onClick = {
                    val clip = context.getSystemService(Context.CLIPBOARD_SERVICE)
                        as? ClipboardManager
                    clip?.setPrimaryClip(
                        ClipData.newPlainText("linas-token", created.token)
                    )
                }) { Text("复制令牌") }
            },
            dismissButton = {
                TextButton(onClick = viewModel::consumeCreatedToken) { Text("我已保存") }
            },
        )
    }

    revokeTarget?.let { token ->
        AlertDialog(
            onDismissRequest = { revokeTarget = null },
            title = { Text("撤销 API 令牌") },
            text = { Text("撤销后使用「${token.name}」的脚本/客户端将立即失效。") },
            confirmButton = {
                TextButton(onClick = {
                    revokeTarget = null
                    viewModel.revokeApiToken(token)
                }) { Text("撤销") }
            },
            dismissButton = {
                TextButton(onClick = { revokeTarget = null }) { Text("取消") }
            },
        )
    }
}

@Composable
private fun TokenRow(token: ApiTokenInfo, onRevoke: () -> Unit) {
    Row(
        modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Column(Modifier.weight(1f)) {
            Text(
                token.name.ifEmpty { "未命名令牌" },
                style = MaterialTheme.typography.bodyLarge,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            val head = buildList {
                add("权限：${scopeLabel(token.scope)}")
                if (token.prefix.isNotEmpty()) add("前缀 ${token.prefix}")
                if (token.user.isNotEmpty()) add(token.user)
            }.joinToString(" · ")
            Text(
                head,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
            )
            val times = buildList {
                formatStamp(token.createdAt).takeIf { it.isNotEmpty() }?.let { add("创建 $it") }
                formatStamp(token.lastUsedAt).takeIf { it.isNotEmpty() }?.let { add("最近使用 $it") }
                add(
                    if (token.expiresAt > 0) "到期 ${formatStamp(token.expiresAt)}"
                    else "永久有效"
                )
            }.joinToString(" · ")
            Text(
                times,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.outline,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
            )
        }
        TextButton(onClick = onRevoke) { Text("撤销") }
    }
}

@Composable
private fun CreateTokenDialog(
    onDismiss: () -> Unit,
    onConfirm: (name: String, scope: String, expiresSec: Long) -> Unit,
) {
    var name by remember { mutableStateOf("") }
    var scope by remember { mutableStateOf("read") }
    var expiryIndex by remember { mutableIntStateOf(0) }
    val scopes = listOf("read" to "只读", "full" to "完全访问")
    val expiries = listOf(
        0L to "永久",
        30L * 86400 to "30 天",
        90L * 86400 to "90 天",
        365L * 86400 to "365 天",
    )
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("新建 API 令牌") },
        text = {
            Column {
                OutlinedTextField(
                    value = name,
                    onValueChange = { name = it },
                    label = { Text("名称（如：家里脚本）") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                Spacer(Modifier.height(10.dp))
                Text(
                    "权限",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    scopes.forEach { (key, label) ->
                        FilterChip(
                            selected = scope == key,
                            onClick = { scope = key },
                            label = { Text(label) },
                        )
                    }
                }
                Spacer(Modifier.height(6.dp))
                Text(
                    "有效期",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.outline,
                )
                Row(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    modifier = Modifier.horizontalScroll(rememberScrollState()),
                ) {
                    expiries.forEachIndexed { index, (_, label) ->
                        FilterChip(
                            selected = expiryIndex == index,
                            onClick = { expiryIndex = index },
                            label = { Text(label) },
                        )
                    }
                }
            }
        },
        confirmButton = {
            TextButton(
                onClick = { onConfirm(name, scope, expiries[expiryIndex].first) },
                enabled = name.isNotBlank(),
            ) { Text("创建") }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("取消") }
        },
    )
}
