package com.linas.client.ui.files

/** 本机持久化的未完成分块上传（服务端会话 24 小时过期）。 */
internal data class PendingUpload(
    val uploadId: String,
    val rootKey: String,
    /** 目标文件相对根路径（含文件名）。 */
    val path: String,
    val name: String,
    val size: Long,
    val chunkSize: Long,
    /** 客户端最后确认的服务端 offset。 */
    val offset: Long,
    /** 服务端会话过期时间（秒级时间戳）。 */
    val expiresAt: Long,
    val uri: String,
) {
    fun isUsable(nowSec: Long): Boolean =
        uploadId.isNotBlank() && rootKey.isNotBlank() && path.isNotBlank() &&
            name.isNotBlank() && uri.isNotBlank() && size > 0 && chunkSize > 0 &&
            offset in 0L..size && expiresAt > nowSec
}
