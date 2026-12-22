package com.linas.client.backup

import android.content.Context

/**
 * 照片备份设置与进度（不需要加密，全是本地偏好）。
 *
 * [watermark] 是 MediaStore 的 `DATE_ADDED`（秒）水位线：只备份比它新的照片，
 * 因此重复调度不会重传；「重新备份全部」把它归零。
 */
class BackupPrefs(context: Context) {
    private val prefs = context.applicationContext
        .getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    var enabled: Boolean
        get() = prefs.getBoolean(KEY_ENABLED, false)
        set(value) {
            prefs.edit().putBoolean(KEY_ENABLED, value).apply()
        }

    /** 目标根 key（`@private` 或共享名）；本地文件夹根不支持自动备份。 */
    var rootKey: String
        get() = prefs.getString(KEY_ROOT, DEFAULT_ROOT).orEmpty()
        set(value) {
            prefs.edit().putString(KEY_ROOT, value).apply()
        }

    /** 目标目录（相对根的路径），照片按 `年-月` 再分子目录。 */
    var destPath: String
        get() = prefs.getString(KEY_DEST, DEFAULT_DEST).orEmpty()
        set(value) {
            prefs.edit().putString(KEY_DEST, value.trim().trim('/')).apply()
        }

    /** 只在非计费网络（Wi-Fi）上传。 */
    var wifiOnly: Boolean
        get() = prefs.getBoolean(KEY_WIFI_ONLY, false)
        set(value) {
            prefs.edit().putBoolean(KEY_WIFI_ONLY, value).apply()
        }

    /** 只在充电时上传。 */
    var chargingOnly: Boolean
        get() = prefs.getBoolean(KEY_CHARGING_ONLY, false)
        set(value) {
            prefs.edit().putBoolean(KEY_CHARGING_ONLY, value).apply()
        }

    var watermark: Long
        get() = prefs.getLong(KEY_WATERMARK, 0)
        set(value) {
            prefs.edit().putLong(KEY_WATERMARK, value).apply()
        }

    /**
     * 水位线最后一行的 `_ID`。同一秒内可能有多张照片，
     * 只靠秒级时间戳在批次边界会把同秒的其余照片漏掉，所以再加 id 精确定位。
     */
    var watermarkId: Long
        get() = prefs.getLong(KEY_WATERMARK_ID, 0)
        set(value) {
            prefs.edit().putLong(KEY_WATERMARK_ID, value).apply()
        }

    var lastRunAt: Long
        get() = prefs.getLong(KEY_LAST_RUN, 0)
        set(value) {
            prefs.edit().putLong(KEY_LAST_RUN, value).apply()
        }

    /** 累计已上传张数（不清零，用于展示）。 */
    var uploadedCount: Int
        get() = prefs.getInt(KEY_UPLOADED, 0)
        set(value) {
            prefs.edit().putInt(KEY_UPLOADED, value).apply()
        }

    var lastError: String
        get() = prefs.getString(KEY_ERROR, "").orEmpty()
        set(value) {
            prefs.edit().putString(KEY_ERROR, value).apply()
        }

    /** 切换设置前需要重置水位线时用（「重新备份全部」）。 */
    fun resetWatermark() {
        prefs.edit().remove(KEY_WATERMARK).remove(KEY_WATERMARK_ID).apply()
    }

    companion object {
        const val DEFAULT_ROOT = "@private"
        const val DEFAULT_DEST = "备份/照片"

        private const val PREFS = "linas_backup"
        private const val KEY_ENABLED = "enabled"
        private const val KEY_ROOT = "root_key"
        private const val KEY_DEST = "dest_path"
        private const val KEY_WIFI_ONLY = "wifi_only"
        private const val KEY_CHARGING_ONLY = "charging_only"
        private const val KEY_WATERMARK = "watermark"
        private const val KEY_WATERMARK_ID = "watermark_id"
        private const val KEY_LAST_RUN = "last_run_at"
        private const val KEY_UPLOADED = "uploaded_count"
        private const val KEY_ERROR = "last_error"
    }
}
