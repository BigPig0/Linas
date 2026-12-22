package com.linas.client.ui.backup

import android.app.Application
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.FileRoot
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import com.linas.client.backup.BackupPrefs
import com.linas.client.backup.PhotoBackup
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

data class BackupUiState(
    val loadingRoots: Boolean = true,
    val enabled: Boolean = false,
    val rootKey: String = BackupPrefs.DEFAULT_ROOT,
    val destPath: String = BackupPrefs.DEFAULT_DEST,
    val wifiOnly: Boolean = false,
    val chargingOnly: Boolean = false,
    /** 可写的网盘/共享根（本地文件夹根不支持自动备份）。 */
    val roots: List<FileRoot> = emptyList(),
    val uploadedCount: Int = 0,
    val lastRunAt: Long = 0,
    val lastError: String = "",
    val message: String? = null,
    val error: String? = null,
)

/**
 * 照片自动备份设置。所有改动立刻落盘并重新调度 [PhotoBackup]，
 * 这样开关、目标位置、仅 Wi-Fi、仅充电的变更对已排队的工作项马上生效。
 */
class BackupViewModel(
    application: Application,
    private val container: AppContainer,
) : AndroidViewModel(application) {
    private val _state = MutableStateFlow(BackupUiState())
    val state: StateFlow<BackupUiState> = _state.asStateFlow()

    private val prefs get() = container.backup
    private val context get() = getApplication<Application>()

    init {
        load()
    }

    fun load() {
        _state.update {
            it.copy(
                loadingRoots = true,
                enabled = prefs.enabled,
                rootKey = prefs.rootKey,
                destPath = prefs.destPath,
                wifiOnly = prefs.wifiOnly,
                chargingOnly = prefs.chargingOnly,
                uploadedCount = prefs.uploadedCount,
                lastRunAt = prefs.lastRunAt,
                lastError = prefs.lastError,
            )
        }
        viewModelScope.launch {
            try {
                val roots = container.api.roots().filter { !it.isMount && it.writable }
                _state.update { it.copy(loadingRoots = false, roots = roots) }
            } catch (e: Exception) {
                _state.update { it.copy(loadingRoots = false, error = e.message ?: "加载位置失败") }
            }
        }
    }

    /** 只刷新本地进度（不请求接口），备份跑完时由界面轮询调用。 */
    fun refreshStatus() {
        _state.update {
            it.copy(
                uploadedCount = prefs.uploadedCount,
                lastRunAt = prefs.lastRunAt,
                lastError = prefs.lastError,
            )
        }
    }

    fun setEnabled(value: Boolean) {
        prefs.enabled = value
        _state.update { it.copy(enabled = value) }
        PhotoBackup.reconcile(context, prefs)
        _state.update {
            it.copy(message = if (value) "已开启照片备份，新照片会自动上传" else "已关闭照片备份")
        }
    }

    fun setRoot(key: String) {
        prefs.rootKey = key
        _state.update { it.copy(rootKey = key) }
        PhotoBackup.reconcile(context, prefs)
    }

    fun setDestPath(path: String) {
        // 输入框逐字保存：空串是允许的（直接放在目标根下）
        prefs.destPath = path
        _state.update { it.copy(destPath = path) }
    }

    fun setWifiOnly(value: Boolean) {
        prefs.wifiOnly = value
        _state.update { it.copy(wifiOnly = value) }
        PhotoBackup.reconcile(context, prefs)
    }

    fun setChargingOnly(value: Boolean) {
        prefs.chargingOnly = value
        _state.update { it.copy(chargingOnly = value) }
        PhotoBackup.reconcile(context, prefs)
    }

    /** 立即跑一次；未开启时提示先开启（开关本身会触发一次）。 */
    fun backupNow() {
        if (!prefs.enabled) {
            _state.update { it.copy(message = "请先开启照片备份") }
            return
        }
        PhotoBackup.enqueueNow(context, prefs)
        _state.update { it.copy(message = "已加入备份队列") }
    }

    /** 清空水位线，下次从最早的媒体开始重新上传（已存在的同名文件会被覆盖）。 */
    fun rebuildAll() {
        prefs.resetWatermark()
        _state.update { it.copy(message = "已重置进度，下次备份将重新扫描全部照片") }
        if (prefs.enabled) PhotoBackup.enqueueNow(context, prefs)
    }

    fun consumeMessage() {
        _state.update { it.copy(message = null) }
    }

    fun consumeError() {
        _state.update { it.copy(error = null) }
    }

    companion object {
        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                BackupViewModel(app, app.container)
            }
        }
    }
}
