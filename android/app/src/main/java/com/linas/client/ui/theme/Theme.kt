package com.linas.client.ui.theme

import android.content.Context
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.graphics.Color

private val LightColors = lightColorScheme(
    primary = Color(0xFF1B6EF3),
    onPrimary = Color.White,
)

private val DarkColors = darkColorScheme(
    primary = Color(0xFF7FB4FF),
)

enum class ThemeMode(val value: Int, val label: String) {
    SYSTEM(0, "跟随系统"),
    LIGHT(1, "浅色"),
    DARK(2, "深色"),
}

/**
 * 界面主题偏好：本地 SharedPreferences 保存（不上传服务端），
 * [mode] 是 Compose 状态，读取它的界面会随切换自动重组。
 */
object AppTheme {
    private const val PREFS = "linas-ui"
    private const val KEY = "themeMode"
    private var loaded = false

    var mode by mutableStateOf(ThemeMode.SYSTEM)
        private set

    fun load(context: Context) {
        if (loaded) return
        loaded = true
        val value = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getInt(KEY, 0)
        mode = ThemeMode.entries.firstOrNull { it.value == value } ?: ThemeMode.SYSTEM
    }

    fun set(context: Context, next: ThemeMode) {
        mode = next
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putInt(KEY, next.value)
            .apply()
    }

    /** 当前生效的深色开关（跟随系统时读系统设置）。 */
    @Composable
    fun darkTheme(): Boolean = when (mode) {
        ThemeMode.LIGHT -> false
        ThemeMode.DARK -> true
        ThemeMode.SYSTEM -> isSystemInDarkTheme()
    }
}

@Composable
fun LinasTheme(
    darkTheme: Boolean = isSystemInDarkTheme(),
    content: @Composable () -> Unit,
) {
    MaterialTheme(
        colorScheme = if (darkTheme) DarkColors else LightColors,
        content = content,
    )
}
