package com.linas.client.ui.media

import com.linas.api.MediaItem
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/** 相册列表排序选项（`/api/media?order=`，与网页端一致）。 */
internal val MEDIA_ORDER_OPTIONS = listOf(
    "time_desc" to "最新",
    "time_asc" to "最早",
    "name" to "名称",
    "size_desc" to "大小",
)

internal fun mediaOrderLabel(order: String): String =
    MEDIA_ORDER_OPTIONS.firstOrNull { it.first == order }?.second ?: "最新"

/** 按月份分段（连续切分，滚动加载翻页时同一月份会自动接上）。 */
internal fun monthSections(items: List<MediaItem>): List<Pair<String, List<Int>>> {
    val out = mutableListOf<Pair<String, MutableList<Int>>>()
    items.forEachIndexed { index, item ->
        val label = monthLabel(item)
        val last = out.lastOrNull()
        if (last == null || last.first != label) {
            out.add(label to mutableListOf(index))
        } else {
            last.second.add(index)
        }
    }
    return out
}

private val monthFormat = SimpleDateFormat("yyyy年M月", Locale.getDefault())

/** 优先拍摄时间，缺省用修改时间；都没有归入「未知时间」。 */
private fun monthLabel(item: MediaItem): String {
    val seconds = if (item.taken > 0) item.taken else item.mtime
    return if (seconds > 0) {
        monthFormat.format(Date(seconds * 1000))
    } else {
        "未知时间"
    }
}

private val monthKeyFormat = SimpleDateFormat("yyyy-MM", Locale.US)

/**
 * 服务端 `taken_month` 的口径（本地时区 `yyyy-MM`）：点月份分组可直接用
 * `?album=yyyy-MM` 过滤，键必须和入库时物化的值一致。
 */
internal fun monthKeyOf(item: MediaItem): String? {
    val seconds = if (item.taken > 0) item.taken else item.mtime
    if (seconds <= 0) return null
    return monthKeyFormat.format(Date(seconds * 1000))
}

private val stampFormat = SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.getDefault())

/**
 * 大图底部的一行信息：拍摄时间 · 分辨率 · 坐标 · AI 标签。
 * 服务端只在有值时下发尺寸/坐标/标注，空项直接省略。
 */
internal fun mediaCaption(item: MediaItem): String {
    val seconds = if (item.taken > 0) item.taken else item.mtime
    return buildList {
        if (seconds > 0) add(stampFormat.format(Date(seconds * 1000)))
        if (item.width > 0 && item.height > 0) add("${item.width}×${item.height}")
        if (item.latitude != 0.0 || item.longitude != 0.0) {
            add(String.format(Locale.US, "%.5f, %.5f", item.latitude, item.longitude))
        }
        if (item.ai.isNotEmpty()) add(item.ai.joinToString(" / "))
    }.joinToString(" · ")
}

private val VIDEO_FORMATS = setOf(
    "mp4", "mkv", "mov", "avi", "webm", "flv", "ts", "m4v", "wmv", "mpg", "mpeg", "3gp",
)

/**
 * 录像判断：列表接口给 `kind`，收藏列表不带 `kind`，只能按扩展名兜底。
 * 是录像的缩略图加播放角标，点击走 ExoPlayer 原文件播放而不是看图器。
 */
/**
 * 地点相册的分组键：服务端地点表启用时 `by=place` 返回城市名（用 `city=` 过滤），
 * 否则是 `lat,lon`（~1km 网格，用 `place=` 过滤）。返回 (place, city)。
 */
internal fun placeFilterOf(key: String): Pair<String?, String?> =
    if (key.contains(',')) key to null else null to key

internal fun isVideoItem(item: MediaItem): Boolean =
    item.kind == "video" ||
        (item.kind.isEmpty() && item.format.lowercase() in VIDEO_FORMATS)

/** 看图器只放图片：按 path 找回它在图片列表里的下标（找不到返回 -1）。 */
internal fun indexOfImage(images: List<MediaItem>, item: MediaItem): Int =
    images.indexOfFirst { it.path == item.path }
