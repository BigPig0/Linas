package com.linas.client.ui.media

import com.linas.api.MediaItem
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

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

private val VIDEO_FORMATS = setOf(
    "mp4", "mkv", "mov", "avi", "webm", "flv", "ts", "m4v", "wmv", "mpg", "mpeg", "3gp",
)

/**
 * 录像判断：列表接口给 `kind`，收藏列表不带 `kind`，只能按扩展名兜底。
 * 是录像的缩略图加播放角标，点击走 ExoPlayer 原文件播放而不是看图器。
 */
internal fun isVideoItem(item: MediaItem): Boolean =
    item.kind == "video" ||
        (item.kind.isEmpty() && item.format.lowercase() in VIDEO_FORMATS)

/** 看图器只放图片：按 path 找回它在图片列表里的下标（找不到返回 -1）。 */
internal fun indexOfImage(images: List<MediaItem>, item: MediaItem): Int =
    images.indexOfFirst { it.path == item.path }
