package com.linas.client.ui.rdesk

import android.app.Application
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.RdeskAddressEntry
import com.linas.api.RdeskPeer
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

data class RdeskDevicesUiState(
    val loading: Boolean = true,
    val busy: Boolean = false,
    val peers: List<RdeskPeer> = emptyList(),
    /** 当前用户同步到服务端的官方地址簿（与设备列表分开展示）。 */
    val addressBook: List<RdeskAddressEntry> = emptyList(),
    /** 已有免密凭据的设备 → 直接连接，不必再输密码。 */
    val savedCredentials: Set<String> = emptySet(),
    val error: String? = null,
)

/**
 * 可远控设备列表：`/api/rdesk/peers`（普通用户只看到归属自己的设备）
 * + `/api/rdesk/credentials`（本用户的免密 hash，决定是否要输密码）。
 */
class RdeskDevicesViewModel(
    application: Application,
    private val container: AppContainer,
) : AndroidViewModel(application) {
    private val _state = MutableStateFlow(RdeskDevicesUiState())
    val state: StateFlow<RdeskDevicesUiState> = _state.asStateFlow()

    init {
        load()
    }

    fun load() {
        _state.update { it.copy(loading = true, error = null) }
        viewModelScope.launch {
            try {
                val peers = container.api.rdeskPeers().peers
                val creds = runCatching { container.api.rdeskCredentials() }.getOrDefault(emptyMap())
                val book = runCatching { container.api.rdeskAddressBook() }.getOrDefault(emptyList())
                _state.update {
                    it.copy(
                        loading = false,
                        peers = peers,
                        addressBook = book,
                        savedCredentials = creds.keys,
                    )
                }
            } catch (e: Exception) {
                _state.update { it.copy(loading = false, error = e.message ?: "加载设备失败") }
            }
        }
    }

    fun consumeError() {
        _state.update { it.copy(error = null) }
    }

    /** 改设备别名（空串清除）；成功后重拉列表刷新展示。 */
    fun renamePeer(peer: RdeskPeer, alias: String) {
        if (_state.value.busy) return
        _state.update { it.copy(busy = true, error = null) }
        viewModelScope.launch {
            try {
                container.api.rdeskSetAlias(peer.id, alias.trim())
                _state.update { it.copy(busy = false) }
                load()
            } catch (e: Exception) {
                _state.update { it.copy(busy = false, error = e.message ?: "重命名失败") }
            }
        }
    }

    /** 从注册表移除自己的设备；成功后重拉列表。 */
    fun deletePeer(peer: RdeskPeer) {
        if (_state.value.busy) return
        _state.update { it.copy(busy = true, error = null) }
        viewModelScope.launch {
            try {
                container.api.rdeskDeletePeer(peer.id)
                _state.update { it.copy(busy = false) }
                load()
            } catch (e: Exception) {
                _state.update { it.copy(busy = false, error = e.message ?: "删除设备失败") }
            }
        }
    }

    /** 从官方地址簿移除设备；成功后重拉列表。 */
    fun deleteAddressEntry(entry: RdeskAddressEntry) {
        if (_state.value.busy) return
        _state.update { it.copy(busy = true, error = null) }
        viewModelScope.launch {
            try {
                container.api.rdeskAddressBookDelete(entry.id)
                _state.update { it.copy(busy = false) }
                load()
            } catch (e: Exception) {
                _state.update { it.copy(busy = false, error = e.message ?: "移除地址簿失败") }
            }
        }
    }

    companion object {
        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                RdeskDevicesViewModel(app, app.container)
            }
        }
    }
}
