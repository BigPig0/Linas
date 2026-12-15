package com.linas.client.ui.videos

/** 一行歌词；[timeMs] < 0 表示没有时间戳（纯文本歌词）。 */
data class LyricLine(val timeMs: Long, val text: String)

private val TIME_TAG = Regex("""^(\d{1,3}):(\d{1,2})(?:[.:](\d{1,3}))?$""")
private val LEADING_TAG = Regex("""^\[([^\]]*)]""")
private val META_PREFIXES = listOf(
    "ti:", "ar:", "al:", "by:", "offset:", "re:", "ve:", "length:",
    "au:", "tby:", "otal:",
)

/**
 * 解析 LRC 或纯文本歌词：
 * - 支持 `[mm:ss]`、`[mm:ss.xx]`、`[mm:ss.xxx]`、`[mm:ss:xx]`，一行多个时间标签会展开成多行；
 * - 忽略 `[ti:]`/`[ar:]`/`[al:]`/`[by:]`/`[offset:]`/`[length:]` 等元信息标签；
 * - 有时间行时按时间升序返回（丢弃无时间行与空词行）；全都没有时间戳则按原顺序当纯文本返回。
 */
fun parseLyrics(raw: String): List<LyricLine> {
    if (raw.isBlank()) return emptyList()
    val timed = mutableListOf<LyricLine>()
    val plain = mutableListOf<LyricLine>()
    for (rawLine in raw.split('\n')) {
        val line = rawLine.trim()
        if (line.isEmpty()) continue
        val times = mutableListOf<Long>()
        var rest = line
        var sawTag = false
        while (true) {
            val match = LEADING_TAG.find(rest) ?: break
            val tag = match.groupValues[1].trim()
            val tm = TIME_TAG.matchEntire(tag)
            if (tm != null) {
                val minutes = tm.groupValues[1].toLongOrNull() ?: 0L
                val seconds = tm.groupValues[2].toLongOrNull() ?: 0L
                val frac = tm.groupValues[3]
                val millis = when (frac.length) {
                    0 -> 0L
                    1 -> (frac.toLongOrNull() ?: 0L) * 100L
                    2 -> (frac.toLongOrNull() ?: 0L) * 10L
                    else -> frac.take(3).toLongOrNull() ?: 0L
                }
                times.add(minutes * 60_000L + seconds * 1_000L + millis)
                sawTag = true
                rest = rest.substring(match.range.last + 1)
                continue
            }
            if (isMetaTag(tag)) {
                sawTag = true
                rest = rest.substring(match.range.last + 1)
                continue
            }
            break
        }
        val text = rest.trim()
        if (times.isNotEmpty()) {
            if (text.isNotEmpty()) {
                for (t in times) timed.add(LyricLine(t, text))
            }
        } else {
            // 纯元信息行（如 [ti:歌名]）丢掉；其余当作纯文本歌词
            if (text.isEmpty() && sawTag) continue
            if (text.isNotEmpty()) plain.add(LyricLine(-1L, text))
        }
    }
    return if (timed.isNotEmpty()) timed.sortedBy { it.timeMs } else plain
}

private fun isMetaTag(tag: String): Boolean {
    val lower = tag.lowercase()
    return META_PREFIXES.any { lower.startsWith(it) }
}

/**
 * 当前播放位置对应的歌词行下标（二分）；纯文本歌词、列表为空或还没到第一行时返回 -1。
 */
fun currentLyricIndex(lines: List<LyricLine>, positionMs: Long): Int {
    if (lines.isEmpty() || lines[0].timeMs < 0) return -1
    var lo = 0
    var hi = lines.lastIndex
    var ans = -1
    while (lo <= hi) {
        val mid = (lo + hi) ushr 1
        if (lines[mid].timeMs <= positionMs) {
            ans = mid
            lo = mid + 1
        } else {
            hi = mid - 1
        }
    }
    return ans
}
