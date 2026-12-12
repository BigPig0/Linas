package com.linas.api

import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import okhttp3.MediaType
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.RequestBody
import okhttp3.RequestBody.Companion.toRequestBody
import okio.BufferedSink
import java.io.InputStream
import java.net.URLEncoder

/**
 * Linas REST API 客户端（普通用户视角），对齐 `doc/api.md`。
 *
 * 两类根路径的接口不同，这里统一成 [FileRoot] 语义：
 * - `@private` 等网盘/共享根 → `/api/files*`
 * - `mount:<id>` 本地文件夹根 → `/api/mounts/*`
 */
class LinasApi(
    val http: HttpEngine = HttpEngine(),
    private val json: Json = Json {
        ignoreUnknownKeys = true
        encodeDefaults = true
    },
) {
    fun configure(baseUrl: String, token: String?) {
        http.baseUrl = baseUrl
        http.token = token.orEmpty()
    }

    // ---------- 认证 ----------

    suspend fun login(username: String, password: String): LoginResponse = io {
        val body = json.encodeToString(LoginRequest(username, password)).toRequestBody(JSON_MEDIA)
        json.decodeFromString(http.execute(http.buildRequest("/api/login", "POST", body)))
    }

    suspend fun login2fa(challenge: String, code: String): LoginResponse = io {
        val body = json.encodeToString(TwoFactorRequest(challenge, code)).toRequestBody(JSON_MEDIA)
        json.decodeFromString(http.execute(http.buildRequest("/api/login/2fa", "POST", body)))
    }

    suspend fun profile(): Profile = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/profile")))
    }

    suspend fun logout() {
        io { http.executeIgnoringFailure(http.buildRequest("/api/logout", "POST", EMPTY_JSON)) }
    }

    // ---------- 文件 ----------

    suspend fun roots(): List<FileRoot> = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/files/roots")))
    }

    suspend fun list(root: FileRoot, path: String): DirListing = io {
        if (root.isMount) {
            val body: MountListing = json.decodeFromString(
                http.execute(
                    http.buildRequest("/api/mounts/list?mount=${mountId(root)}&path=${encode(path)}")
                )
            )
            DirListing(path, root.writable && !root.readOnly, body.entries)
        } else {
            val body: FileListing = json.decodeFromString(
                http.execute(
                    http.buildRequest("/api/files?share=${encode(root.key)}&path=${encode(path)}")
                )
            )
            DirListing(body.path, body.writable, body.entries)
        }
    }

    suspend fun mkdir(root: FileRoot, path: String) {
        io {
            if (root.isMount) {
                mountPost("/api/mounts/mkdir", json.encodeToString(MountRef(mountId(root).toInt(), path)))
            } else {
                http.execute(http.buildRequest("/api/files/mkdir?share=${encode(root.key)}&path=${encode(path)}", "POST", EMPTY_JSON))
            }
            Unit
        }
    }

    suspend fun rename(root: FileRoot, path: String, newName: String) {
        io {
            if (root.isMount) {
                mountPost(
                    "/api/mounts/rename",
                    json.encodeToString(MountRename(mountId(root).toInt(), path, newName))
                )
            } else {
                http.execute(
                    http.buildRequest(
                        "/api/files/rename?share=${encode(root.key)}&path=${encode(path)}",
                        "POST",
                        json.encodeToString(RenameBody(newName)).toRequestBody(JSON_MEDIA),
                    )
                )
            }
            Unit
        }
    }

    suspend fun delete(root: FileRoot, path: String) {
        io {
            if (root.isMount) {
                mountPost("/api/mounts/delete", json.encodeToString(MountRef(mountId(root).toInt(), path)))
            } else {
                http.execute(http.buildRequest("/api/files?share=${encode(root.key)}&path=${encode(path)}", "DELETE"))
            }
            Unit
        }
    }

    /**
     * 流式上传。length 必须已知（服务端按声明长度接管请求体）；
     * [open] 在 IO 线程里调用，避免在主线程打开 content://。
     */
    suspend fun upload(root: FileRoot, dir: String, name: String, length: Long, open: () -> InputStream) {
        io {
            val target = FsPaths.child(dir, name)
            val url = if (root.isMount) {
                "/api/mounts/upload?mount=${mountId(root)}&path=${encode(target)}"
            } else {
                "/api/files/upload?share=${encode(root.key)}&path=${encode(target)}"
            }
            http.execute(http.buildRequest(url, "PUT", StreamBody(open(), length)))
            Unit
        }
    }

    /** 绝对 URL，供系统 DownloadManager 使用（令牌放请求头）。 */
    fun downloadUrl(root: FileRoot, path: String): String {
        val query = if (root.isMount) {
            "mount=${mountId(root)}&path=${encode(path)}"
        } else {
            "share=${encode(root.key)}&path=${encode(path)}"
        }
        val endpoint = if (root.isMount) "/api/mounts/download" else "/api/files/download"
        return http.baseUrl.trimEnd('/') + endpoint + "?" + query
    }

    // ---------- 内部 ----------

    private fun mountPost(path: String, body: String) {
        http.execute(http.buildRequest(path, "POST", body.toRequestBody(JSON_MEDIA)))
    }

    private fun mountId(root: FileRoot): String =
        root.mountId?.toString() ?: root.key.removePrefix("mount:")

    private fun encode(value: String): String =
        URLEncoder.encode(value, "UTF-8").replace("+", "%20")

    private suspend fun <T> io(block: () -> T): T = withContext(Dispatchers.IO) { block() }

    private class StreamBody(
        private val input: InputStream,
        private val length: Long,
    ) : RequestBody() {
        override fun contentType(): MediaType = OCTET_STREAM

        override fun contentLength(): Long = length

        override fun writeTo(sink: BufferedSink) {
            input.use { source ->
                val buffer = ByteArray(64 * 1024)
                while (true) {
                    val read = source.read(buffer)
                    if (read <= 0) break
                    sink.write(buffer, 0, read)
                }
            }
        }
    }

    private companion object {
        val OCTET_STREAM: MediaType = "application/octet-stream".toMediaType()
        val EMPTY_JSON: RequestBody = "{}".toRequestBody(JSON_MEDIA)
    }
}
