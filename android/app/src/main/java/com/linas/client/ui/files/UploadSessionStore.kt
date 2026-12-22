package com.linas.client.ui.files

import android.content.Context
import android.content.Intent
import android.net.Uri

/** 单个未完成分块上传的本地存储；成功后清理，失败可跨进程继续。 */
internal class UploadSessionStore(context: Context) {
    private val app = context.applicationContext
    private val prefs = app.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    fun load(nowSec: Long = System.currentTimeMillis() / 1000): PendingUpload? {
        val id = prefs.getString(KEY_ID, null) ?: return null
        val item = PendingUpload(
            uploadId = id,
            rootKey = prefs.getString(KEY_ROOT, "").orEmpty(),
            path = prefs.getString(KEY_PATH, "").orEmpty(),
            name = prefs.getString(KEY_NAME, "").orEmpty(),
            size = prefs.getLong(KEY_SIZE, 0),
            chunkSize = prefs.getLong(KEY_CHUNK, 0),
            offset = prefs.getLong(KEY_OFFSET, 0),
            expiresAt = prefs.getLong(KEY_EXPIRES, 0),
            uri = prefs.getString(KEY_URI, "").orEmpty(),
        )
        if (!item.isUsable(nowSec)) {
            clear(releasePermission = false)
            return null
        }
        return item
    }

    fun save(item: PendingUpload) {
        prefs.edit()
            .putString(KEY_ID, item.uploadId)
            .putString(KEY_ROOT, item.rootKey)
            .putString(KEY_PATH, item.path)
            .putString(KEY_NAME, item.name)
            .putLong(KEY_SIZE, item.size)
            .putLong(KEY_CHUNK, item.chunkSize)
            .putLong(KEY_OFFSET, item.offset)
            .putLong(KEY_EXPIRES, item.expiresAt)
            .putString(KEY_URI, item.uri)
            .apply()
    }

    fun updateOffset(offset: Long) {
        prefs.edit().putLong(KEY_OFFSET, offset).apply()
    }

    fun clear(releasePermission: Boolean = true) {
        val uri = prefs.getString(KEY_URI, null)
        prefs.edit().clear().apply()
        if (releasePermission && !uri.isNullOrBlank()) releaseUri(uri)
    }

    fun releaseUri(uri: String) {
        runCatching {
            app.contentResolver.releasePersistableUriPermission(
                Uri.parse(uri),
                Intent.FLAG_GRANT_READ_URI_PERMISSION,
            )
        }
    }

    private companion object {
        const val PREFS = "linas_upload_session"
        const val KEY_ID = "upload_id"
        const val KEY_ROOT = "root"
        const val KEY_PATH = "path"
        const val KEY_NAME = "name"
        const val KEY_SIZE = "size"
        const val KEY_CHUNK = "chunk"
        const val KEY_OFFSET = "offset"
        const val KEY_EXPIRES = "expires"
        const val KEY_URI = "uri"
    }
}
