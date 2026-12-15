package com.linas.client.ui.videos

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class LyricsTest {
    @Test
    fun parsesTimedLrcWithMetadataAndMultipleTags() {
        val raw = """
            [ti:测试歌]
            [ar:歌手]
            [al:专辑]
            [by:制作]
            [offset:0]
            [00:01.50]第一行
            [00:03.2][00:08.25]重复副歌
            [01:02.345]最后一行
            [00:20.00]
        """.trimIndent()
        val lines = parseLyrics(raw)
        assertEquals(
            listOf(
                LyricLine(1_500L, "第一行"),
                LyricLine(3_200L, "重复副歌"),
                LyricLine(8_250L, "重复副歌"),
                LyricLine(62_345L, "最后一行"),
            ),
            lines,
        )
    }

    @Test
    fun parsesPlainTextLyricsInOrder() {
        val raw = "第一句\n\n第二句  with spaces \n第三句"
        val lines = parseLyrics(raw)
        assertEquals(
            listOf(
                LyricLine(-1L, "第一句"),
                LyricLine(-1L, "第二句  with spaces"),
                LyricLine(-1L, "第三句"),
            ),
            lines,
        )
    }

    @Test
    fun emptyInputGivesEmptyList() {
        assertTrue(parseLyrics("").isEmpty())
        assertTrue(parseLyrics("  \n \n").isEmpty())
    }

    @Test
    fun currentLyricIndexFindsLineOrMinusOne() {
        val lines = listOf(
            LyricLine(1_500L, "a"),
            LyricLine(3_200L, "b"),
            LyricLine(8_250L, "c"),
        )
        assertEquals(-1, currentLyricIndex(lines, 0L))
        assertEquals(-1, currentLyricIndex(lines, 1_499L))
        assertEquals(0, currentLyricIndex(lines, 1_500L))
        assertEquals(1, currentLyricIndex(lines, 5_000L))
        assertEquals(2, currentLyricIndex(lines, 99_999L))
        assertEquals(-1, currentLyricIndex(emptyList(), 1_000L))
        // 纯文本歌词不做时间高亮
        assertEquals(-1, currentLyricIndex(parseLyrics("只有文本"), 10_000L))
    }
}
