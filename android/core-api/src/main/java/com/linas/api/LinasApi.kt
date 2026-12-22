package com.linas.api

import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import okhttp3.MediaType
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.RequestBody
import okhttp3.RequestBody.Companion.toRequestBody
import okio.BufferedSink
import java.io.IOException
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

    /** 续期当前会话令牌（按服务端 sessionTtl 延长；失效 401）。 */
    suspend fun refresh(): RefreshResponse = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/refresh", "POST", EMPTY_JSON)))
    }

    // ---------- 账号安全（自助改密 / 在线会话 / 两步验证） ----------

    /** 修改自己的密码（成功后服务端吊销该用户的其它会话，当前会话保留）。 */
    suspend fun changePassword(oldPassword: String, newPassword: String) {
        io {
            val body = json.encodeToString(PasswordBody(oldPassword, newPassword))
            http.execute(http.buildRequest("/api/password", "POST", body.toRequestBody(JSON_MEDIA)))
            Unit
        }
    }

    /** 在线会话列表（普通用户只看自己的；管理员看全部）。 */
    suspend fun sessions(): List<SessionInfo> = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/sessions")))
    }

    /** 踢某条会话下线（普通用户只能踢自己的会话）。 */
    suspend fun kickSession(id: String) {
        io {
            http.execute(http.buildRequest("/api/sessions?id=${encode(id)}", "DELETE"))
            Unit
        }
    }

    /** 当前账号是否启用了两步验证。 */
    suspend fun twoFactorStatus(): Boolean = io {
        json.decodeFromString<TwoFactorStatus>(
            http.execute(http.buildRequest("/api/2fa/status", "POST", EMPTY_JSON))
        ).enabled
    }

    /** 生成待确认的 TOTP 密钥；已启用时服务端返回 409。 */
    suspend fun twoFactorSetup(): TwoFactorSetup = io {
        json.decodeFromString(
            http.execute(http.buildRequest("/api/2fa/setup", "POST", EMPTY_JSON))
        )
    }

    /** 用验证码确认启用，返回一次性恢复码。 */
    suspend fun twoFactorEnable(code: String): List<String> = io {
        val body = json.encodeToString(TwoFactorCodeBody(code))
        json.decodeFromString<TwoFactorEnableResult>(
            http.execute(
                http.buildRequest("/api/2fa/enable", "POST", body.toRequestBody(JSON_MEDIA))
            )
        ).recoveryCodes
    }

    /** 当前用户的 API 令牌列表（管理员可见全部）。 */
    suspend fun apiTokens(): List<ApiTokenInfo> = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/api-tokens")))
    }

    /** 创建 API 令牌（返回体里的 `token` 只此一次可见）；scope = full|read（ai 仅管理员）。 */
    suspend fun createApiToken(name: String, scope: String, expiresSec: Long): ApiTokenCreated = io {
        val body = json.encodeToString(ApiTokenCreateBody(name, scope, expiresSec))
        json.decodeFromString(
            http.execute(
                http.buildRequest("/api/api-tokens", "POST", body.toRequestBody(JSON_MEDIA))
            )
        )
    }

    /** 撤销 API 令牌。 */
    suspend fun revokeApiToken(id: Long) {
        io {
            http.execute(http.buildRequest("/api/api-tokens?id=$id", "DELETE"))
            Unit
        }
    }

    /** 批量收藏/取消收藏（一次 ≤500 条；`failed` 为无权限或失败的路径）。 */
    suspend fun mediaBatch(
        action: String,
        paths: List<String>,
        tags: List<String>? = null,
    ): MediaBatchResult = io {
        val body = json.encodeToString(MediaBatchBody(action, paths, tags))
        json.decodeFromString(
            http.execute(
                http.buildRequest("/api/media/batch", "POST", body.toRequestBody(JSON_MEDIA))
            )
        )
    }

    /** 关闭两步验证：需要口令与当前动态验证码。 */
    suspend fun twoFactorDisable(password: String, code: String) {
        io {
            val body = json.encodeToString(TwoFactorDisableBody(password, code))
            http.execute(
                http.buildRequest("/api/2fa/disable", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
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

    /**
     * 单条目详情：网盘/共享走 `/api/files/entry`（含 owner/version/hash/favorite/versionCount），
     * 挂载点走 `/api/mounts/stat`（仅 name/isDir/size/mtime，其余字段留空）。
     */
    suspend fun entryDetail(root: FileRoot, path: String): FileEntryDetail = io {
        if (root.isMount) {
            val entry: FileEntry = json.decodeFromString(
                http.execute(
                    http.buildRequest(
                        "/api/mounts/stat?mount=${mountId(root)}&path=${encode(path)}"
                    )
                )
            )
            FileEntryDetail(
                name = entry.name,
                path = path,
                root = root.key,
                isDir = entry.isDir,
                size = entry.size,
                mtime = entry.mtime,
            )
        } else {
            json.decodeFromString(
                http.execute(
                    http.buildRequest(
                        "/api/files/entry?share=${encode(root.key)}&path=${encode(path)}"
                    )
                )
            )
        }
    }

    /** 目录递归统计（文件数/子目录数/总大小）；挂载点没有这个接口。 */
    suspend fun fileStats(root: FileRoot, path: String): FsStats = io {
        check(!root.isMount) { "挂载点不支持目录统计" }
        json.decodeFromString(
            http.execute(
                http.buildRequest("/api/files/stats?share=${encode(root.key)}&path=${encode(path)}")
            )
        )
    }

    /** 目录最近变更（时间倒序，服务端 limit 缺省较小）。 */
    suspend fun fileActivity(root: FileRoot, path: String, limit: Int = 30): List<FsChange> = io {
        check(!root.isMount) { "挂载点不支持变更记录" }
        val body: FsActivity = json.decodeFromString(
            http.execute(
                http.buildRequest(
                    "/api/files/activity?share=${encode(root.key)}&path=${encode(path)}&limit=$limit"
                )
            )
        )
        body.changes
    }

    /** 移动/改名（同一 root 内）；挂载点没有移动接口，调用方需自行隐藏入口。 */
    suspend fun move(root: FileRoot, from: String, to: String) {
        io {
            check(!root.isMount) { "挂载点不支持移动" }
            val body = json.encodeToString(MoveBody(from, to))
            http.execute(
                http.buildRequest(
                    "/api/files/move?share=${encode(root.key)}&path=${encode(from)}",
                    "POST",
                    body.toRequestBody(JSON_MEDIA),
                )
            )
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

    // ---------- 分块上传（断点续传） ----------

    /**
     * 分块上传到网盘/共享根（`mount:` 没有该接口）。
     *
     * 服务端会话 24 小时内有效，[open] 每次按传入的绝对偏移重新打开流；
     * 每个分块失败时自动重试，若服务端已写入一部分（409 `offset mismatch`），
     * 会按响应里的 `offset` 续传，而不是整文件重来。
     *
     * 传入 [resume] 时复用已有会话（不重新 init）；新建会话后通过 [onSession]
     * 回调给调用方，便于落盘跨进程恢复。失败时不自动取消会话：是否保留由调用方决定。
     */
    suspend fun uploadResumable(
        root: FileRoot,
        path: String,
        length: Long,
        chunkSize: Long = DEFAULT_CHUNK_SIZE,
        resume: UploadResume? = null,
        onSession: (UploadInit) -> Unit = {},
        onProgress: (sent: Long, total: Long) -> Unit = { _, _ -> },
        open: (skip: Long) -> InputStream,
    ): UploadComplete = io {
        require(!root.isMount) { "本地文件夹不支持分块上传" }
        val init = if (resume != null) {
            UploadInit(
                ok = true,
                uploadId = resume.uploadId,
                chunkSize = resume.chunkSize,
                offset = resume.offset,
            )
        } else {
            initUpload(root, path, length, chunkSize).also(onSession)
        }
        if (init.uploadId.isEmpty()) throw IllegalStateException("服务器未返回上传会话")
        val chunk = init.chunkSize.coerceAtLeast(1)
        var offset = init.offset.coerceIn(0, length)
        while (offset < length) {
            val want = minOf(chunk, length - offset).coerceAtLeast(1)
            var attempts = 0
            var resumed = false
            while (true) {
                try {
                    val result: UploadChunk = json.decodeFromString(
                        http.execute(
                            http.buildRequest(
                                "/api/files/upload/${init.uploadId}?offset=$offset",
                                "PATCH",
                                StreamBody(open(offset), want),
                            )
                        )
                    )
                    if (result.offset <= offset) {
                        throw IllegalStateException("上传未前进（offset=${result.offset}）")
                    }
                    offset = result.offset
                    break
                } catch (e: ApiException) {
                    val serverOffset = e.offsetMismatch()
                    if (serverOffset != null) {
                        // 响应丢失或跨进程恢复：按服务端 offset 续传，每个分块只调整一次
                        if (resumed || serverOffset == offset) throw e
                        resumed = true
                        offset = serverOffset.coerceIn(0, length)
                        break
                    }
                    if (++attempts >= CHUNK_RETRIES) throw e
                    delay(300L * attempts)
                } catch (e: IOException) {
                    if (++attempts >= CHUNK_RETRIES) throw e
                    delay(300L * attempts)
                }
            }
            onProgress(offset, length)
        }
        completeUpload(init.uploadId)
    }

    /** 创建上传会话；`chunkSize` 会被服务端夹到 256 KB–64 MB。 */
    suspend fun initUpload(root: FileRoot, path: String, size: Long, chunkSize: Long): UploadInit = io {
        val body = json.encodeToString(UploadInitBody(root.key, path, size, chunkSize))
        json.decodeFromString(
            http.execute(
                http.buildRequest("/api/files/upload/init", "POST", body.toRequestBody(JSON_MEDIA))
            )
        )
    }

    private suspend fun completeUpload(uploadId: String): UploadComplete = io {
        json.decodeFromString(
            http.execute(
                http.buildRequest("/api/files/upload/$uploadId/complete", "POST", EMPTY_JSON)
            )
        )
    }

    /** 取消分块上传会话并清理服务端临时数据（放弃续传或退回整文件覆盖时调用）。 */
    suspend fun cancelUpload(uploadId: String) {
        io {
            http.executeIgnoringFailure(
                http.buildRequest("/api/files/upload/$uploadId", "DELETE")
            )
        }
    }

    /** 目录打包下载 URL（网盘走 `/api/files/zip`，本地文件夹走 `/api/mounts/zip`）。 */
    fun zipUrl(root: FileRoot, path: String): String {
        return if (root.isMount) {
            absolute("/api/mounts/zip?mount=${mountId(root)}&path=${encode(path)}")
        } else {
            absolute("/api/files/zip?share=${encode(root.key)}&path=${encode(path)}")
        }
    }

    // ---------- 文件搜索 / 文件收藏（kind=file） ----------

    /**
     * 搜索本人网盘（服务端只搜 `share=@private` + 可读共享；这里固定网盘）。
     * [path] 为网盘内前缀目录（在当前目录里搜），[type] 可空或 dir/file/image/video/audio/doc/archive。
     */
    suspend fun searchFiles(
        q: String,
        path: String? = null,
        type: String? = null,
        offset: Int = 0,
        limit: Int = 100,
    ): FileSearchResult = io {
        val url = buildString {
            append("/api/files/search?share=").append(encode("@private"))
            append("&q=").append(encode(q))
            if (!path.isNullOrEmpty()) append("&path=").append(encode(path))
            if (!type.isNullOrEmpty()) append("&type=").append(encode(type))
            append("&offset=").append(offset)
            append("&limit=").append(limit)
        }
        json.decodeFromString(http.execute(http.buildRequest(url)))
    }

    /** 挂载点内递归搜索（服务端仅本地文件夹挂载实现；其它驱动返回错误文本）。 */
    suspend fun mountSearch(
        mountId: Int,
        path: String,
        q: String,
        limit: Int = 200,
    ): MountSearchResult = io {
        val url = "/api/mounts/search?mount=$mountId&path=${encode(path)}" +
            "&q=${encode(q)}&limit=$limit"
        json.decodeFromString(http.execute(http.buildRequest(url)))
    }

    // ---------- 文件历史版本 ----------

    /** 历史版本列表（服务端仅对支持版本管理的根开放，如本人网盘）。 */
    suspend fun fileVersions(root: FileRoot, path: String): FileVersionList = io {
        json.decodeFromString(
            http.execute(
                http.buildRequest(
                    "/api/files/versions?share=${encode(root.key)}&path=${encode(path)}"
                )
            )
        )
    }

    /** 把文件恢复到指定历史版本。 */
    suspend fun restoreFileVersion(root: FileRoot, path: String, version: Long) {
        io {
            val body = json.encodeToString(RestoreVersionBody(version))
            http.execute(
                http.buildRequest(
                    "/api/files/versions/restore?share=${encode(root.key)}&path=${encode(path)}",
                    "POST",
                    body.toRequestBody(JSON_MEDIA),
                )
            )
            Unit
        }
    }

    /** 历史版本下载地址（带 Range；调用方放 Authorization 头）。 */
    fun versionDownloadUrl(root: FileRoot, path: String, version: Long): String =
        absolute(
            "/api/files/versions/download?share=${encode(root.key)}" +
                "&path=${encode(path)}&version=$version"
        )

    /** 收藏/取消收藏文件或目录；[tags] 空列表 = 归入「默认」。 */
    suspend fun setFileFavorite(rootKey: String, path: String, favorite: Boolean, tags: List<String>) {
        io {
            val body = json.encodeToString(FileFavoriteBody(favorite, tags))
            http.execute(
                http.buildRequest(
                    "/api/files/favorite?share=${encode(rootKey)}&path=${encode(path)}",
                    "POST",
                    body.toRequestBody(JSON_MEDIA),
                )
            )
            Unit
        }
    }

    /** 文件收藏列表；[tag] 为空 = 全部，`-` = 仅「默认」，其余按标签过滤。 */
    suspend fun fileFavorites(tag: String? = null): List<FileFavorite> = io {
        val url = if (tag.isNullOrEmpty()) {
            "/api/files/favorites"
        } else {
            "/api/files/favorites?tag=${encode(tag)}"
        }
        json.decodeFromString<FileFavorites>(http.execute(http.buildRequest(url))).entries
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

    // ---------- 相册 ----------

    suspend fun mediaLibs(): List<MediaLib> = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/media/libs")))
    }

    /** 在外部图库内创建文件夹（可含子路径，如 `2026/春节`）；需该图库写权限。 */
    suspend fun mediaLibMkdir(lib: Long, name: String) {
        io {
            val body = json.encodeToString(MediaLibFolderBody(lib, name))
            http.execute(
                http.buildRequest(
                    "/api/media/libs/folder",
                    "POST",
                    body.toRequestBody(JSON_MEDIA),
                )
            )
            Unit
        }
    }

    /**
     * [kind] 为 `image` 或 `video`；总数来自 `X-Total-Count` 响应头。
     * 过滤参数与服务端 `/api/media` 同名：文件名 [query]、扩展名 [format]、仅含定位 [geo]、
     * 相册 [album]（date=YYYY-MM / day=YYYY-MM-DD）、AI 标注 [ai]（`object` 或 `object:车`）、
     * 地点网格 [place]（`lat,lon`）、城市 [city]（需服务端地点表）、时间区间 [from]/[to]（秒）。
     */
    suspend fun media(
        offset: Int,
        limit: Int,
        lib: Long? = null,
        person: Long? = null,
        kind: String = "image",
        query: String? = null,
        format: String? = null,
        geo: Boolean? = null,
        album: String? = null,
        ai: String? = null,
        place: String? = null,
        city: String? = null,
        dir: String? = null,
        order: String? = null,
        from: Long = 0,
        to: Long = 0,
    ): MediaPage = io {
        val url = buildString {
            append("/api/media?kind=").append(encode(kind.ifEmpty { "image" }))
            append("&offset=").append(offset)
            append("&limit=").append(limit)
            if (lib != null && lib > 0) append("&lib=").append(lib)
            if (person != null && person > 0) append("&person=").append(person)
            if (!query.isNullOrBlank()) append("&q=").append(encode(query.trim()))
            if (!format.isNullOrEmpty()) append("&format=").append(encode(format))
            if (geo != null) append("&geo=").append(if (geo) 1 else 0)
            if (!album.isNullOrEmpty()) append("&album=").append(encode(album))
            if (!ai.isNullOrEmpty()) append("&ai=").append(encode(ai))
            if (!place.isNullOrEmpty()) append("&place=").append(encode(place))
            if (!city.isNullOrEmpty()) append("&city=").append(encode(city))
            if (!dir.isNullOrEmpty()) append("&dir=").append(encode(dir))
            if (!order.isNullOrEmpty()) append("&order=").append(encode(order))
            if (from > 0) append("&from=").append(from)
            if (to > 0) append("&to=").append(to)
        }
        val result = http.executeWithHeaders(http.buildRequest(url))
        val items: List<MediaItem> = json.decodeFromString(result.body)
        val total = result.headers.get("X-Total-Count")?.toLongOrNull()
            ?: (offset + items.size).toLong()
        MediaPage(items, total)
    }

    /** 人脸聚类出的人物（含封面缩略图与出现张数）。 */
    suspend fun mediaPeople(): List<MediaPerson> = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/media/people")))
    }

    /** 人物改名（人工纠正聚类）。 */
    suspend fun renamePerson(id: Long, name: String) {
        io {
            val body = json.encodeToString(PersonRenameBody(name))
            http.execute(
                http.buildRequest("/api/media/people/$id", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
    }

    /** 把人物 [id] 合并到 [mergeInto]。 */
    suspend fun mergePerson(id: Long, mergeInto: Long) {
        io {
            val body = json.encodeToString(PersonMergeBody(mergeInto))
            http.execute(
                http.buildRequest("/api/media/people/$id", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
    }

    /** 相册分组：`by` = date|day|place|format|type|object|scene|label。 */
    suspend fun mediaAlbums(
        by: String,
        limit: Int = 200,
        minItems: Int = 1,
        lib: Long? = null,
    ): List<MediaAlbum> = io {
        val url = buildString {
            append("/api/media/albums?by=").append(encode(by))
            append("&limit=").append(limit)
            append("&minItems=").append(minItems)
            if (lib != null && lib > 0) append("&lib=").append(lib)
        }
        json.decodeFromString(http.execute(http.buildRequest(url)))
    }

    /** 相册封面缩略图；没有封面返回 null。 */
    fun albumThumbUrl(album: MediaAlbum): String? {
        val thumb = album.coverThumb?.takeIf { it.isNotEmpty() } ?: return null
        return absolute("/api/media/thumb?path=${encode(thumb)}")
    }

    /** 人物封面缩略图；没有封面时返回 null（界面显示名字首字）。 */
    fun personThumbUrl(person: MediaPerson): String? {
        val thumb = person.coverThumb?.takeIf { it.isNotEmpty() } ?: return null
        return absolute("/api/media/thumb?path=${encode(thumb)}")
    }

    /** 缩略图 URL；`thumb` 为空表示服务端尚未生成（列表里显示占位）。 */
    fun thumbUrl(item: MediaItem): String? {
        val thumb = item.thumb?.takeIf { it.isNotEmpty() } ?: return null
        return absolute("/api/media/thumb?path=${encode(thumb)}")
    }

    /** 大图走原文件接口（缩略图只有 320px，全屏会糊）。 */
    fun mediaFileUrl(item: MediaItem): String =
        absolute("/api/media/file?path=${encode(item.path)}")

    /** 灯箱大图预览：长边 ≤ previewSize 的渐进 JPEG；小图/GIF 服务端直通原文件。 */
    fun mediaPreviewUrl(item: MediaItem): String =
        absolute("/api/media/preview?src=${encode(item.path)}")

    // ---------- 收藏（kind=media） ----------

    /** 收藏/取消收藏；[tags] 为 null 时沿用已有标签，空列表归入「默认」。 */
    suspend fun setMediaFavorite(path: String, favorite: Boolean, tags: List<String>? = null) {
        io {
            val body = json.encodeToString(MediaFavoriteBody(path, favorite, tags))
            http.execute(
                http.buildRequest("/api/media/favorite", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
    }

    /** 立即扫描媒体库（自建相册 + 所有外部图库；202，进度走 `media.scan` 事件）。 */
    suspend fun mediaScan() {
        io {
            http.execute(http.buildRequest("/api/media/scan", "POST", EMPTY_JSON))
            Unit
        }
    }

    /** 转封装/压缩媒体目录内的视频（后台执行；结果通过 `media.remux` 事件或新文件可见）。 */
    suspend fun mediaRemux(
        path: String,
        compress: Boolean = false,
        maxHeight: Int = 720,
        videoBitrateKbps: Int = 2000,
        audioBitrateKbps: Int = 128,
    ) {
        io {
            val body = json.encodeToString(
                RemuxBody(path, compress, maxHeight, videoBitrateKbps, audioBitrateKbps)
            )
            http.execute(
                http.buildRequest("/api/media/remux", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
    }

    /** 进行中的转封装/压缩任务（源文件路径列表）。 */
    suspend fun remuxActive(): List<String> = io {
        json.decodeFromString<RemuxActive>(
            http.execute(http.buildRequest("/api/media/remux"))
        ).active
    }

    /** 媒体收藏列表；[tag] 为 null = 全部，`-` = 仅「默认」，否则按标签过滤。 */
    suspend fun mediaFavorites(tag: String? = null): List<MediaItem> = io {
        val url = if (tag.isNullOrEmpty()) {
            "/api/media/favorites"
        } else {
            "/api/media/favorites?tag=${encode(tag)}"
        }
        json.decodeFromString<MediaFavorites>(http.execute(http.buildRequest(url))).entries
            // 收藏列表不返回 favorite 字段，缺省值 false 会让界面显示成「未收藏」
            .map { it.copy(favorite = true) }
    }

    /** 当前用户的收藏标签（`kind=media`）及计数。 */
    suspend fun favoriteTags(kind: String = "media"): List<FavoriteTag> = io {
        json.decodeFromString(
            http.execute(http.buildRequest("/api/favorites/tags?kind=${encode(kind)}"))
        )
    }

    // ---------- 影视 / 音乐 ----------

    /**
     * [kind] 空串 = 影视（电影/剧集）；`audio` = 音乐。
     * 音乐可按 [album]/[artist] 过滤（与服务端 `audioAlbums()` 的 `key` 对应，`__untagged__` = 未分类）。
     */
    suspend fun videos(
        kind: String,
        offset: Int,
        limit: Int,
        q: String? = null,
        sort: String? = null,
        album: String? = null,
        artist: String? = null,
        root: String? = null,
        genre: String? = null,
        year: Int = 0,
    ): VideoPage = io {
        val url = buildString {
            append("/api/videos?offset=").append(offset)
            append("&limit=").append(limit)
            if (kind.isNotEmpty()) append("&kind=").append(encode(kind))
            if (!q.isNullOrEmpty()) append("&q=").append(encode(q))
            if (!sort.isNullOrEmpty()) append("&sort=").append(encode(sort))
            if (!album.isNullOrEmpty()) append("&album=").append(encode(album))
            if (!artist.isNullOrEmpty()) append("&artist=").append(encode(artist))
            if (!root.isNullOrEmpty()) append("&root=").append(encode(root))
            if (!genre.isNullOrEmpty()) append("&genre=").append(encode(genre))
            if (year > 0) append("&year=").append(year)
        }
        json.decodeFromString(http.execute(http.buildRequest(url)))
    }

    /** 当前用户可见的库路径与条目数（`kind`："" 影视 / `audio` 音乐）。 */
    suspend fun videoPaths(kind: String = ""): List<VideoPath> = io {
        val k = if (kind == "audio") "audio" else "video"
        json.decodeFromString(http.execute(http.buildRequest("/api/videos/paths?kind=$k")))
    }

    /** 影视/音乐库扫描状态与条目数。 */
    suspend fun videoStatus(): VideoStatus = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/videos/status")))
    }

    /** 触发后台重扫；已在扫描时服务端返回 409（"扫描已在进行中"）。 */
    suspend fun videoRescan(): Unit = io {
        http.execute(http.buildRequest("/api/videos/rescan", "POST", "{}".toRequestBody(JSON_MEDIA)))
        Unit
    }

    /** 在线刮削状态（是否启用、是否进行中、进度与最近错误）。 */
    suspend fun videoScrapeStatus(): VideoScrapeStatus = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/videos/scrape/status")))
    }

    /** 批量在线刮削（[missingOnly]=true 只补缺元数据的条目）。 */
    suspend fun videoScrape(missingOnly: Boolean = true, limit: Int = 200) {
        io {
            val body = json.encodeToString(VideoScrapeBody(missingOnly, limit))
            http.execute(
                http.buildRequest("/api/videos/scrape", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
    }

    /** 刷新单个条目的元数据（后台任务；未启用刮削时抛 400）。 */
    suspend fun scrapeItem(id: Long) {
        io {
            val body = json.encodeToString(ScrapeIdBody(id))
            http.execute(
                http.buildRequest("/api/videos/scrape/item", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
    }

    /** 手动匹配：按名称搜索候选（[query] 为空时服务端用条目标题）。 */
    suspend fun scrapeSearch(id: Long, query: String, year: Int = 0): List<ScrapeCandidate> = io {
        val url = buildString {
            append("/api/videos/scrape/search?id=").append(id)
            if (query.isNotBlank()) append("&q=").append(encode(query.trim()))
            if (year > 0) append("&year=").append(year)
        }
        json.decodeFromString(http.execute(http.buildRequest(url)))
    }

    /** 应用选中的候选（剧集=整剧所有集）。 */
    suspend fun scrapeApply(id: Long, tmdbId: Long): ScrapeApplyResult = io {
        val body = json.encodeToString(ScrapeApplyBody(id, tmdbId))
        json.decodeFromString(
            http.execute(
                http.buildRequest("/api/videos/scrape/apply", "POST", body.toRequestBody(JSON_MEDIA))
            )
        )
    }

    /** 演职员/预告片/相似推荐；服务端未启用元数据刮削时抛 400（界面按失败提示）。 */
    suspend fun videoDiscover(id: Long): VideoDiscover = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/videos/discover?id=$id")))
    }

    /** 影视类型/年份分面（音乐没有分面，返回空）。 */
    suspend fun videoFacets(kind: String = ""): VideoFacets = io {
        val url = buildString {
            append("/api/videos/facets")
            if (kind.isNotEmpty()) append("?kind=").append(encode(kind))
        }
        json.decodeFromString(http.execute(http.buildRequest(url)))
    }

    /** 继续观看/收听（有进度、未看完；服务端返回数组）。 */
    suspend fun videosContinue(kind: String, limit: Int = 20): List<VideoItem> = io {
        val audio = if (kind == "audio") "&kind=audio" else ""
        json.decodeFromString(
            http.execute(http.buildRequest("/api/videos/continue?limit=$limit$audio"))
        )
    }

    /** 最近播放（按播放时间倒序，含已看完；服务端返回数组）。 */
    suspend fun videosPlayed(kind: String, limit: Int = 40): List<VideoItem> = io {
        val audio = if (kind == "audio") "&kind=audio" else ""
        json.decodeFromString(
            http.execute(http.buildRequest("/api/videos/played?limit=$limit$audio"))
        )
    }

    /** 最近添加（按入库时间倒序，默认最近 30 天，服务端返回数组）。 */
    suspend fun videosRecent(kind: String, days: Int = 30, limit: Int = 24): List<VideoItem> = io {
        val audio = if (kind == "audio") "&kind=audio" else ""
        json.decodeFromString(
            http.execute(
                http.buildRequest("/api/videos/recent?days=$days&limit=$limit$audio")
            )
        )
    }

    /** 剧集汇总（按 seriesKey 分组；`sort` 可空或 latest/name_asc/rating_desc/episodes_desc）。 */
    suspend fun videoSeries(
        limit: Int = 200,
        sort: String? = null,
        q: String? = null,
        root: String? = null,
    ): List<SeriesItem> = io {
        val url = buildString {
            append("/api/videos/series?limit=").append(limit)
            if (!sort.isNullOrEmpty()) append("&sort=").append(encode(sort))
            if (!q.isNullOrEmpty()) append("&q=").append(encode(q))
            if (!root.isNullOrEmpty()) append("&root=").append(encode(root))
        }
        json.decodeFromString(http.execute(http.buildRequest(url)))
    }

    /** 剧集详情与全部集（按季/集排序，含本人进度）。 */
    suspend fun seriesDetail(key: String): SeriesDetail = io {
        json.decodeFromString(
            http.execute(http.buildRequest("/api/videos/series/${encode(key)}"))
        )
    }

    /** 剧集封面；`hasPoster=false` 返回 null。 */
    fun seriesPosterUrl(item: SeriesItem): String? {
        if (!item.hasPoster) return null
        val path = item.posterUrl.ifEmpty { "/api/videos/series/poster?key=${encode(item.key)}" }
        return absolute(path)
    }

    /** 单集缩略图：首次返回剧集海报并异步抽帧，之后为单集画面；仅剧集且有封面时可用。 */
    fun episodeThumbUrl(item: VideoItem): String? {
        if (item.kind != "episode" || !item.hasPoster) return null
        return absolute("/api/videos/episode-thumb?id=${item.id}")
    }

    /** 我的片单（影视条目，含进度；服务端返回数组）。 */
    suspend fun videosWatchlist(limit: Int = 100): List<VideoItem> = io {
        json.decodeFromString(
            http.execute(http.buildRequest("/api/videos/watchlist?limit=$limit"))
        )
    }

    /** 加入/移出片单（单条目）。 */
    suspend fun setWatchlist(id: Long, add: Boolean) {
        io {
            val body = json.encodeToString(WatchlistBody(id, if (add) 1 else 0))
            http.execute(
                http.buildRequest("/api/videos/watchlist", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
    }

    /** 加入/移出剧集片单（按 seriesKey）。 */
    suspend fun setSeriesWatchlist(seriesKey: String, add: Boolean) {
        io {
            val body = json.encodeToString(SeriesWatchlistBody(seriesKey, if (add) 1 else 0))
            http.execute(
                http.buildRequest("/api/videos/watchlist", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
    }

    /** 按 id 取单个条目（播放器「下一集」用；返回结构与列表条目一致，含 streamUrl/进度）。 */
    suspend fun videoItem(id: Long): VideoItem = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/videos/item?id=$id")))
    }

    /** 音乐专辑/歌手分组（`by` = `album` 或 `artist`）。 */
    suspend fun audioAlbums(by: String, root: String? = null): List<AudioAlbum> = io {
        val url = buildString {
            append("/api/videos/albums?by=").append(encode(if (by == "artist") "artist" else "album"))
            if (!root.isNullOrEmpty()) append("&root=").append(encode(root))
        }
        json.decodeFromString(http.execute(http.buildRequest(url)))
    }

    /** 专辑/歌手封面；分组没有带封面的曲目时返回 null。 */
    fun albumPosterUrl(album: AudioAlbum): String? {
        if (!album.hasPoster || album.coverId <= 0) return null
        return absolute("/api/videos/poster?kind=audio&id=${album.coverId}")
    }

    /**
     * 歌词：服务端先取库里已存的，缺省再找同名 `.lrc`；
     * 返回的 `lyrics` 为空 = 没有歌词（LRC 或纯文本）。
     */
    suspend fun audioLyrics(id: Long): AudioLyrics = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/videos/lyrics?id=$id")))
    }

    /** 在线搜歌词（服务端刮网易云并落库），成功返回歌词。 */
    suspend fun scrapeLyrics(id: Long): AudioLyrics = io {
        val body = json.encodeToString(ScrapeLyricsBody(id))
        json.decodeFromString(
            http.execute(
                http.buildRequest(
                    "/api/videos/lyrics/scrape", "POST", body.toRequestBody(JSON_MEDIA)
                )
            )
        )
    }

    fun streamUrl(item: VideoItem): String = absolute(item.streamUrl)

    fun posterUrl(item: VideoItem): String? {
        if (!item.hasPoster) return null
        val audio = if (item.kind == "audio") "&kind=audio" else ""
        return absolute("/api/videos/poster?id=${item.id}$audio")
    }

    /** 音轨/容器浏览器解不了时兜底：服务端转码成 H.264 + AAC。 */
    /** 详情：只有播放器需要的字幕/音轨字段。 */
    suspend fun videoDetail(item: VideoItem): VideoDetail = io {
        val audio = if (item.kind == "audio") "&kind=audio" else ""
        json.decodeFromString(
            http.execute(http.buildRequest("/api/videos/item?id=${item.id}$audio"))
        )
    }

    /** 字幕地址（服务端统一输出 WebVTT）；[offsetSec] 让字幕对齐转码/续播流的 0 点。 */
    fun subtitleUrl(sub: SubtitleTrack, offsetSec: Long = 0L): String =
        absolute(sub.url + if (offsetSec > 0) "&offset=$offsetSec" else "")

    /**
     * 在线转码地址。[videoCopy] 只转音频（视频直通），用于默认音轨浏览器解不了
     * 或用户指定了非默认音轨；[audioStream] 是容器里的音轨流序号。
     */
    fun transcodeUrl(
        item: VideoItem,
        maxHeight: Int = 720,
        videoCopy: Boolean = false,
        audioStream: Int? = null,
        startSec: Long = 0,
    ): String {
        val audio = if (item.kind == "audio") "&kind=audio" else ""
        return buildString {
            append(absolute("/api/videos/transcode?id=${item.id}&maxHeight=$maxHeight$audio"))
            if (videoCopy) append("&video=copy")
            if (audioStream != null) append("&audioStream=").append(audioStream)
            if (startSec > 0) append("&start=").append(startSec)
        }
    }

    suspend fun saveProgress(
        item: VideoItem,
        positionMs: Long,
        durationMs: Long,
        watched: Boolean = false,
    ) {
        io {
            val body = json.encodeToString(
                ProgressBody(item.id, item.kind, positionMs, durationMs, watched)
            )
            http.execute(
                http.buildRequest("/api/videos/progress", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
    }

    // ---------- 离线下载 ----------

    suspend fun downloadRoots(): DownloadRoots = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/downloads/roots")))
    }

    suspend fun downloads(
        offset: Int = 0,
        limit: Int = 100,
        status: String = "",
        sort: String = "",
        order: String = "",
    ): DownloadPage = io {
        val url = buildString {
            append("/api/downloads?offset=").append(offset)
            append("&limit=").append(limit)
            if (status.isNotEmpty()) append("&status=").append(encode(status))
            if (sort.isNotEmpty()) append("&sort=").append(encode(sort))
            if (order.isNotEmpty()) append("&order=").append(encode(order))
        }
        json.decodeFromString(http.execute(http.buildRequest(url)))
    }

    /** 创建任务并返回服务端 id；[kind] 为 `http`（直链）或 `bt`（磁力）。 */
    suspend fun createDownload(
        kind: String,
        source: String,
        destRoot: String,
        destPath: String = "",
        paused: Boolean = false,
        sequential: Boolean = false,
        downloadLimit: Long = 0,
        uploadLimit: Long = 0,
        seedAfterComplete: Boolean = false,
        seedRatioLimit: Double? = null,
        seedTimeLimit: Int? = null,
        userAgent: String = "",
        referer: String = "",
        sha256: String = "",
    ): Long = io {
        val options = DownloadOptions(
            paused = paused,
            sequential = sequential,
            downloadLimit = downloadLimit,
            uploadLimit = uploadLimit,
            seedAfterComplete = seedAfterComplete,
            seedRatioLimit = seedRatioLimit,
            seedTimeLimit = seedTimeLimit,
            userAgent = userAgent,
            referer = referer,
            sha256 = sha256,
        )
        val body = json.encodeToString(
            DownloadCreateBody(kind, source, DownloadDest(destRoot, destPath), options)
        )
        val text = http.execute(
            http.buildRequest("/api/downloads", "POST", body.toRequestBody(JSON_MEDIA))
        )
        json.decodeFromString<DownloadCreated>(text).id
    }

    /** [action]：`pause` / `resume` / `retry` / `cancel`。 */
    /** 批量操作：action = pause（全部暂停）/ resume（全部继续）/ clear（清理终态任务）。 */
    suspend fun downloadsBatch(
        action: String,
        status: String = "",
        deleteData: Boolean = false,
    ): DownloadBatchResult = io {
        val body = json.encodeToString(DownloadBatchBody(action, status, deleteData))
        json.decodeFromString(
            http.execute(
                http.buildRequest("/api/downloads/batch", "POST", body.toRequestBody(JSON_MEDIA))
            )
        )
    }

    /** 任务详情（含完整来源、文件清单、tracker/peer、单任务限速）。 */
    suspend fun downloadDetail(id: Long): DownloadDetail = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/downloads/$id")))
    }

    /** 单任务限速（字节/秒，0 = 回落到全局）。 */
    suspend fun setDownloadLimits(id: Long, downloadLimit: Long, uploadLimit: Long) {
        io {
            val body = json.encodeToString(DownloadLimitsBody(downloadLimit, uploadLimit))
            http.execute(
                http.buildRequest(
                    "/api/downloads/$id/limits",
                    "POST",
                    body.toRequestBody(JSON_MEDIA),
                )
            )
            Unit
        }
    }

    /** BT 任务的文件选择；[selected] 为要下载的文件索引。 */
    suspend fun setDownloadFiles(id: Long, selected: List<Int>) {
        io {
            val body = json.encodeToString(DownloadFilesBody(selected))
            http.execute(
                http.buildRequest("/api/downloads/$id/files", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
    }

    suspend fun downloadAction(id: Long, action: String) {
        io {
            http.execute(http.buildRequest("/api/downloads/$id/$action", "POST", EMPTY_JSON))
            Unit
        }
    }

    suspend fun deleteDownload(id: Long, deleteData: Boolean = false) {
        io {
            val flag = if (deleteData) 1 else 0
            http.execute(http.buildRequest("/api/downloads/$id?deleteData=$flag", "DELETE"))
            Unit
        }
    }

    // ---------- 分享链接 ----------

    suspend fun shareLinks(): List<ShareLink> = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/share-links")))
    }

    /** [share] 用根 key（`@private` 或共享名），[expiresSec] 为 0 表示永久。 */
    suspend fun createShareLink(
        share: String,
        path: String,
        password: String = "",
        expiresSec: Long = 0,
    ): ShareLinkCreated = io {
        val body = json.encodeToString(ShareLinkBody(share, path, password, expiresSec))
        json.decodeFromString(
            http.execute(
                http.buildRequest("/api/share-links", "POST", body.toRequestBody(JSON_MEDIA))
            )
        )
    }

    suspend fun deleteShareLink(id: Long) {
        io {
            http.execute(http.buildRequest("/api/share-links?id=$id", "DELETE"))
            Unit
        }
    }

    /** 当前用户可访问的协议共享（SMB/FTP/SFTP/WebDAV 只读视图，不含服务器路径）。 */
    suspend fun shareTargets(): List<ShareTarget> = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/shares")))
    }

    /** 挂载点列表（普通用户：自己的外站挂载带 config；本地文件夹不带）。 */
    suspend fun mounts(): List<MountEntry> = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/mounts")))
    }

    /** 新增挂载（仅自己的外站网盘；`driver=local` 仅管理员）。 */
    suspend fun createMount(body: MountBody) {
        io { mountPost("/api/mounts", json.encodeToString(body)) }
    }

    /** 修改挂载（所有者或管理员；普通用户不能改为 local）。 */
    suspend fun updateMount(body: MountBody) {
        io { mountPost("/api/mounts/update", json.encodeToString(body)) }
    }

    /** 删除挂载（不删除远端文件）。 */
    suspend fun deleteMount(id: Int) {
        io {
            http.execute(http.buildRequest("/api/mounts?id=$id", "DELETE"))
            Unit
        }
    }

    /** 阿里云盘授权码换令牌（字段与网页端 `wireMountAliyunAuth` 一致）。 */
    suspend fun mountAliyunToken(
        clientId: String,
        clientSecret: String,
        code: String,
        redirectUri: String,
    ): MountTokenResult = io {
        json.decodeFromString(
            mountPostBody(
                "/api/mounts/aliyun/token",
                json.encodeToString(AliyunTokenBody(clientId, clientSecret, code, redirectUri)),
            )
        )
    }

    /** 百度网盘授权码换令牌（回调固定 oob）。 */
    suspend fun mountBaiduToken(
        appKey: String,
        secretKey: String,
        code: String,
    ): MountTokenResult = io {
        json.decodeFromString(
            mountPostBody(
                "/api/mounts/baidu/token",
                json.encodeToString(BaiduTokenBody(appKey, secretKey, code)),
            )
        )
    }

    /** 夸克 Open 授权码换令牌（自有应用）。 */
    suspend fun mountQuarkToken(
        appId: String,
        signKey: String,
        code: String,
        redirectUri: String,
    ): MountTokenResult = io {
        json.decodeFromString(
            mountPostBody(
                "/api/mounts/quark/token",
                json.encodeToString(QuarkTokenBody(appId, signKey, code, redirectUri)),
            )
        )
    }

    /** 夸克公共应用授权：开始会话（返回 session 与授权页 url，无需 AppID/SignKey）。 */
    suspend fun mountQuarkAgentStart(): QuarkAgentStartResult = io {
        json.decodeFromString(
            http.execute(http.buildRequest("/api/mounts/quark/agent/start", "POST", EMPTY_JSON))
        )
    }

    /** 夸克公共应用授权：轮询结果（waiting / ok / expired / error）。 */
    suspend fun mountQuarkAgentPoll(session: String): QuarkAgentPollResult = io {
        json.decodeFromString(
            http.execute(
                http.buildRequest("/api/mounts/quark/agent/poll?session=${encode(session)}")
            )
        )
    }

    /** 连接测试（所有者或管理员；服务端异步执行，最长等 60 秒）。 */
    suspend fun testMount(id: Int): MountTestResult = io {
        json.decodeFromString(
            http.execute(
                http.buildRequest(
                    "/api/mounts/test",
                    "POST",
                    json.encodeToString(MountTestBody(id)).toRequestBody(JSON_MEDIA),
                )
            )
        )
    }

    /** 我创建的挂载点分享链接（管理员看全部）。 */
    suspend fun mountShareLinks(): List<MountShareLink> = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/mounts/links")))
    }

    /** 为挂载点内的文件/目录创建免登录分享链接（返回相对地址 `/s/m/<token>`）。 */
    suspend fun createMountShareLink(
        mountId: Long,
        path: String,
        password: String = "",
        expiresSec: Long = 0,
        maxDownloads: Int = 0,
    ): MountShareLinkCreated = io {
        val body = json.encodeToString(
            MountShareLinkBody(mountId, path, password, expiresSec, maxDownloads)
        )
        json.decodeFromString(
            http.execute(
                http.buildRequest("/api/mounts/links", "POST", body.toRequestBody(JSON_MEDIA))
            )
        )
    }

    suspend fun deleteMountShareLink(token: String) {
        io {
            http.execute(
                http.buildRequest("/api/mounts/links?token=${encode(token)}", "DELETE")
            )
            Unit
        }
    }

    /** 挂载点离线下载任务（管理员看全部，普通用户看自己的）。 */
    suspend fun mountTasks(): List<MountTask> = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/mounts/tasks")))
    }

    /** 在挂载点内新建离线下载任务（http/https，服务端上限 4GB）。 */
    suspend fun createMountTask(mountId: Long, path: String, url: String) {
        io {
            val body = json.encodeToString(MountTaskBody(url, mountId, path))
            http.execute(
                http.buildRequest("/api/mounts/tasks", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
    }

    /** 取消排队中的挂载任务（运行中服务端暂不支持取消）。 */
    suspend fun cancelMountTask(id: Long) {
        io {
            val body = json.encodeToString(MountTaskCancelBody(id))
            http.execute(
                http.buildRequest("/api/mounts/tasks/cancel", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
    }

    /** 删除任务记录（运行中不可删）。 */
    suspend fun deleteMountTask(id: Long) {
        io {
            http.execute(http.buildRequest("/api/mounts/tasks?id=$id", "DELETE"))
            Unit
        }
    }

    /** 把挂载点内的文件/目录转存进 Linas（`root` = `@private` 或 `mount:<本地文件夹>`）。 */
    suspend fun saveMountToLinas(
        mountId: Long,
        path: String,
        root: String,
        dir: String = "",
    ): MountSaveCreated = io {
        val body = json.encodeToString(MountSaveBody(mountId, path, root, dir))
        json.decodeFromString(
            http.execute(
                http.buildRequest("/api/mounts/save", "POST", body.toRequestBody(JSON_MEDIA))
            )
        )
    }

    /** 从我的网盘/本地文件夹上传条目到挂载点（目录递归，最多 64 项）。 */
    suspend fun pushToMount(
        mountId: Long,
        path: String,
        root: String,
        paths: List<String>,
    ): MountPushResult = io {
        val body = json.encodeToString(MountPushBody(mountId, path, root, paths))
        json.decodeFromString(
            http.execute(
                http.buildRequest("/api/mounts/push", "POST", body.toRequestBody(JSON_MEDIA))
            )
        )
    }

    /** 我的转存/上传任务列表（管理员看全部）。 */
    suspend fun mountSaveTasks(): List<MountSaveJob> = io {
        val text = http.execute(http.buildRequest("/api/mounts/save/tasks"))
        json.decodeFromString<MountSaveTasks>(text).tasks
    }

    /** 单个转存/上传任务状态。 */
    suspend fun mountSaveTask(id: String): MountSaveJob = io {
        json.decodeFromString(
            http.execute(http.buildRequest("/api/mounts/save?id=${encode(id)}"))
        )
    }

    /** 同/跨挂载点复制或移动文件/目录（单文件 ≤ 4GB）。 */
    suspend fun copyMount(
        mountId: Long,
        from: String,
        to: String,
        fromMount: Long? = null,
        toMount: Long? = null,
        move: Boolean = false,
    ) {
        io {
            val body = json.encodeToString(
                MountCopyBody(mountId, from, to, fromMount, toMount, move)
            )
            http.execute(
                http.buildRequest("/api/mounts/copy", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
    }

    /** 分享页完整地址（服务端返回的是 `/s/<token>` 相对路径）。 */
    fun shareUrl(link: ShareLink): String = absolute(link.url)

    fun shareUrl(relative: String): String = absolute(relative)

    // ---------- 回收站 ----------

    /** 跨根回收站（网盘 + 可读共享，按删除时间倒序）；`mount:` 根不参与。 */
    suspend fun trashAll(): TrashAll = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/trash/all")))
    }

    /** 还原一个删除批次；原位置已有同名文件时服务端返回 400。 */
    suspend fun restoreTrash(share: String, id: String) {
        io {
            val body = json.encodeToString(TrashIdBody(id))
            http.execute(
                http.buildRequest(
                    "/api/trash/restore?share=${encode(share)}",
                    "POST",
                    body.toRequestBody(JSON_MEDIA),
                )
            )
            Unit
        }
    }

    /** 彻底删除一个批次；[id] 留空表示清空该根的回收站。 */
    suspend fun purgeTrash(share: String, id: String = "") {
        io {
            val body = json.encodeToString(TrashIdBody(id))
            http.execute(
                http.buildRequest(
                    "/api/trash/purge?share=${encode(share)}",
                    "POST",
                    body.toRequestBody(JSON_MEDIA),
                )
            )
            Unit
        }
    }

    // ---------- 远程桌面 ----------

    // ---------- 服务器信息与健康 ----------

    /** 服务器健康摘要（公开接口；含 status/issues/warnings 与数据库缓存检查）。 */
    suspend fun health(): ServerHealth = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/health")))
    }

    /** 服务器基本信息（普通用户子集：app/version/uptime/host/port/scheme/tls/user/runtime）。 */
    suspend fun systemInfo(): SystemInfo = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/system")))
    }

    /** 媒体整理配置（普通用户只拿收件箱共享名与自动整理开关）。 */
    suspend fun mediaConfig(): MediaConfig = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/media/config")))
    }

    // ---------- 服务器备份（普通用户：查看/执行/取消/校验/历史） ----------

    /** 备份任务列表（含实时进度与上次结果）。 */
    suspend fun backupTasks(): List<BackupTaskItem> = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/backup/tasks")))
    }

    /** 执行历史（`task` 为空 = 全部任务）。 */
    suspend fun backupHistory(
        task: String? = null,
        limit: Int = 100,
        offset: Int = 0,
    ): List<BackupHistoryItem> = io {
        val url = buildString {
            append("/api/backup/history?limit=").append(limit)
            append("&offset=").append(offset)
            if (!task.isNullOrEmpty()) append("&task=").append(encode(task))
        }
        json.decodeFromString(http.execute(http.buildRequest(url)))
    }

    /** 立即执行备份任务（202；任务运行中/不存在由服务端 400 拒绝）。 */
    suspend fun runBackup(name: String) {
        backupPost("/api/backup/run", name)
    }

    /** 请求取消运行中的备份任务（202；未运行 409）。 */
    suspend fun cancelBackup(name: String) {
        backupPost("/api/backup/cancel", name)
    }

    /** 启动完整校验（只读目标比对清单 SHA-1；202）。 */
    suspend fun startBackupVerify(name: String) {
        backupPost("/api/backup/verify", name)
    }

    /** 某任务的当前/最近一次校验状态（含 problems）。 */
    suspend fun backupVerify(name: String): BackupVerifyStatus = io {
        json.decodeFromString(
            http.execute(http.buildRequest("/api/backup/verify?name=" + encode(name)))
        )
    }

    /** 完整校验历史（新→旧）。 */
    suspend fun backupVerifyHistory(
        task: String? = null,
        limit: Int = 100,
        offset: Int = 0,
    ): List<BackupVerifyStatus> = io {
        val url = buildString {
            append("/api/backup/verify/history?limit=").append(limit)
            append("&offset=").append(offset)
            if (!task.isNullOrEmpty()) append("&task=").append(encode(task))
        }
        json.decodeFromString(http.execute(http.buildRequest(url)))
    }

    /** 备份内容浏览（版本化任务需传 [version]；目录按 [path] 进入）。 */
    suspend fun backupBrowse(
        task: String,
        version: String = "",
        path: String = "",
        targetIndex: Int = 0,
    ): BackupBrowseResult = io {
        val url = buildString {
            append("/api/backup/browse?task=").append(encode(task))
            append("&version=").append(encode(version))
            append("&path=").append(encode(path))
            append("&targetIndex=").append(targetIndex)
        }
        json.decodeFromString(http.execute(http.buildRequest(url)))
    }

    /** 从备份恢复（后台执行；[paths] 为空 = 整个备份；结果走 `backup.restore` 事件）。 */
    suspend fun backupRestore(
        task: String,
        version: String = "",
        paths: List<String> = emptyList(),
        target: String,
        overwrite: Boolean = false,
        targetIndex: Int = 0,
    ) {
        io {
            val body = json.encodeToString(
                BackupRestoreBody(task, version, paths, target, overwrite, targetIndex)
            )
            http.execute(
                http.buildRequest("/api/backup/restore", "POST", body.toRequestBody(JSON_MEDIA))
            )
            Unit
        }
    }

    /** 从备份下载单个文件的带令牌 URL（供 DownloadManager 附加 Authorization 头）。 */
    fun backupDownloadUrl(
        task: String,
        version: String,
        path: String,
        targetIndex: Int = 0,
    ): String = absolute(
        "/api/backup/download?task=${encode(task)}&version=${encode(version)}" +
            "&path=${encode(path)}&targetIndex=$targetIndex"
    )

    private suspend fun backupPost(path: String, name: String) {
        io {
            val body = json.encodeToString(BackupNameBody(name))
            http.execute(http.buildRequest(path, "POST", body.toRequestBody(JSON_MEDIA)))
            Unit
        }
    }

    // ---------- 存储与磁盘 ----------

    /** 磁盘/挂载点与容量。 */
    suspend fun disks(): List<DiskInfo> = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/disks")))
    }

    /** 磁盘健康汇总（读取后台 SMART 缓存，不阻塞）。 */
    suspend fun storageHealth(): List<StorageHealth> = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/storage/health")))
    }

    /** RAID 只读状态。 */
    suspend fun raidStatus(): RaidStatus = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/storage/raid")))
    }

    /** 单盘 SMART 明细（按需采样，可能较慢）。 */
    suspend fun storageSmart(device: String): SmartInfo = io {
        json.decodeFromString(
            http.execute(http.buildRequest("/api/storage/smart?device=" + encode(device)))
        )
    }

    /** 修改自己设备的别名（owner 或管理员；空串清除别名）。 */
    suspend fun rdeskSetAlias(id: String, alias: String) {
        io {
            http.execute(
                http.buildRequest(
                    "/api/rdesk/alias",
                    "POST",
                    json.encodeToString(RdeskAliasBody(id, alias)).toRequestBody(JSON_MEDIA),
                )
            )
            Unit
        }
    }

    /** 从远控设备注册表移除自己的设备（设备重新上线会自动重新注册）。 */
    suspend fun rdeskDeletePeer(id: String) {
        io {
            http.execute(
                http.buildRequest(
                    "/api/rdesk/peers/delete",
                    "POST",
                    json.encodeToString(RdeskIdsBody(listOf(id))).toRequestBody(JSON_MEDIA),
                )
            )
            Unit
        }
    }

    /** 从当前用户的官方地址簿移除设备（不影响被控端）。 */
    suspend fun rdeskAddressBookDelete(id: String) {
        io {
            http.execute(
                http.buildRequest(
                    "/api/rdesk/addressbook/delete",
                    "POST",
                    json.encodeToString(RdeskIdsBody(listOf(id))).toRequestBody(JSON_MEDIA),
                )
            )
            Unit
        }
    }

    /** 当前用户同步到服务端的官方地址簿 peer（含在线/会话中状态）。 */
    suspend fun rdeskAddressBook(): List<RdeskAddressEntry> = io {
        json.decodeFromString<RdeskAddressBookResponse>(
            http.execute(http.buildRequest("/api/rdesk/addressbook"))
        ).peers
    }

    suspend fun rdeskPeers(): RdeskPeersResponse = io {
        json.decodeFromString(http.execute(http.buildRequest("/api/rdesk/peers")))
    }

    /** 本用户对这些设备的免密凭据；没有则需手输密码。 */
    suspend fun rdeskCredentials(): Map<String, String> = io {
        json.decodeFromString<RdeskCredentialsResponse>(
            http.execute(http.buildRequest("/api/rdesk/credentials"))
        ).credentials
    }

    // ---------- 内部 ----------

    private fun absolute(path: String): String {
        if (path.startsWith("http://") || path.startsWith("https://")) return path
        return http.baseUrl.trimEnd('/') + path
    }

    private fun mountPost(path: String, body: String) {
        mountPostBody(path, body)
    }

    private fun mountPostBody(path: String, body: String): String =
        http.execute(http.buildRequest(path, "POST", body.toRequestBody(JSON_MEDIA)))

    private fun mountId(root: FileRoot): String =
        root.mountId?.toString() ?: root.key.removePrefix("mount:")

    /** 分块上传 offset 冲突（409）时，取出服务端已确认的写入位置。 */
    private fun ApiException.offsetMismatch(): Long? {
        if (code != 409) return null
        val obj = runCatching { json.parseToJsonElement(body) as? JsonObject }.getOrNull() ?: return null
        if ((obj["error"] as? JsonPrimitive)?.content != "offset mismatch") return null
        return (obj["offset"] as? JsonPrimitive)?.content?.toLongOrNull()
    }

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
        const val DEFAULT_CHUNK_SIZE = 4L * 1024 * 1024
        const val CHUNK_RETRIES = 3

        val OCTET_STREAM: MediaType = "application/octet-stream".toMediaType()
        val EMPTY_JSON: RequestBody = "{}".toRequestBody(JSON_MEDIA)
    }
}
