package com.linas.client.ui.media

import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import com.linas.api.MediaItem
import com.linas.api.MediaLib
import com.linas.client.AppContainer
import com.linas.client.LinasApp
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

data class MediaUiState(
    val libs: List<MediaLib> = emptyList(),
    val selectedLib: Long? = null,
    val items: List<MediaItem> = emptyList(),
    val total: Long = 0,
    val loading: Boolean = true,
    val loadingMore: Boolean = false,
    /** 非空时显示全屏大图，值为起始下标。 */
    val viewerIndex: Int? = null,
    val message: String? = null,
    val error: String? = null,
)

class MediaViewModel(private val container: AppContainer) : ViewModel() {
    private val _state = MutableStateFlow(MediaUiState())
    val state: StateFlow<MediaUiState> = _state.asStateFlow()

    private val api get() = container.api

    private var nextOffset = 0

    init {
        loadLibraries()
        load(reset = true)
    }

    fun thumbUrl(item: MediaItem): String? = api.thumbUrl(item)

    fun fileUrl(item: MediaItem): String = api.mediaFileUrl(item)

    fun selectLib(id: Long?) {
        if (_state.value.selectedLib == id) return
        _state.update { it.copy(selectedLib = id, items = emptyList(), total = 0) }
        nextOffset = 0
        load(reset = true)
    }

    fun refresh() = load(reset = true)

    fun loadMore() {
        val current = _state.value
        if (current.loading || current.loadingMore) return
        if (current.items.size.toLong() >= current.total) return
        load(reset = false)
    }

    fun openViewer(index: Int) {
        _state.update { it.copy(viewerIndex = index) }
    }

    fun closeViewer() {
        _state.update { it.copy(viewerIndex = null) }
    }

    fun consumeError() {
        _state.update { it.copy(error = null) }
    }

    private fun loadLibraries() {
        viewModelScope.launch {
            runCatching { api.mediaLibs() }.onSuccess { libs ->
                _state.update { it.copy(libs = libs) }
            }
        }
    }

    private fun load(reset: Boolean) {
        val lib = _state.value.selectedLib
        val offset = if (reset) 0 else nextOffset
        _state.update {
            it.copy(loading = reset, loadingMore = !reset, error = null)
        }
        viewModelScope.launch {
            try {
                val page = api.media(offset, PAGE_SIZE, lib)
                nextOffset = offset + page.items.size
                _state.update {
                    if (it.selectedLib != lib) return@update it
                    it.copy(
                        loading = false,
                        loadingMore = false,
                        items = if (reset) page.items else it.items + page.items,
                        total = page.total,
                    )
                }
            } catch (e: Exception) {
                _state.update {
                    it.copy(loading = false, loadingMore = false, error = e.message ?: "相册加载失败")
                }
            }
        }
    }

    companion object {
        private const val PAGE_SIZE = 60

        val Factory = viewModelFactory {
            initializer {
                val app = this[ViewModelProvider.AndroidViewModelFactory.APPLICATION_KEY] as LinasApp
                MediaViewModel(app.container)
            }
        }
    }
}
