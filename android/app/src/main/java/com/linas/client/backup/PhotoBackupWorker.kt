package com.linas.client.backup

import android.Manifest
import android.content.ContentUris
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import android.provider.MediaStore
import androidx.core.content.ContextCompat
import androidx.work.CoroutineWorker
import androidx.work.WorkerParameters
import com.linas.api.FileRoot
import com.linas.client.LinasApp
import java.io.InputStream
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * 把 `MediaStore` 里水位线之后的新照片传到网盘/共享根，按 `年-月` 分目录。
 *
 * 幂等性靠 [BackupPrefs.watermark]（`DATE_ADDED` 秒）：只传比它新的，
 * 成功后推进水位线；失败则停在这一张，下次重试从它继续。
 * 每批最多 [BATCH_SIZE] 张，跑满一批会再排一批，避免首同步时卡住一个工作项。
 */
class PhotoBackupWorker(
    appContext: Context,
    params: WorkerParameters,
) : CoroutineWorker(appContext, params) {

    override suspend fun doWork(): Result {
        val app = applicationContext as? LinasApp ?: return Result.failure()
        val container = app.container
        val prefs = container.backup
        if (!prefs.enabled) return Result.success()
        // 没有会话令牌（已退出/从未登录）时什么都不做，等下次触发
        if (!container.restoreSession()) return Result.success()
        if (!hasMediaPermission()) return Result.success()

        val api = container.api
        val roots = try {
            api.roots()
        } catch (e: Exception) {
            prefs.lastError = e.message ?: "读取位置失败"
            return Result.retry()
        }
        val root = pickRoot(roots, prefs.rootKey)
        if (root == null) {
            prefs.lastError = "没有可写入的网盘/共享位置"
            return Result.success()
        }

        val photos = queryPhotos(prefs.watermark, prefs.watermarkId, BATCH_SIZE)
        var watermark = prefs.watermark
        var watermarkId = prefs.watermarkId
        var uploaded = 0
        var failure: String? = null
        for (photo in photos) {
            val dir = monthDir(photo.dateAdded, prefs.destPath)
            try {
                api.upload(root, dir, safeName(photo.name), photo.size) { openStream(photo.id) }
                uploaded++
                watermark = photo.dateAdded
                watermarkId = photo.id
            } catch (e: Exception) {
                failure = "${photo.name}：${e.message ?: "上传失败"}"
                break
            }
        }

        prefs.watermark = watermark
        prefs.watermarkId = watermarkId
        prefs.lastError = failure.orEmpty()
        prefs.lastRunAt = System.currentTimeMillis()
        if (uploaded > 0) prefs.uploadedCount = prefs.uploadedCount + uploaded

        if (failure != null) {
            // 失败位置停在这一张，水位线已保证不丢；重试几次仍不行就等周期任务再来，
            // 避免配额满之类的问题无限退避重试。
            return if (runAttemptCount < MAX_ATTEMPTS) Result.retry() else Result.success()
        }
        if (photos.size >= BATCH_SIZE) {
            // 还有积压：再排一批
            PhotoBackup.enqueueNow(applicationContext, prefs)
        }
        return Result.success()
    }

    /** 优先用用户选的位置；位置被删/只读时退回任意可写的网盘/共享根。 */
    private fun pickRoot(roots: List<FileRoot>, preferred: String): FileRoot? {
        val usable = roots.filter { !it.isMount && it.writable }
        return usable.firstOrNull { it.key == preferred } ?: usable.firstOrNull()
    }

    private fun hasMediaPermission(): Boolean {
        val permission = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            Manifest.permission.READ_MEDIA_IMAGES
        } else {
            Manifest.permission.READ_EXTERNAL_STORAGE
        }
        return ContextCompat.checkSelfPermission(applicationContext, permission) ==
            PackageManager.PERMISSION_GRANTED
    }

    private data class Photo(
        val id: Long,
        val name: String,
        val dateAdded: Long,
        val size: Long,
    )

    private fun queryPhotos(after: Long, afterId: Long, limit: Int): List<Photo> {
        val projection = arrayOf(
            MediaStore.Images.Media._ID,
            MediaStore.Images.Media.DISPLAY_NAME,
            MediaStore.Images.Media.DATE_ADDED,
            MediaStore.Images.Media.SIZE,
        )
        // 同一秒可能有多张照片：先按秒比较，秒相同再按 _ID 比较，避免批次边界漏图
        val selection = "(${MediaStore.Images.Media.DATE_ADDED} > ?" +
            " OR (${MediaStore.Images.Media.DATE_ADDED} = ?" +
            " AND ${MediaStore.Images.Media._ID} > ?))"
        val args = arrayOf(after.toString(), after.toString(), afterId.toString())
        val order = "${MediaStore.Images.Media.DATE_ADDED} ASC, ${MediaStore.Images.Media._ID} ASC"
        val result = ArrayList<Photo>(limit)
        runCatching {
            applicationContext.contentResolver.query(
                MediaStore.Images.Media.EXTERNAL_CONTENT_URI,
                projection,
                selection,
                args,
                order,
            )?.use { cursor ->
                while (cursor.moveToNext() && result.size < limit) {
                    val id = cursor.getLong(0)
                    val name = cursor.getString(1).orEmpty()
                    val date = cursor.getLong(2)
                    val size = cursor.getLong(3)
                    // 大小为 0 的是占位/未完成写入，跳过（下次水位线之外再试）
                    if (name.isNotEmpty() && size > 0) {
                        result.add(Photo(id, name, date, size))
                    }
                }
            }
        }
        return result
    }

    private fun openStream(id: Long): InputStream {
        val uri = ContentUris.withAppendedId(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, id)
        return applicationContext.contentResolver.openInputStream(uri)
            ?: throw IllegalStateException("无法读取照片")
    }

    private fun monthDir(dateAdded: Long, base: String): String {
        val month = SimpleDateFormat("yyyy-MM", Locale.US).format(Date(dateAdded * 1000))
        val prefix = base.trim('/')
        return if (prefix.isEmpty()) month else "$prefix/$month"
    }

    /** 服务端把 name 直接拼进路径，斜杠会变成目录层级，这里只保留文件名部分。 */
    private fun safeName(name: String): String =
        name.substringAfterLast('/').substringAfterLast('\\').ifEmpty { "photo.jpg" }

    private companion object {
        const val BATCH_SIZE = 100

        /** 单个工作项连续失败的上限，超过后交给 6 小时周期任务再试。 */
        const val MAX_ATTEMPTS = 3
    }
}
