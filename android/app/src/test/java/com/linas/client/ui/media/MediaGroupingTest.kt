package com.linas.client.ui.media

import com.linas.api.MediaItem
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.text.SimpleDateFormat
import java.util.Calendar
import java.util.Date
import java.util.Locale

class MediaGroupingTest {
    private fun millis(year: Int, month0: Int, day: Int): Long =
        Calendar.getInstance().apply {
            clear()
            set(year, month0, day, 12, 0, 0)
        }.timeInMillis

    private fun sec(year: Int, month0: Int, day: Int): Long = millis(year, month0, day) / 1000

    private fun label(year: Int, month0: Int, day: Int): String =
        SimpleDateFormat("yyyy年M月", Locale.getDefault()).format(Date(millis(year, month0, day)))

    @Test
    fun orderLabelsCoverServerOptions() {
        assertEquals("最新", mediaOrderLabel("time_desc"))
        assertEquals("最早", mediaOrderLabel("time_asc"))
        assertEquals("名称", mediaOrderLabel("name"))
        assertEquals("大小", mediaOrderLabel("size_desc"))
        assertEquals("最新", mediaOrderLabel("unknown"))
    }

    @Test
    fun groupsByTakenMonthAndMergesAcrossPages() {
        val mar = label(2025, Calendar.MARCH, 15)
        val feb = label(2025, Calendar.FEBRUARY, 2)
        val page1 = listOf(
            MediaItem(path = "a", taken = sec(2025, Calendar.MARCH, 15)),
            MediaItem(path = "b", taken = sec(2025, Calendar.MARCH, 10)),
            MediaItem(path = "c", taken = sec(2025, Calendar.FEBRUARY, 2)),
        )
        val page2 = listOf(
            MediaItem(path = "d", taken = sec(2025, Calendar.FEBRUARY, 1)),
            MediaItem(path = "e", taken = 0, mtime = 0),
        )
        val sections = monthSections(page1 + page2)
        assertEquals(listOf(mar, feb, "未知时间"), sections.map { it.first })
        assertEquals(listOf(listOf(0, 1), listOf(2, 3), listOf(4)), sections.map { it.second })
    }

    @Test
    fun mtimeIsFallbackWhenTakenMissing() {
        val jan = label(2024, Calendar.JANUARY, 5)
        val sections = monthSections(
            listOf(MediaItem(path = "a", taken = 0, mtime = sec(2024, Calendar.JANUARY, 5)))
        )
        assertEquals(jan, sections.single().first)
    }

    @Test
    fun monthKeyMatchesServerTakenMonth() {
        val march = SimpleDateFormat("yyyy-MM", Locale.US)
            .format(Date(millis(2025, Calendar.MARCH, 15)))
        assertEquals(march, monthKeyOf(MediaItem(path = "a", taken = sec(2025, Calendar.MARCH, 15))))
        // 没有拍摄时间时回落到修改时间（服务端 taken_month 由 taken_at 物化）
        assertEquals(
            "2024-01",
            monthKeyOf(MediaItem(path = "b", taken = 0, mtime = sec(2024, Calendar.JANUARY, 5))),
        )
        assertEquals(null, monthKeyOf(MediaItem(path = "c")))
    }

    @Test
    fun placeFilterUsesCityOrGrid() {
        assertEquals(null to "上海", placeFilterOf("上海"))
        assertEquals("31.23040,121.47370" to null, placeFilterOf("31.23040,121.47370"))
    }

    @Test
    fun captionSkipsEmptyParts() {
        assertEquals("", mediaCaption(MediaItem(path = "a")))
        val caption = mediaCaption(
            MediaItem(
                path = "b",
                taken = sec(2025, Calendar.MARCH, 15),
                width = 4032,
                height = 3024,
                latitude = 31.2304,
                longitude = 121.4737,
                ai = listOf("车", "海边"),
            )
        )
        assertTrue(caption.contains("2025-03-15"))
        assertTrue(caption.contains("4032×3024"))
        assertTrue(caption.contains("31.23040, 121.47370"))
        assertTrue(caption.contains("车 / 海边"))
    }

    @Test
    fun videoDetectionUsesKindThenFormat() {
        assertTrue(isVideoItem(MediaItem(kind = "video")))
        assertFalse(isVideoItem(MediaItem(kind = "image", format = "jpg")))
        assertTrue(isVideoItem(MediaItem(kind = "", format = "mp4")))
        assertTrue(isVideoItem(MediaItem(kind = "", format = "MKV")))
        assertFalse(isVideoItem(MediaItem(kind = "", format = "jpg")))
    }

    @Test
    fun imageIndexOfFindsByPathAndReturnsMinusOne() {
        val images = listOf(MediaItem(path = "a"), MediaItem(path = "c"))
        assertEquals(1, indexOfImage(images, MediaItem(path = "c")))
        assertEquals(-1, indexOfImage(images, MediaItem(path = "b")))
    }
}
