package com.linas.client.backup

import android.content.ContentResolver
import android.content.Context
import android.database.ContentObserver
import android.os.Handler
import android.os.Looper
import android.provider.MediaStore
import androidx.work.Constraints
import androidx.work.ExistingPeriodicWorkPolicy
import androidx.work.ExistingWorkPolicy
import androidx.work.NetworkType
import androidx.work.OneTimeWorkRequestBuilder
import androidx.work.PeriodicWorkRequestBuilder
import androidx.work.WorkManager
import java.util.concurrent.TimeUnit

/**
 * 照片备份的调度入口：
 * - 开启时注册 `MediaStore` 观察者（拍照/截图后立刻排队）+ 6 小时周期任务兜底；
 * - 关闭时取消任务并注销观察者。
 *
 * 实际上传在 [PhotoBackupWorker] 里做，受约束（可选仅 Wi-Fi、仅充电）。
 */
object PhotoBackup {
    private const val ONE_TIME_WORK = "photo-backup-now"
    private const val PERIODIC_WORK = "photo-backup-periodic"
    private const val DEBOUNCE_MS = 5_000L
    const val TAG = "photo-backup"

    private val handler = Handler(Looper.getMainLooper())
    private var observer: ContentObserver? = null

    /** 待执行的「媒体变化后排队」任务；连拍/批量导入时合并成一次。 */
    private var pending: Runnable? = null

    /** 按当前设置开/关调度（应用启动、切换开关时调用）。 */
    fun reconcile(context: Context, prefs: BackupPrefs) {
        if (!prefs.enabled) {
            cancel(context)
            stopObserving(context)
            return
        }
        schedulePeriodic(context, prefs)
        startObserving(context, prefs)
        enqueueNow(context, prefs)
    }

    /** 立即跑一次（拍照后、用户点「立即备份」、批次未跑完时续跑）。 */
    fun enqueueNow(context: Context, prefs: BackupPrefs) {
        val request = OneTimeWorkRequestBuilder<PhotoBackupWorker>()
            .setConstraints(constraints(prefs))
            .addTag(TAG)
            .build()
        // APPEND_OR_REPLACE：正在跑的那批不打断，跑完后接着跑新排的这批
        WorkManager.getInstance(context)
            .enqueueUniqueWork(ONE_TIME_WORK, ExistingWorkPolicy.APPEND_OR_REPLACE, request)
    }

    fun cancel(context: Context) {
        WorkManager.getInstance(context).cancelUniqueWork(ONE_TIME_WORK)
        WorkManager.getInstance(context).cancelUniqueWork(PERIODIC_WORK)
    }

    private fun schedulePeriodic(context: Context, prefs: BackupPrefs) {
        val request = PeriodicWorkRequestBuilder<PhotoBackupWorker>(6, TimeUnit.HOURS)
            .setConstraints(constraints(prefs))
            .addTag(TAG)
            .build()
        // UPDATE：改了「仅 Wi-Fi / 仅充电」后约束跟着变，且不重置周期
        WorkManager.getInstance(context)
            .enqueueUniquePeriodicWork(PERIODIC_WORK, ExistingPeriodicWorkPolicy.UPDATE, request)
    }

    private fun constraints(prefs: BackupPrefs): Constraints =
        Constraints.Builder()
            .setRequiredNetworkType(
                if (prefs.wifiOnly) NetworkType.UNMETERED else NetworkType.CONNECTED
            )
            .setRequiresCharging(prefs.chargingOnly)
            .build()

    private fun startObserving(context: Context, prefs: BackupPrefs) {
        if (observer != null) return
        val app = context.applicationContext
        val resolver: ContentResolver = app.contentResolver
        val watcher = object : ContentObserver(Handler(Looper.getMainLooper())) {
            override fun onChange(selfChange: Boolean) {
                // 一次导入/连拍会触发很多次 onChange，合并成 5 秒后的一批
                scheduleSoon(app, prefs)
            }
        }
        // MediaStore 可能因为权限缺失而不发通知，这只是「尽快备份」的加速路径
        runCatching {
            resolver.registerContentObserver(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, true, watcher)
            observer = watcher
        }
    }

    private fun scheduleSoon(context: Context, prefs: BackupPrefs) {
        pending?.let { handler.removeCallbacks(it) }
        val runnable = Runnable {
            pending = null
            if (prefs.enabled) enqueueNow(context, prefs)
        }
        pending = runnable
        handler.postDelayed(runnable, DEBOUNCE_MS)
    }

    private fun stopObserving(context: Context) {
        pending?.let {
            handler.removeCallbacks(it)
            pending = null
        }
        val current = observer ?: return
        runCatching { context.applicationContext.contentResolver.unregisterContentObserver(current) }
        observer = null
    }
}
