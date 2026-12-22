package com.linas.api

import kotlinx.serialization.Serializable
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull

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

/** `POST /api/refresh`：返回新的剩余秒数与绝对到期时间（秒）。 */
@Serializable
data class RefreshResponse(
    val expiresIn: Long = 0,
    val expireAt: Long = 0,
)

@Serializable
data class ApiError(val error: String = "")

// ---------- 账号安全（密码 / 在线会话 / 两步验证） ----------

/** `GET /api/sessions` 的在线会话条目；[current] = 当前令牌对应会话。 */
@Serializable
data class SessionInfo(
    val id: String = "",
    val user: String = "",
    val role: String = "",
    val ip: String = "",
    val createdAt: Long = 0,
    val lastSeenAt: Long = 0,
    val expiresAt: Long = 0,
    val current: Boolean = false,
)

@Serializable
internal data class PasswordBody(val oldPassword: String, val newPassword: String)

@Serializable
data class TwoFactorStatus(val enabled: Boolean = false)

/** `POST /api/2fa/setup`：待确认的 TOTP 密钥与 otpauth 链接。 */
@Serializable
data class TwoFactorSetup(
    val ok: Boolean = false,
    val secret: String = "",
    val otpauth: String = "",
)

@Serializable
internal data class TwoFactorCodeBody(val code: String)

/** `POST /api/2fa/enable`：启用成功时仅此一次返回恢复码。 */
@Serializable
data class TwoFactorEnableResult(
    val ok: Boolean = false,
    val recoveryCodes: List<String> = emptyList(),
)

@Serializable
internal data class TwoFactorDisableBody(val password: String, val code: String)

// ---------- API 令牌（脚本/第三方客户端用） ----------

/** `GET /api/api-tokens` 的元素（只显示前缀；完整令牌创建时仅返回一次）。 */
@Serializable
data class ApiTokenInfo(
    val id: Long = 0,
    val name: String = "",
    val user: String = "",
    val scope: String = "",
    val prefix: String = "",
    val expiresAt: Long = 0,
    val createdAt: Long = 0,
    val lastUsedAt: Long = 0,
)

/** `POST /api/api-tokens` 的返回（完整令牌只在此时下发）。 */
@Serializable
data class ApiTokenCreated(
    val ok: Boolean = false,
    val token: String = "",
    val scope: String = "",
    val expiresAt: Long = 0,
)

@Serializable
internal data class ApiTokenCreateBody(
    val name: String,
    val scope: String,
    val expiresSec: Long,
)

/** `GET /api/files/roots` 里每项的 `capabilities`（网盘专有能力按根类型开关）。 */
@Serializable
data class RootCapabilities(
    val versions: Boolean = false,
    val trash: Boolean = false,
    val favorites: Boolean = false,
    val index: Boolean = false,
    val quota: Boolean = false,
    val shareLink: Boolean = false,
    val offlineDownload: Boolean = false,
)

/** GET /api/files/roots 的元素。mount:<id> 根需走 /api/mounts/* 接口。 */
@Serializable
data class FileRoot(
    val key: String,
    val label: String = "",
    val kind: String = "",
    val writable: Boolean = false,
    val readOnly: Boolean = false,
    val mountId: Long? = null,
    val capabilities: RootCapabilities? = null,
) {
    val isMount: Boolean get() = key.startsWith("mount:")

    /** 分享链接只认共享名（服务端 `ResolveSharePath`），本地文件夹根不支持。 */
    val canShareLink: Boolean get() = !isMount && (capabilities?.shareLink ?: true)
}

@Serializable
data class FileEntry(
    val name: String,
    val isDir: Boolean = false,
    val size: Long = 0,
    val mtime: Long = 0,
)

/** `GET /api/files/entry`：单条目详情（挂载点由 `/api/mounts/stat` 裁剪填充）。 */
@Serializable
data class FileEntryDetail(
    val name: String = "",
    val path: String = "",
    val root: String = "",
    val share: String = "",
    val owner: String = "",
    val isDir: Boolean = false,
    val size: Long = 0,
    val mtime: Long = 0,
    val version: Long = 0,
    val hash: String = "",
    val favorite: Boolean = false,
    val versionCount: Int = 0,
    val id: Long = 0,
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

// ---------- 文件搜索 / 文件收藏（统一收藏 kind=file） ----------

/** `GET /api/files/search` 的单条（`root` = `@private`，历史共享可能为 `share:名称`）。 */
@Serializable
data class FileSearchHit(
    val name: String = "",
    val path: String = "",
    val root: String = "",
    val share: String = "",
    val isDir: Boolean = false,
    val size: Long = 0,
    val mtime: Long = 0,
)

@Serializable
data class FileSearchResult(
    val query: String = "",
    val total: Long = 0,
    val offset: Int = 0,
    val limit: Int = 0,
    val entries: List<FileSearchHit> = emptyList(),
)

/** `GET /api/mounts/search` 的单条命中（`path` 相对搜索起点；仅本地文件夹挂载支持）。 */
@Serializable
data class MountSearchEntry(
    val name: String = "",
    val path: String = "",
    val isDir: Boolean = false,
    val size: Long = 0,
    val mtime: Long = 0,
)

@Serializable
data class MountSearchResult(
    val mount: Int = 0,
    val name: String = "",
    val query: String = "",
    val total: Long = 0,
    val entries: List<MountSearchEntry> = emptyList(),
)

/** `GET /api/files/favorites?tag=` 的条目（`root` = `@private` / `mount:<id>`）。 */
@Serializable
data class FileFavorite(
    val root: String = "",
    val path: String = "",
    val name: String = "",
    val isDir: Boolean = false,
    val size: Long = 0,
    val mtime: Long = 0,
    val at: Long = 0,
    val tags: List<String> = emptyList(),
    val exists: Boolean = true,
)

@Serializable
data class FileFavorites(val entries: List<FileFavorite> = emptyList())

@Serializable
internal data class FileFavoriteBody(
    val favorite: Boolean,
    val tags: List<String> = emptyList(),
)

// ---------- 文件历史版本（网盘等 capabilities.versions=true 的根） ----------

@Serializable
data class FileVersion(
    val version: Long = 0,
    val size: Long = 0,
    val createdAt: Long = 0,
    val hash: String = "",
    val reason: String = "",
    val createdBy: String = "",
)

@Serializable
data class FileVersionList(
    val share: String = "",
    val path: String = "",
    val currentVersion: Long = 0,
    val versions: List<FileVersion> = emptyList(),
)

@Serializable
internal data class RestoreVersionBody(val version: Long)

// ---------- 分块上传（断点续传） ----------

/** `POST /api/files/upload/init`：服务端返回它实际采用的 `chunkSize` 与起始 `offset`。 */
@Serializable
data class UploadInit(
    val ok: Boolean = false,
    val uploadId: String = "",
    val chunkSize: Long = 0,
    val offset: Long = 0,
    val expiresAt: Long = 0,
)

@Serializable
internal data class UploadInitBody(
    val share: String,
    val path: String,
    val size: Long,
    val chunkSize: Long,
)

/** 续传已有分块会话：会话 id、实际分块大小与客户端记录的已确认位置。 */
data class UploadResume(
    val uploadId: String,
    val chunkSize: Long,
    val offset: Long,
)

/** `PATCH /api/files/upload/{id}?offset=` 的结果；`offset` 是服务端已确认的写入位置。 */
@Serializable
data class UploadChunk(
    val ok: Boolean = false,
    val offset: Long = 0,
    val size: Long = 0,
)

/** `POST /api/files/upload/{id}/complete` 的结果（服务端会自行计算 SHA-256）。 */
@Serializable
data class UploadComplete(
    val ok: Boolean = false,
    val size: Long = 0,
    val hash: String = "",
    val version: Long = 0,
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

/** `GET /api/mounts` 的一条挂载（普通用户只在自己的外站挂载上拿到 config）。 */
@Serializable
data class MountEntry(
    val id: Int = 0,
    val name: String = "",
    val mountPath: String = "",
    val driver: String = "",
    val readOnly: Boolean = false,
    val enabled: Boolean = true,
    val sort: Int = 0,
    val config: String = "",
)

/** `POST /api/mounts` / `/api/mounts/update`：config 为驱动配置的 JSON 字符串。 */
@Serializable
data class MountBody(
    val id: Int = 0,
    val name: String,
    val mountPath: String,
    val driver: String,
    val config: String,
    val readOnly: Int = 0,
    val enabled: Int = 1,
    val sort: Int = 0,
)

/** `POST /api/mounts/test`：连接测试结果。 */
@Serializable
data class MountTestResult(val ok: Boolean = false, val detail: String = "")

/** `GET /api/shares`（普通用户只读视图）：当前用户可访问的协议共享。 */
@Serializable
data class ShareTarget(
    val id: Int = 0,
    val name: String = "",
    val protocol: String = "",
    val canRead: Boolean = false,
    val canWrite: Boolean = false,
    val smbEncrypt: Boolean = false,
    val guestOk: Boolean = false,
    val guestWrite: Boolean = false,
    val pathExists: Boolean = true,
)

/** `POST /api/mounts/{aliyun,baidu,quark}/token`：授权码换取的令牌（accessToken 可选）。 */
@Serializable
data class MountTokenResult(
    val refreshToken: String = "",
    val accessToken: String = "",
    val expiresIn: Double = 0.0,
)

/** `POST /api/mounts/quark/agent/start`：夸克公共应用授权会话（url 为夸克授权页）。 */
@Serializable
data class QuarkAgentStartResult(
    val session: String = "",
    val url: String = "",
    val deviceId: String = "",
)

/** `GET /api/mounts/quark/agent/poll?session=`：status = waiting|ok|expired|error。 */
@Serializable
data class QuarkAgentPollResult(
    val status: String = "",
    val refreshToken: String = "",
    val accessToken: String = "",
    val deviceId: String = "",
    val detail: String = "",
)

@Serializable
internal data class AliyunTokenBody(
    val clientId: String,
    val clientSecret: String,
    val code: String,
    val redirectUri: String,
)

@Serializable
internal data class BaiduTokenBody(
    val appKey: String,
    val secretKey: String,
    val code: String,
)

@Serializable
internal data class QuarkTokenBody(
    val appId: String,
    val signKey: String,
    val code: String,
    val redirectUri: String,
)

@Serializable
internal data class MountTestBody(val id: Int)

@Serializable
internal data class MountRef(val mount: Int, val path: String)

@Serializable
internal data class MountRename(val mount: Int, val path: String, val newName: String)

@Serializable
internal data class RenameBody(val newName: String)

/** `GET /api/files/stats`：目录的递归统计（文件数/子目录数/总字节）。 */
@Serializable
data class FsStats(
    val share: String = "",
    val files: Long = 0,
    val dirs: Long = 0,
    val bytes: Long = 0,
)

/** `GET /api/files/activity` 的一条变更（op = create/update/delete/move/restore/trash/purge）。 */
@Serializable
data class FsChange(
    val seq: Long = 0,
    val op: String = "",
    val path: String = "",
    val oldPath: String? = null,
    val source: String = "",
    val version: Long = 0,
    val size: Long = 0,
    val ts: Long = 0,
)

@Serializable
internal data class FsActivity(val changes: List<FsChange> = emptyList())

/** `POST /api/files/move`：`from`/`to` 都是 share 内相对路径。 */
@Serializable
internal data class MoveBody(val from: String, val to: String)

// ---------- 相册 ----------

/** `GET /api/media?kind=image` 的元素（`thumb` 是服务端缩略图的绝对路径）。 */
@Serializable
data class MediaItem(
    val path: String = "",
    val name: String = "",
    val format: String = "",
    val kind: String = "",
    val size: Long = 0,
    /** 原始宽高（已按 EXIF 方向校正；老记录缺失时为 0）。 */
    val width: Int = 0,
    val height: Int = 0,
    val mtime: Long = 0,
    val taken: Long = 0,
    val duration: Long = 0,
    val thumb: String? = null,
    val favorite: Boolean = false,
    /** 收藏列表会带上标签；媒体列表通常为空。 */
    val tags: List<String> = emptyList(),
    /** 有 GPS 时下发（0,0 = 没有）。 */
    val latitude: Double = 0.0,
    val longitude: Double = 0.0,
    /** AI 标注回来的标签（服务端有标注时才有）。 */
    val ai: List<String> = emptyList(),
)

@Serializable
data class MediaLib(
    val id: Long = 0,
    val name: String = "",
    val kind: String = "",
    val count: Long = 0,
)

/** `POST /api/media/libs/folder`：在外部图库内创建文件夹（可含子路径）。 */
@Serializable
internal data class MediaLibFolderBody(val lib: Long, val name: String)

/** 媒体分页：总数来自响应头 `X-Total-Count`。 */
data class MediaPage(val items: List<MediaItem>, val total: Long)

/** `GET /api/media/albums?by=` 的分组（date=YYYY-MM / day=YYYY-MM-DD / place / format / path / object…）。 */
@Serializable
data class MediaAlbum(
    val key: String = "",
    val label: String = "",
    val count: Long = 0,
    val from: Long = 0,
    val to: Long = 0,
    val cover: String? = null,
    val coverThumb: String? = null,
)

/** `/api/media/people`：人脸聚类出的人物。 */
@Serializable
data class MediaPerson(
    val id: Long = 0,
    val key: String = "",
    val name: String = "",
    val count: Long = 0,
    val cover: String? = null,
    val coverThumb: String? = null,
)

@Serializable
data class MediaFavorites(val entries: List<MediaItem> = emptyList())

@Serializable
internal data class MediaFavoriteBody(
    val path: String,
    val favorite: Boolean,
    /** null = 沿用已有标签；空数组 = 归入「默认」。 */
    val tags: List<String>? = null,
)

/** `POST /api/media/batch` 的返回（`failed` 是无权限/写入失败的路径）。 */
@Serializable
data class MediaBatchResult(
    val ok: Boolean = false,
    val action: String = "",
    val updated: Int = 0,
    val failed: List<String> = emptyList(),
)

@Serializable
internal data class MediaBatchBody(
    val action: String,
    val paths: List<String>,
    /** 仅 favorite 生效；null = 服务端用「默认」标签。 */
    val tags: List<String>? = null,
)

/** `POST /api/media/people/<id>`：人物改名 / 合并。 */
@Serializable
internal data class PersonRenameBody(val name: String)

@Serializable
internal data class PersonMergeBody(val mergeInto: Long)

/** `GET /api/media/remux`：进行中的转封装/压缩任务（值为源文件绝对路径）。 */
@Serializable
data class RemuxActive(val active: List<String> = emptyList())

/** `POST /api/media/remux`：默认只重排容器；`compress=true` 时用 H.264+AAC 重编码。 */
@Serializable
internal data class RemuxBody(
    val path: String,
    val compress: Boolean = false,
    val maxHeight: Int = 720,
    val videoBitrateKbps: Int = 2000,
    val audioBitrateKbps: Int = 128,
)

/** `GET /api/favorites/tags?kind=` 的元素。 */
@Serializable
data class FavoriteTag(val tag: String = "", val count: Long = 0)

// ---------- 影视 / 音乐 ----------

@Serializable
data class VideoPage(val total: Long = 0, val items: List<VideoItem> = emptyList())

/** `/api/videos/paths`：当前用户可见的库路径与条目数（电影/剧集分开计数）。 */
@Serializable
data class VideoPath(
    val path: String = "",
    val count: Long = 0,
    val movies: Long = 0,
    val episodes: Long = 0,
    val kind: String = "",
)

/** `/api/videos/status`：库扫描进度与条目数（movies/episodes 是全库统计）。 */
@Serializable
data class VideoStatus(
    val scanning: Boolean = false,
    val progress: Int = 0,
    val movies: Long = 0,
    val episodes: Long = 0,
    val roots: Int = 0,
)

/** `GET /api/videos/scrape/status`：在线刮削是否启用/进行中/进度/最近错误。 */
@Serializable
data class VideoScrapeStatus(
    val enabled: Boolean = false,
    val provider: String = "",
    val running: Boolean = false,
    val total: Int = 0,
    val done: Int = 0,
    val failed: Int = 0,
    val lastError: String? = null,
)

@Serializable
internal data class VideoScrapeBody(
    val missingOnly: Boolean = true,
    val limit: Int = 200,
)

/** `/api/videos/scrape/search` 候选项（TMDB）。 */
@Serializable
data class ScrapeCandidate(
    val id: Long = 0,
    val title: String = "",
    val originalTitle: String? = null,
    val year: Int = 0,
    val overview: String? = null,
    val rating: Double = 0.0,
    val posterUrl: String? = null,
)

/** `/api/videos/scrape/apply`：`updated` 是被更新的条目数（剧集=整剧集数）。 */
@Serializable
data class ScrapeApplyResult(
    val ok: Boolean = false,
    val updated: Int = 0,
)

@Serializable
internal data class ScrapeIdBody(val id: Long)

@Serializable
internal data class ScrapeApplyBody(val id: Long, val tmdbId: Long)

/** `/api/videos/discover`：TMDB 演职员 / 预告片 / 相似推荐（按需查询，不落库）。 */
@Serializable
data class DiscoverCast(val name: String = "", val role: String = "")

@Serializable
data class DiscoverTrailer(val name: String = "", val url: String = "")

@Serializable
data class DiscoverSimilar(
    val id: Long = 0,
    val title: String = "",
    val year: Int = 0,
    val rating: Double = 0.0,
    val poster: String? = null,
)

@Serializable
data class VideoDiscover(
    val cast: List<DiscoverCast> = emptyList(),
    val trailer: DiscoverTrailer? = null,
    val similar: List<DiscoverSimilar> = emptyList(),
)

/** `/api/videos/facets`：库里出现过的类型与年份（影视才有，音乐为空）。 */
@Serializable
data class VideoFacets(
    val genres: List<String> = emptyList(),
    val years: List<Int> = emptyList(),
)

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
    /** 音乐条目是否已有歌词（库里存的或同名 .lrc）；播放器仍会现取。 */
    val hasLyrics: Boolean = false,
)

/** `/api/videos/albums?by=album|artist` 的元素（接口返回 JSON 数组）。 */
@Serializable
data class AudioAlbum(
    val key: String = "",
    /** 未打标签时服务端已改成「未分类」/「未知歌手」。 */
    val name: String = "",
    val artist: String = "",
    val trackCount: Long = 0,
    val hasPoster: Boolean = false,
    /** 该分组里第一张带封面曲目的 id；0 = 无封面。 */
    val coverId: Long = 0,
)

/** `/api/videos/lyrics?id=` 与 `/api/videos/lyrics/scrape` 的返回。 */
@Serializable
data class AudioLyrics(
    val id: Long = 0,
    val lyrics: String = "",
    /** file / netease 等；空 = 没有歌词。 */
    val source: String = "",
)

@Serializable
internal data class ScrapeLyricsBody(val id: Long)

/** `/api/videos/item` 的外挂/内嵌字幕条目（服务端统一转成 WebVTT）。 */
@Serializable
data class SubtitleTrack(
    /** `file` = 外挂字幕；`embedded` = 容器内嵌文本字幕。 */
    val kind: String = "",
    val index: Int = -1,
    val track: Int = -1,
    val name: String = "",
    val lang: String = "",
    val format: String = "",
    /** 图形字幕（PGS/VobSub）无法转文本时为 false。 */
    val webPlayable: Boolean = false,
    /** 相对路径，已带 `index=` 或 `track=`。 */
    val url: String = "",
)

/** 容器内音轨（`ffprobe` 探测）。 */
@Serializable
data class AudioTrack(
    val streamIndex: Int = 0,
    val codec: String = "",
    val language: String = "",
    val title: String = "",
    val channels: Int = 0,
    val sampleRate: Int = 0,
    val browserSupported: Boolean = true,
)

/** `/api/videos/item` 详情里播放器需要的部分。 */
@Serializable
data class VideoDetail(
    val id: Long = 0,
    val kind: String = "",
    val title: String = "",
    val subtitles: List<SubtitleTrack> = emptyList(),
    val audioTracks: List<AudioTrack> = emptyList(),
    /** 默认音轨是 TrueHD/DTS/AC3 等浏览器解不了的编码。 */
    val audioUnsupported: Boolean = false,
    val durationSec: Double = 0.0,
    val positionMs: Long? = null,
    val watched: Boolean = false,
    /** 当前条目是否在我的片单里。 */
    val watchlisted: Boolean = false,
    /** 剧集下一集（服务端按季/集计算的 id 与 `S01E02` 标签）。 */
    val nextEpisodeId: Long? = null,
    val nextEpisodeLabel: String? = null,
)

/** 服务端用 `JsonUint` 读 `add`（只认数字/数字字符串，布尔会被当成 0），所以发 1/0。 */
@Serializable
internal data class WatchlistBody(val id: Long, val add: Int)

@Serializable
internal data class SeriesWatchlistBody(val seriesKey: String, val add: Int)

/** `/api/videos/series` 的剧集汇总卡片（服务端返回 JSON 数组）。 */
@Serializable
data class SeriesItem(
    val key: String = "",
    val name: String = "",
    val episodeCount: Long = 0,
    val seasonCount: Int = 0,
    val latestAdded: Long = 0,
    val rating: Double = 0.0,
    val hasPoster: Boolean = false,
    val posterUrl: String = "",
)

/** `/api/videos/series/<key>` 的详情与全部集（含本人进度）。 */
@Serializable
data class SeriesDetail(
    val key: String = "",
    val name: String = "",
    val watchlisted: Boolean = false,
    val plot: String? = null,
    val genres: String? = null,
    val rating: Double = 0.0,
    val year: Int = 0,
    val nextEpisodeId: Long? = null,
    val episodes: List<VideoItem> = emptyList(),
)

@Serializable
internal data class ProgressBody(
    val id: Long,
    val kind: String,
    val positionMs: Long,
    val durationMs: Long,
    val watched: Boolean = false,
)

// ---------- 离线下载 ----------

/** `GET /api/downloads/roots` 的可选目标位置（key 形如 `@private`、`share:名称`、`mount:2`）。 */
@Serializable
data class DownloadRootInfo(
    val key: String,
    val label: String = "",
    val writable: Boolean = false,
    val freeBytes: Long = 0,
    val capacityBytes: Long = 0,
)

@Serializable
data class DownloadRoots(
    val enabled: Boolean = false,
    val bt: Boolean = false,
    val engineReady: Boolean = false,
    val roots: List<DownloadRootInfo> = emptyList(),
)

/**
 * 下载任务。`progress` 是千分比（0–1000，除以 10 得到百分比）；
 * 速率单位是字节/秒。
 */
@Serializable
data class DownloadTask(
    val id: Long = 0,
    val kind: String = "",
    val name: String = "",
    val status: String = "",
    val destRoot: String = "",
    val destPath: String = "",
    val progress: Double = 0.0,
    val totalBytes: Long = 0,
    val downloadedBytes: Long = 0,
    val uploadRate: Long = 0,
    val downloadRate: Long = 0,
    val etaSeconds: Long = 0,
    val ratio: Double = 0.0,
    val source: String = "",
    val finalPath: String? = null,
    val error: String? = null,
    val createdAt: Long = 0,
    val finishedAt: Long = 0,
    val updatedAt: Long = 0,
) {
    val active: Boolean
        get() = status == "queued" || status == "fetching_metadata" ||
            status == "downloading" || status == "moving"

    /** 千分比 → 0–100 的百分比。 */
    val percent: Float get() = (progress / 10.0).toFloat().coerceIn(0f, 100f)
}

/** `POST /api/downloads/batch`：action = pause / resume / clear。 */
@Serializable
internal data class DownloadBatchBody(
    val action: String,
    val status: String = "",
    val deleteData: Boolean = false,
)

@Serializable
data class DownloadBatchResult(val action: String = "", val affected: Int = 0)

/** `GET /api/downloads/{id}` 的 BT 文件项（索引用于 `POST files` 的 selected）。 */
@Serializable
data class DownloadFileEntry(
    val index: Int = 0,
    val path: String = "",
    val size: Long = 0,
    val downloaded: Long = 0,
    val selected: Boolean = true,
)

@Serializable
data class DownloadPeer(
    val address: String = "",
    val client: String = "",
    val downloadRate: Long = 0,
    val uploadRate: Long = 0,
    val downloaded: Long = 0,
    val uploaded: Long = 0,
    val progress: Double = 0.0,
    val seed: Boolean = false,
)

/**
 * 任务详情：列表字段之外还有完整来源、暂存路径、文件清单、tracker/peer（BT 在线时）
 * 以及单任务限速（字节/秒，0 = 回落到全局）。
 */
@Serializable
data class DownloadDetail(
    val id: Long = 0,
    val kind: String = "",
    val name: String = "",
    val status: String = "",
    val destRoot: String = "",
    val destPath: String = "",
    val progress: Double = 0.0,
    val totalBytes: Long = 0,
    val downloadedBytes: Long = 0,
    val uploadedBytes: Long = 0,
    val downloadRate: Long = 0,
    val uploadRate: Long = 0,
    val etaSeconds: Long = 0,
    val ratio: Double = 0.0,
    val source: String = "",
    val finalPath: String? = null,
    val stagingPath: String = "",
    val error: String? = null,
    val createdAt: Long = 0,
    val startedAt: Long = 0,
    val finishedAt: Long = 0,
    val updatedAt: Long = 0,
    val downloadLimit: Long = 0,
    val uploadLimit: Long = 0,
    val seedRatioLimit: Double = -1.0,
    val seedTimeLimit: Double = -1.0,
    val userAgent: String? = null,
    val referer: String? = null,
    val sha256: String? = null,
    val infoHash: String? = null,
    val btState: String = "",
    val seeding: Boolean = false,
    val files: List<DownloadFileEntry> = emptyList(),
    val peers: List<DownloadPeer> = emptyList(),
    val trackers: List<String> = emptyList(),
) {
    val active: Boolean
        get() = status == "queued" || status == "fetching_metadata" ||
            status == "downloading" || status == "moving"

    /** 千分比 → 0–100 的百分比。 */
    val percent: Float get() = (progress / 10.0).toFloat().coerceIn(0f, 100f)
}

/** `POST /api/downloads/{id}/limits`：字节/秒，0 = 回落到全局。 */
@Serializable
internal data class DownloadLimitsBody(val downloadLimit: Long, val uploadLimit: Long)

/** `POST /api/downloads/{id}/files`：BT 文件索引（未列入的视为不下载）。 */
@Serializable
internal data class DownloadFilesBody(val selected: List<Int>)

@Serializable
data class DownloadPage(
    val enabled: Boolean = false,
    val bt: Boolean = false,
    val engineReady: Boolean = false,
    val active: Int = 0,
    val total: Int = 0,
    val tasks: List<DownloadTask> = emptyList(),
)

@Serializable
internal data class DownloadCreated(val id: Long = 0)

@Serializable
internal data class DownloadDest(val root: String, val path: String = "")

@Serializable
internal data class DownloadOptions(
    val paused: Boolean = false,
    val sequential: Boolean = false,
    val downloadLimit: Long = 0,
    val uploadLimit: Long = 0,
    val seedAfterComplete: Boolean = false,
    /** 做种分享率上限：null = 沿用服务端全局，0 = 不按分享率限制。 */
    val seedRatioLimit: Double? = null,
    /** 做种时长上限（秒）：null = 沿用服务端全局，0 = 不按时间限制。 */
    val seedTimeLimit: Int? = null,
    val userAgent: String = "",
    val referer: String = "",
    val sha256: String = "",
)

@Serializable
internal data class DownloadCreateBody(
    val kind: String,
    val source: String,
    val dest: DownloadDest,
    val options: DownloadOptions,
)

// ---------- 分享链接 ----------

@Serializable
data class ShareLink(
    val id: Long = 0,
    val token: String = "",
    /** 相对地址，如 `/s/<token>`；完整地址由 [LinasApi.shareUrl] 拼。 */
    val url: String = "",
    val share: String = "",
    val path: String = "",
    val hasPassword: Boolean = false,
    val expiresAt: Long = 0,
    val createdBy: String = "",
    val createdAt: Long = 0,
    val downloads: Long = 0,
    val enabled: Boolean = true,
)

@Serializable
data class ShareLinkCreated(
    val ok: Boolean = false,
    val token: String = "",
    val url: String = "",
    val expiresAt: Long = 0,
    val hasPassword: Boolean = false,
)

@Serializable
internal data class ShareLinkBody(
    val share: String,
    val path: String,
    val password: String = "",
    val expiresSec: Long = 0,
)

/** `/api/mounts/links`：挂载点免登录分享链接（[expireAt] 为 0 表示永久，[maxDownloads] 0 表示不限）。 */
@Serializable
data class MountShareLink(
    val token: String = "",
    val mount: Long = 0,
    val path: String = "",
    val expireAt: Long = 0,
    val maxDownloads: Int = 0,
    val downloads: Int = 0,
    val createdBy: String = "",
    val url: String = "",
)

@Serializable
data class MountShareLinkCreated(
    val token: String = "",
    val url: String = "",
)

@Serializable
internal data class MountShareLinkBody(
    val mount: Long,
    val path: String,
    val password: String = "",
    val expireSec: Long = 0,
    val maxDownloads: Int = 0,
)

/** `/api/mounts/tasks`：挂载点离线下载任务（status = queued/running/done/failed/cancelled）。 */
@Serializable
data class MountTask(
    val id: Long = 0,
    val url: String = "",
    val mount: Long = 0,
    val path: String = "",
    val status: String = "",
    val downloaded: Long = 0,
    val total: Long = 0,
    val error: String = "",
    val createdBy: String = "",
)

@Serializable
internal data class MountTaskBody(
    val url: String,
    val mount: Long,
    val path: String,
)

@Serializable
internal data class MountTaskCancelBody(val id: Long)

/** `/api/mounts/save` POST 返回：转存任务已创建（后台执行，轮询 `/api/mounts/save?id=`）。 */
@Serializable
data class MountSaveCreated(
    val id: String = "",
    val name: String = "",
    val path: String = "",
    val target: String = "",
)

/** `/api/mounts/push` POST 返回的每个上传任务。 */
@Serializable
data class MountPushJob(
    val id: String = "",
    val name: String = "",
)

@Serializable
data class MountPushResult(
    val jobs: List<MountPushJob> = emptyList(),
)

/** `/api/mounts/save/tasks`：转存/上传任务（kind = save/push，state = running/done/failed）。 */
@Serializable
data class MountSaveJob(
    val id: String = "",
    val kind: String = "",
    val name: String = "",
    val source: String = "",
    val target: String = "",
    val path: String = "",
    val state: String = "",
    val doneBytes: Long = 0,
    val totalBytes: Long = 0,
    val error: String = "",
    val createdAt: Long = 0,
    val updatedAt: Long = 0,
)

@Serializable
internal data class MountSaveTasks(val tasks: List<MountSaveJob> = emptyList())

@Serializable
internal data class MountSaveBody(
    val mount: Long,
    val path: String,
    val root: String,
    val dir: String = "",
)

@Serializable
internal data class MountPushBody(
    val mount: Long,
    val path: String,
    val root: String,
    val paths: List<String>,
)

/** 跨/同挂载点复制或移动（`/api/mounts/copy`）。 */
@Serializable
internal data class MountCopyBody(
    val mount: Long,
    val from: String,
    val to: String,
    val fromMount: Long? = null,
    val toMount: Long? = null,
    val move: Boolean = false,
)

// ---------- 回收站 ----------

/**
 * 回收站条目。`id` 是删除批次名（`YYYYMMDD-HHMMSS[-N]`），还原/彻底删除都要带上它；
 * `path` 是删除前的相对路径。`share` 只在跨根汇总 `/api/trash/all` 里返回。
 */
@Serializable
data class TrashEntry(
    val id: String = "",
    val path: String = "",
    val share: String = "",
    val isDir: Boolean = false,
    val size: Long = 0,
    val ts: Long = 0,
    val writable: Boolean = false,
)

/**
 * `GET /api/trash/all`：网盘 + 当前用户可读共享的跨根汇总（最多 1000 条，按时间倒序）。
 * `mount:` 本地文件夹没有回收站，不在其中。
 */
@Serializable
data class TrashAll(
    val enabled: Boolean = true,
    val entries: List<TrashEntry> = emptyList(),
)

@Serializable
internal data class TrashIdBody(val id: String)

// ---------- 远程桌面（/api/rdesk/*） ----------

/** `GET /api/rdesk/peers`：普通用户只拿到 owner 是自己的设备。 */
@Serializable
data class RdeskPeersResponse(
    val peers: List<RdeskPeer> = emptyList(),
    val sessions: List<RdeskSessionInfo> = emptyList(),
)

@Serializable
data class RdeskPeer(
    val id: String = "",
    val ip: String = "",
    val alias: String = "",
    val owner: String = "",
    val lastSeen: Long = 0,
    val online: Boolean = false,
    val busy: Boolean = false,
) {
    /** 列表标题：优先用户设的别名，其次设备 ID。 */
    val title: String get() = alias.ifEmpty { id }
}

/** `GET /api/rdesk/addressbook`：当前用户同步到服务端的官方地址簿 peer。 */
@Serializable
data class RdeskAddressEntry(
    val id: String = "",
    val alias: String = "",
    val username: String = "",
    val hostname: String = "",
    val platform: String = "",
    val note: String = "",
    val tags: List<String> = emptyList(),
    val lastSeen: Long = 0,
    val online: Boolean = false,
    val busy: Boolean = false,
) {
    val title: String get() = alias.ifEmpty { hostname.ifEmpty { id } }

    /** 复用设备列表行的展示/连接结构（地址簿不暴露 ip）。 */
    fun asPeer(): RdeskPeer = RdeskPeer(
        id = id,
        alias = alias.ifEmpty { hostname.ifEmpty { username } },
        lastSeen = lastSeen,
        online = online,
        busy = busy,
    )
}

@Serializable
data class RdeskAddressBookResponse(
    val peers: List<RdeskAddressEntry> = emptyList(),
)

/** `POST /api/rdesk/alias`：修改自己的设备别名（空串 = 清除）。 */
@Serializable
internal data class RdeskAliasBody(val id: String, val alias: String)

/** `POST /api/rdesk/peers/delete` 与 `/api/rdesk/addressbook/delete`：一次移除的设备 id。 */
@Serializable
internal data class RdeskIdsBody(val ids: List<String>)

/** 正被远控的设备（`sessions` 数组，5 秒粒度快照）。 */
@Serializable
data class RdeskSessionInfo(
    val peerId: String = "",
    val requester: String = "",
    val started: Long = 0,
)

/** `GET /api/rdesk/credentials`：`{credentials: {peerId: hashB64}}`（当前用户私有）。 */
@Serializable
data class RdeskCredentialsResponse(val credentials: Map<String, String> = emptyMap())

// ---------- 服务器信息与健康（/api/system、/api/health） ----------

/** `GET /api/health`（公开）：状态、问题/警告、数据库缓存检查与模块/媒体计数。 */
@Serializable
data class ServerHealth(
    val app: String = "",
    val version: String = "",
    val uptime: Long = 0,
    val modules: List<String> = emptyList(),
    val media: Long = 0,
    val status: String = "ok",
    val issues: List<String> = emptyList(),
    val warnings: List<String> = emptyList(),
    val db: HealthDb = HealthDb(),
)

@Serializable
data class HealthDb(
    val ok: Boolean = true,
    val quickCheck: String = "",
    val checkedAt: Long = 0,
    val missingThumbs: Long = 0,
    val thumbsChecked: Long = 0,
    val thumbsCheckedAt: Long = 0,
)

/** `GET /api/media/config`：普通用户拿到收件箱共享名与自动整理开关（服务器路径仅管理员）。 */
@Serializable
data class MediaConfig(
    val inboxShare: String = "",
    val autoOrganize: Boolean = false,
)

/** `GET /api/system`：普通用户拿到基本信息子集（配置/磁盘/模块细节仅管理员）。 */
@Serializable
data class SystemInfo(
    val app: String = "",
    val version: String = "",
    val uptime: Long = 0,
    val host: String = "",
    val port: Int = 0,
    val scheme: String = "",
    val tls: Boolean = false,
    val authRequired: Boolean = true,
    val user: String = "",
    val runtime: SystemRuntime = SystemRuntime(),
)

@Serializable
data class SystemRuntime(val media: Long = 0)

// ---------- 服务器备份（/api/backup/*） ----------

/** `GET /api/backup/tasks` 的元素（普通用户可查看/执行/取消/校验，增删改仅管理员）。 */
@Serializable
data class BackupTaskItem(
    val id: Long = 0,
    val name: String = "",
    val source: String = "",
    val target: String = "",
    val interval: Int = 3600,
    val mirror: Boolean = false,
    val snapshot: Boolean = false,
    val keepCount: Int = 0,
    val retryCount: Int = 0,
    val retryDelaySec: Int = 60,
    val maxBytesPerSec: Long = 0,
    val retries: Int = 0,
    val enabled: Boolean = true,
    val running: Boolean = false,
    val verifying: Boolean = false,
    val runFiles: Long = 0,
    val runBytes: Long = 0,
    val runCurrent: String = "",
    val cancelling: Boolean = false,
    val lastRun: Long = 0,
    val lastDurationMs: Long = 0,
    val copied: Long = 0,
    val deleted: Long = 0,
    val skipped: Long = 0,
    val bytes: Long = 0,
    val verified: Long = 0,
    val verify: Boolean = false,
    val error: String? = null,
)

/** `GET /api/backup/history?task=` 的元素。 */
@Serializable
data class BackupHistoryItem(
    val id: Long = 0,
    val task: String = "",
    val started: Long = 0,
    val finished: Long = 0,
    val ok: Boolean = false,
    val copied: Long = 0,
    val skipped: Long = 0,
    val deleted: Long = 0,
    val verified: Long = 0,
    val bytes: Long = 0,
    val error: String = "",
)

/** `GET /api/backup/verify?name=` 的当前/最近校验结果（历史元素不含 found/running）。 */
@Serializable
data class BackupVerifyStatus(
    val task: String = "",
    val found: Boolean = false,
    val running: Boolean = false,
    val okAll: Boolean = true,
    val started: Long = 0,
    val finished: Long = 0,
    val durationMs: Long = 0,
    val total: Long = 0,
    val checked: Long = 0,
    val ok: Long = 0,
    val mismatch: Long = 0,
    val missing: Long = 0,
    val sizeMismatch: Long = 0,
    val noDigest: Long = 0,
    val unreadable: Long = 0,
    val extra: Long = 0,
    val badBlocks: Long = 0,
    val blockChecked: Long = 0,
    val blockNoDigest: Long = 0,
    val blockSize: Long = 0,
    val bytes: Long = 0,
    val problemsTruncated: Long = 0,
    val error: String = "",
    val problems: List<String> = emptyList(),
)

/** `POST /api/backup/run|cancel|verify` 统一请求体。 */
@Serializable
internal data class BackupNameBody(val name: String)

/** `GET /api/backup/browse?task=&version=&path=&targetIndex=`：备份内容浏览。 */
@Serializable
data class BackupBrowseResult(
    val task: String = "",
    val version: String = "",
    val path: String = "",
    val targetIndex: Int = 0,
    val versions: List<String> = emptyList(),
    val needsVersion: Boolean = false,
    val entries: List<FileEntry> = emptyList(),
    val error: String = "",
)

/** `POST /api/backup/restore`：空 paths = 整个备份。 */
@Serializable
internal data class BackupRestoreBody(
    val task: String,
    val version: String = "",
    val paths: List<String> = emptyList(),
    val target: String,
    val overwrite: Boolean = false,
    val targetIndex: Int = 0,
)

// ---------- 存储与磁盘（/api/disks、/api/storage/*） ----------

/** `GET /api/disks`：磁盘/挂载点与容量。 */
@Serializable
data class DiskInfo(
    val name: String = "",
    val mountPoint: String = "",
    val fsType: String = "",
    val total: Long = 0,
    val free: Long = 0,
    val removable: Boolean = false,
) {
    val used: Long get() = (total - free).coerceAtLeast(0)
    val usedFraction: Float get() = if (total > 0) used.toFloat() / total else 0f
}

/** `GET /api/storage/health`：单盘 SMART 缓存摘要。 */
@Serializable
data class StorageHealth(
    val device: String = "",
    val mountPoint: String = "",
    val available: Boolean = false,
    val health: String = "UNKNOWN",
    val detail: String = "",
    val temperature: Int? = null,
    val reallocatedSectors: Long? = null,
    val pendingSectors: Long? = null,
)

/** `GET /api/storage/smart?device=`：按需采样的 SMART 明细。 */
@Serializable
data class SmartInfo(
    val device: String = "",
    val available: Boolean = false,
    val health: String = "",
    val detail: String = "",
    val temperature: Int? = null,
    val powerOnHours: Long? = null,
    val reallocatedSectors: Long? = null,
    val pendingSectors: Long? = null,
    val mediaErrors: Long? = null,
    val model: String = "",
)

/** `GET /api/storage/raid`：只读 RAID 状态（解析 /proc/mdstat + mdadm）。 */
@Serializable
data class RaidArray(
    val name: String = "",
    val level: String = "",
    val status: String = "",
    val totalDevices: Int = 0,
    val activeDevices: Int = 0,
    val detail: String = "",
)

@Serializable
data class RaidStatus(
    val count: Int = 0,
    val note: String = "",
    val arrays: List<RaidArray> = emptyList(),
)

// ---------- WebSocket 事件 ----------

/** `/ws` 推送：`{"topic":"download.task","data":{...}}`。 */
@Serializable
data class WsEvent(
    val topic: String = "",
    val data: JsonObject = JsonObject(emptyMap()),
) {
    /** 便捷读取 data 里的字符串字段；缺失时返回 null。 */
    fun string(key: String): String? =
        (data[key] as? JsonPrimitive)?.takeIf { it.isString }?.content

    fun long(key: String): Long? =
        (data[key] as? JsonPrimitive)?.content?.toLongOrNull()

    /** 读取 JSON 布尔字段（`true`/`false`）；字符串或其它类型返回 null。 */
    fun bool(key: String): Boolean? =
        (data[key] as? JsonPrimitive)?.takeIf { !it.isString }?.booleanOrNull
}
