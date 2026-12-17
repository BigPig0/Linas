package com.linas.client.ui.shares

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.MountShareLink
import com.linas.api.ShareLink
import com.linas.api.ShareTarget
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

data class SharesUiState(
    val loading: Boolean = true,
    val links: List<ShareLink> = emptyList(),
    /** 挂载点分享链接（`/api/mounts/links`；旧服务端没有此接口时为空）。 */
    val mountLinks: List<MountShareLink> = emptyList(),
    /** 当前用户可访问的协议共享（`/api/shares`，只读视图）。 */
    val targets: List<ShareTarget> = emptyList(),
    val error: String? = null,
    val message: String? = null,
)

class SharesViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(SharesUiState())
    val state: StateFlow<SharesUiState> = _state.asStateFlow()

    private val api get() = container.api

    init {
        load()
    }

    fun load() {
        _state.update { it.copy(loading = true, error = null) }
        viewModelScope.launch {
            try {
                val links = api.shareLinks()
                val mounts = runCatching { api.mountShareLinks() }.getOrDefault(emptyList())
                val targets = runCatching { api.shareTargets() }.getOrDefault(emptyList())
                _state.update {
                    it.copy(
                        loading = false,
                        links = links,
                        mountLinks = mounts,
                        targets = targets,
                    )
                }
            } catch (e: Exception) {
                _state.update { it.copy(loading = false, error = e.message ?: "加载失败") }
            }
        }
    }

    fun revoke(link: ShareLink) {
        viewModelScope.launch {
            try {
                api.deleteShareLink(link.id)
                _state.update { it.copy(message = "已撤销分享链接") }
                load()
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "撤销失败") }
            }
        }
    }

    /** 撤销挂载点分享链接。 */
    fun revokeMount(link: MountShareLink) {
        viewModelScope.launch {
            try {
                api.deleteMountShareLink(link.token)
                _state.update { it.copy(message = "已撤销挂载分享链接") }
                load()
            } catch (e: Exception) {
                _state.update { it.copy(error = e.message ?: "撤销失败") }
            }
        }
    }

    fun url(link: ShareLink): String = api.shareUrl(link)

    /** 挂载分享的相对地址是 `/s/m/<token>`，同样拼成完整地址。 */
    fun mountUrl(link: MountShareLink): String = api.shareUrl(link.url)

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
                SharesViewModel(app.container)
            }
        }
    }
}
