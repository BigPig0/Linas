package com.linas.api

import kotlinx.serialization.Serializable

@Serializable
data class LoginRequest(val username: String, val password: String)

@Serializable
data class TwoFactorRequest(val challenge: String, val code: String)

@Serializable
data class LoginResponse(
    val token: String? = null,
    val expiresIn: Long? = null,
    val username: String? = null,
    val role: String? = null,
    val need2fa: Boolean = false,
    val challenge: String? = null,
)

@Serializable
data class Profile(
    val username: String = "",
    val role: String = "",
    val sessionTtl: Long? = null,
)

@Serializable
data class ApiError(val error: String = "")

/** GET /api/files/roots 的元素。mount:<id> 根需走 /api/mounts/* 接口。 */
@Serializable
data class FileRoot(
    val key: String,
    val label: String = "",
    val kind: String = "",
    val writable: Boolean = false,
    val readOnly: Boolean = false,
    val mountId: Long? = null,
) {
    val isMount: Boolean get() = key.startsWith("mount:")
}

@Serializable
data class FileEntry(
    val name: String,
    val isDir: Boolean = false,
    val size: Long = 0,
    val mtime: Long = 0,
)

@Serializable
data class FileListing(
    val path: String = "",
    val writable: Boolean = false,
    val total: Int = 0,
    val entries: List<FileEntry> = emptyList(),
)

@Serializable
data class MountListing(
    val mount: Int = 0,
    val name: String = "",
    val readOnly: Boolean = false,
    val entries: List<FileEntry> = emptyList(),
)

/** 统一后的目录结果：files 与 mounts 两套接口归一。 */
data class DirListing(
    val path: String = "",
    val writable: Boolean = false,
    val entries: List<FileEntry> = emptyList(),
)

/** 以 / 分隔的相对路径工具；根目录用空串表示。 */
object FsPaths {
    fun child(dir: String, name: String): String {
        val base = dir.trim('/')
        return if (base.isEmpty()) name else "$base/$name"
    }

    fun parent(path: String): String {
        val clean = path.trim('/')
        val slash = clean.lastIndexOf('/')
        return if (slash <= 0) "" else clean.substring(0, slash)
    }

    fun display(path: String): String = if (path.isEmpty()) "/" else "/$path"
}

@Serializable
internal data class MountRef(val mount: Int, val path: String)

@Serializable
internal data class MountRename(val mount: Int, val path: String, val newName: String)

@Serializable
internal data class RenameBody(val newName: String)

// ---------- 相册 ----------

/** `GET /api/media?kind=image` 的元素（`thumb` 是服务端缩略图的绝对路径）。 */
@Serializable
data class MediaItem(
    val path: String = "",
    val name: String = "",
    val format: String = "",
    val kind: String = "",
    val size: Long = 0,
    val mtime: Long = 0,
    val taken: Long = 0,
    val duration: Long = 0,
    val thumb: String? = null,
    val favorite: Boolean = false,
)

@Serializable
data class MediaLib(
    val id: Long = 0,
    val name: String = "",
    val kind: String = "",
    val count: Long = 0,
)

/** 媒体分页：总数来自响应头 `X-Total-Count`。 */
data class MediaPage(val items: List<MediaItem>, val total: Long)

// ---------- 影视 / 音乐 ----------

@Serializable
data class VideoPage(val total: Long = 0, val items: List<VideoItem> = emptyList())

@Serializable
data class VideoItem(
    val id: Long = 0,
    val kind: String = "",
    val title: String = "",
    val seriesName: String? = null,
    val season: Int = 0,
    val episode: Int = 0,
    val episodeLabel: String? = null,
    val year: Int = 0,
    val plot: String? = null,
    val genres: String? = null,
    val rating: Double = 0.0,
    val hasPoster: Boolean = false,
    val durationMs: Long = 0,
    val size: Long = 0,
    val addedAt: Long = 0,
    /** 音乐独有字段。 */
    val artist: String? = null,
    val album: String? = null,
    val trackNo: Int = 0,
    /** 服务端附带的播放进度（无记录时缺省）。 */
    val positionMs: Long? = null,
    val watched: Boolean = false,
    /** 相对路径，如 `/api/videos/stream?id=12`。 */
    val streamUrl: String = "",
)

@Serializable
internal data class ProgressBody(
    val id: Long,
    val kind: String,
    val positionMs: Long,
    val durationMs: Long,
)
