package com.linas.client.ui.rdesk

import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.KeyboardArrowDown
import androidx.compose.material.icons.filled.KeyboardArrowUp
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.FilledTonalIconButton
import androidx.compose.material3.FilterChip
import androidx.compose.material3.FilterChipDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.linas.client.rdesk.NativeRdesk

/**
 * 远控会话页：SurfaceView 显示 VP8 解码画面，触摸映射为远端鼠标。
 *
 * 手势：轻点 = 左键单击；拖动 = 按住左键拖动；「右键」开关打开后轻点 = 右键。
 * 滚动用右侧的上下按钮（官方的滚轮语义已从 web 端确认：mask=3，增量在 y 轴）。
 */
@Composable
fun RdeskScreen(viewModel: RdeskViewModel, onBack: () -> Unit) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val snackbar = remember { SnackbarHostState() }
    var keyboard by remember { mutableStateOf(false) }
    var rightClickMode by remember { mutableStateOf(false) }
    var text by remember { mutableStateOf("") }
    val zoom = remember { ViewZoom() }
    val lifecycleOwner = LocalLifecycleOwner.current

    DisposableEffect(lifecycleOwner) {
        val observer = LifecycleEventObserver { _, event ->
            when (event) {
                Lifecycle.Event.ON_RESUME -> viewModel.setClipboardSyncActive(true)
                Lifecycle.Event.ON_PAUSE -> viewModel.setClipboardSyncActive(false)
                else -> {}
            }
        }
        lifecycleOwner.lifecycle.addObserver(observer)
        viewModel.setClipboardSyncActive(
            lifecycleOwner.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED)
        )
        onDispose {
            lifecycleOwner.lifecycle.removeObserver(observer)
            viewModel.setClipboardSyncActive(false)
        }
    }

    BackHandler { onBack() }

    LaunchedEffect(state.message) {
        state.message?.let {
            snackbar.showSnackbar(it)
            viewModel.consumeMessage()
        }
    }

    Box(Modifier.fillMaxSize().background(Color.Black)) {
        Column(Modifier.fillMaxSize()) {
            StatusBar(state = state, onBack = onBack, onSwitchDisplay = viewModel::switchDisplay)

            Box(Modifier.weight(1f).fillMaxWidth(), contentAlignment = Alignment.Center) {
                if (state.failed) {
                    FailedPanel(info = state.info, onRetry = viewModel::reconnect, onBack = onBack)
                } else {
                    VideoArea(
                        state = state,
                        viewModel = viewModel,
                        zoom = zoom,
                        rightClickMode = rightClickMode,
                        onRightClickUsed = { rightClickMode = false },
                    )
                    if (state.connected) {
                        ScrollButtons(
                            onScroll = viewModel::wheel,
                            modifier = Modifier.align(Alignment.CenterEnd).padding(end = 8.dp),
                        )
                    }
                }
            }

            ToolBar(
                rightClickMode = rightClickMode,
                onToggleRightClick = { rightClickMode = !rightClickMode },
                onKey = viewModel::sendKey,
                onKeyboard = { keyboard = true },
                onResetZoom = { zoom.reset() },
                audioEnabled = state.audioEnabled,
                clipboardEnabled = state.clipboardEnabled,
                onToggleAudio = { viewModel.setAudioEnabled(!state.audioEnabled) },
                onToggleClipboard = { viewModel.setClipboardEnabled(!state.clipboardEnabled) },
            )
        }

        SnackbarHost(snackbar, Modifier.align(Alignment.BottomCenter).padding(bottom = 64.dp))
    }

    if (keyboard) {
        AlertDialog(
            onDismissRequest = { keyboard = false },
            title = { Text("发送文本") },
            text = {
                OutlinedTextField(
                    value = text,
                    onValueChange = { text = it },
                    label = { Text("将输入到远端窗口") },
                    modifier = Modifier.fillMaxWidth(),
                )
            },
            confirmButton = {
                TextButton(onClick = {
                    viewModel.sendText(text)
                    text = ""
                    keyboard = false
                }) { Text("发送") }
            },
            dismissButton = {
                TextButton(onClick = { keyboard = false }) { Text("取消") }
            },
        )
    }
}

/** 顶部状态条：返回 + 连接阶段 + 被控端信息 + 多显示器切换。 */
@Composable
private fun StatusBar(state: RdeskUiState, onBack: () -> Unit, onSwitchDisplay: (Int) -> Unit) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .background(Color.Black.copy(alpha = 0.6f))
            .padding(horizontal = 4.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        IconButton(onClick = onBack) {
            Icon(Icons.Filled.ArrowBack, contentDescription = "返回", tint = Color.White)
        }
        Column(Modifier.weight(1f).padding(end = 8.dp)) {
            Text(
                if (state.connected) "已连接" else "连接中…",
                color = Color.White,
                style = MaterialTheme.typography.labelLarge,
            )
            Text(
                state.info,
                color = Color.White.copy(alpha = 0.8f),
                style = MaterialTheme.typography.labelSmall,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
        if (state.connected && state.displays.size > 1) {
            Box {
                var open by remember { mutableStateOf(false) }
                val current = state.displays.getOrNull(state.currentDisplay)
                    ?: state.displays.first()
                TextButton(onClick = { open = true }) {
                    Text(
                        text = current,
                        color = Color.White,
                        style = MaterialTheme.typography.labelMedium,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.widthIn(max = 120.dp),
                    )
                }
                DropdownMenu(expanded = open, onDismissRequest = { open = false }) {
                    state.displays.forEachIndexed { index, label ->
                        DropdownMenuItem(
                            text = {
                                Text(
                                    text = label,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            },
                            onClick = {
                                open = false
                                onSwitchDisplay(index)
                            },
                        )
                    }
                }
            }
        }
        if (state.connecting) {
            CircularProgressIndicator(
                modifier = Modifier.padding(end = 12.dp).size(20.dp),
                color = Color.White,
                strokeWidth = 2.dp,
            )
        }
    }
}

/** 连接失败：原因 + 重试/返回。 */
@Composable
private fun FailedPanel(info: String, onRetry: () -> Unit, onBack: () -> Unit) {
    Column(
        modifier = Modifier.padding(24.dp),
        horizontalAlignment = Alignment.CenterHorizontally,
    ) {
        Text(info, color = Color.White)
        Spacer(Modifier.height(16.dp))
        Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
            OutlinedButton(onClick = onRetry) { Text("重试") }
            OutlinedButton(onClick = onBack) { Text("返回") }
        }
    }
}

/** 右侧滚动按钮：一次一格滚轮。 */
@Composable
private fun ScrollButtons(onScroll: (Int) -> Unit, modifier: Modifier = Modifier) {
    Column(modifier = modifier, verticalArrangement = Arrangement.spacedBy(8.dp)) {
        FilledTonalIconButton(onClick = { onScroll(1) }) {
            Icon(Icons.Filled.KeyboardArrowUp, contentDescription = "向上滚动")
        }
        FilledTonalIconButton(onClick = { onScroll(-1) }) {
            Icon(Icons.Filled.KeyboardArrowDown, contentDescription = "向下滚动")
        }
    }
}

/**
 * 底部工具条：右键开关 + 常用键。按钮较多，横向可滚动（窄屏/横屏都能用全）。
 * 键位编号对应官方 `hbb_ControlKey`。
 */
@Composable
private fun ToolBar(
    rightClickMode: Boolean,
    onToggleRightClick: () -> Unit,
    onKey: (Int) -> Unit,
    onKeyboard: () -> Unit,
    onResetZoom: () -> Unit,
    audioEnabled: Boolean,
    clipboardEnabled: Boolean,
    onToggleAudio: () -> Unit,
    onToggleClipboard: () -> Unit,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .background(Color.Black.copy(alpha = 0.6f))
            .horizontalScroll(rememberScrollState())
            .padding(horizontal = 8.dp, vertical = 4.dp),
        horizontalArrangement = Arrangement.spacedBy(2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        FilterChip(
            selected = rightClickMode,
            onClick = onToggleRightClick,
            label = { Text("右键") },
            colors = FilterChipDefaults.filterChipColors(
                labelColor = Color.White,
                selectedLabelColor = Color.Black,
                selectedContainerColor = Color.White,
            ),
        )
        KeyButton("←") { onKey(NativeRdesk.Key.LEFT_ARROW) }
        KeyButton("↑") { onKey(NativeRdesk.Key.UP_ARROW) }
        KeyButton("↓") { onKey(NativeRdesk.Key.DOWN_ARROW) }
        KeyButton("→") { onKey(NativeRdesk.Key.RIGHT_ARROW) }
        KeyButton("Tab") { onKey(NativeRdesk.Key.TAB) }
        KeyButton("Esc") { onKey(NativeRdesk.Key.ESCAPE) }
        KeyButton("Enter") { onKey(NativeRdesk.Key.RETURN) }
        KeyButton("⌫") { onKey(NativeRdesk.Key.BACKSPACE) }
        KeyButton("键盘", onKeyboard)
        KeyButton("1:1", onResetZoom)
        FilterChip(
            selected = audioEnabled,
            onClick = onToggleAudio,
            label = { Text("声音") },
            colors = FilterChipDefaults.filterChipColors(
                labelColor = Color.White,
                selectedLabelColor = Color.Black,
                selectedContainerColor = Color.White,
            ),
        )
        FilterChip(
            selected = clipboardEnabled,
            onClick = onToggleClipboard,
            label = { Text("剪贴板") },
            colors = FilterChipDefaults.filterChipColors(
                labelColor = Color.White,
                selectedLabelColor = Color.Black,
                selectedContainerColor = Color.White,
            ),
        )
    }
}

@Composable
private fun KeyButton(label: String, onClick: () -> Unit) {
    TextButton(
        onClick = onClick,
        contentPadding = PaddingValues(horizontal = 8.dp, vertical = 4.dp),
        colors = ButtonDefaults.textButtonColors(contentColor = Color.White),
    ) { Text(label) }
}

/** 远控画面的本地缩放状态（双指捏合只改本地视图，不影响发给远端的坐标）。 */
private class ViewZoom {
    var scale by mutableFloatStateOf(1f)
    var offset by mutableStateOf(Offset.Zero)

    fun reset() {
        scale = 1f
        offset = Offset.Zero
    }
}

/** 最大本地放大倍数；1 = 画面适配屏幕。 */
private const val MAX_ZOOM = 8f

@Composable
private fun VideoArea(
    state: RdeskUiState,
    viewModel: RdeskViewModel,
    zoom: ViewZoom,
    rightClickMode: Boolean,
    onRightClickUsed: () -> Unit,
) {
    BoxWithConstraints(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
        val ratio = if (state.videoHeight > 0) {
            state.videoWidth.toFloat() / state.videoHeight
        } else {
            16f / 9f
        }
        val widthLimited = maxWidth.value / maxHeight.value >= ratio
        val shape = if (widthLimited) {
            Modifier.fillMaxHeight().aspectRatio(ratio)
        } else {
            Modifier.fillMaxWidth().aspectRatio(ratio)
        }

        AndroidView(
            factory = { context ->
                SurfaceView(context).apply {
                    holder.addCallback(object : SurfaceHolder.Callback {
                        override fun surfaceCreated(holder: SurfaceHolder) {
                            viewModel.attachSurface(holder.surface)
                        }

                        override fun surfaceChanged(
                            holder: SurfaceHolder,
                            format: Int,
                            width: Int,
                            height: Int,
                        ) {
                            viewModel.attachSurface(holder.surface)
                        }

                        override fun surfaceDestroyed(holder: SurfaceHolder) {
                            viewModel.detachSurface()
                        }
                    })
                }
            },
            modifier = shape
                .graphicsLayer {
                    scaleX = zoom.scale
                    scaleY = zoom.scale
                    translationX = zoom.offset.x
                    translationY = zoom.offset.y
                }
                .pointerInput(rightClickMode) {
                    awaitEachGesture {
                        val down = awaitFirstDown(requireUnconsumed = false)
                        var moved = false        // 超过 touchSlop（准备拖动）
                        var dragging = false     // 已向远端发送按下
                        var pinch = false        // 进入过双指缩放
                        var lastPosition = down.position

                        // 双指缩放只改 graphicsLayer：命中测试会把触点换算回
                        // 未缩放的本地坐标，所以鼠标映射保持 x/宽 即可
                        fun normX(x: Float): Float = (x / size.width).coerceIn(0f, 1f)

                        fun normY(y: Float): Float = (y / size.height).coerceIn(0f, 1f)

                        while (true) {
                            val event = awaitPointerEvent()
                            val pressed = event.changes.filter { it.pressed }
                            if (pressed.isEmpty()) {
                                if (!pinch) {
                                    if (dragging) {
                                        viewModel.pointerUp()
                                    } else {
                                        // 短按 = 单击（「右键」开关时为右键）
                                        val nx = normX(lastPosition.x)
                                        val ny = normY(lastPosition.y)
                                        if (rightClickMode) {
                                            viewModel.rightClick(nx, ny)
                                            onRightClickUsed()
                                        } else {
                                            viewModel.tap(nx, ny)
                                        }
                                    }
                                }
                                break
                            }
                            if (pressed.size >= 2) {
                                if (!pinch) {
                                    pinch = true
                                    // 双指接管：先结束可能进行中的远端拖动
                                    if (dragging) viewModel.pointerUp()
                                    dragging = false
                                }
                                val first = pressed[0]
                                val second = pressed[1]
                                val centroid = (first.position + second.position) / 2f
                                val prevCentroid =
                                    (first.previousPosition + second.previousPosition) / 2f
                                val span = (first.position - second.position).getDistance()
                                val prevSpan =
                                    (first.previousPosition - second.previousPosition).getDistance()
                                if (prevSpan > 1f && span > 1f) {
                                    zoomBy(zoom, span / prevSpan, centroid, size)
                                }
                                panBy(zoom, centroid - prevCentroid, size)
                                event.changes.forEach { it.consume() }
                                continue
                            }
                            val change = pressed.first()
                            if (pinch) {
                                // 缩放后剩最后一根手指：只消费，直到全部抬起，避免误发鼠标事件
                                change.consume()
                                continue
                            }
                            val delta = change.position - lastPosition
                            lastPosition = change.position
                            if (!moved && delta.getDistance() > viewConfiguration.touchSlop) {
                                moved = true
                            }
                            if (moved && !dragging) {
                                dragging = true
                                viewModel.pointerDown(normX(change.position.x), normY(change.position.y))
                            }
                            if (dragging) {
                                viewModel.pointerMove(normX(change.position.x), normY(change.position.y))
                            }
                            change.consume()
                        }
                    }
                },
        )
    }
}

/** 以双指中点为中心缩放本地视图；缩回 1 倍时复位平移。 */
private fun zoomBy(zoom: ViewZoom, factor: Float, centroid: Offset, size: IntSize) {
    val newScale = (zoom.scale * factor).coerceIn(1f, MAX_ZOOM)
    if (newScale == zoom.scale) return
    val f = newScale / zoom.scale
    val center = Offset(size.width / 2f, size.height / 2f)
    // 保持中点下的画面位置不动：offset' = (centroid - center) * (1 - f) + offset * f
    zoom.offset = (centroid - center) * (1f - f) + zoom.offset * f
    zoom.scale = newScale
    if (newScale <= 1f) {
        zoom.offset = Offset.Zero
    } else {
        clampPan(zoom, size)
    }
}

private fun panBy(zoom: ViewZoom, delta: Offset, size: IntSize) {
    if (zoom.scale <= 1f) return
    zoom.offset += delta
    clampPan(zoom, size)
}

private fun clampPan(zoom: ViewZoom, size: IntSize) {
    val maxX = (zoom.scale - 1f) * size.width / 2f
    val maxY = (zoom.scale - 1f) * size.height / 2f
    zoom.offset = Offset(
        zoom.offset.x.coerceIn(-maxX, maxX),
        zoom.offset.y.coerceIn(-maxY, maxY),
    )
}
