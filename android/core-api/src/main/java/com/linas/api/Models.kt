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
