package com.linas.client.ui.downloads

import org.junit.Assert.assertEquals
import org.junit.Test

class DownloadQueryTest {
    @Test
    fun mapsSortKeysToServerParams() {
        assertEquals("" to "", downloadSortParams("latest"))
        assertEquals("" to "asc", downloadSortParams("oldest"))
        assertEquals("name" to "asc", downloadSortParams("name"))
        assertEquals("size" to "desc", downloadSortParams("size"))
        assertEquals("progress" to "desc", downloadSortParams("progress"))
        assertEquals("rate" to "desc", downloadSortParams("rate"))
        assertEquals("" to "", downloadSortParams("unknown"))
    }

    @Test
    fun labelsKnownAndFallsBackToLatest() {
        assertEquals("最新", downloadSortLabel("latest"))
        assertEquals("最早", downloadSortLabel("oldest"))
        assertEquals("名称", downloadSortLabel("name"))
        assertEquals("大小", downloadSortLabel("size"))
        assertEquals("进度", downloadSortLabel("progress"))
        assertEquals("速度", downloadSortLabel("rate"))
        assertEquals("最新", downloadSortLabel("unknown"))
    }

    @Test
    fun parsesKbpsToBytes() {
        assertEquals(0L, kbpsToBytes(""))
        assertEquals(0L, kbpsToBytes("  "))
        assertEquals(0L, kbpsToBytes("0"))
        assertEquals(1024L, kbpsToBytes("1"))
        assertEquals(51200L, kbpsToBytes("50"))
        assertEquals(null, kbpsToBytes("1.5"))
        assertEquals(null, kbpsToBytes("-1"))
        assertEquals(null, kbpsToBytes("abc"))
        assertEquals(null, kbpsToBytes("9007199254740992"))
    }

    @Test
    fun validatesAndNormalizesSha256() {
        assertEquals("", normalizeSha256(""))
        assertEquals("", normalizeSha256("   "))
        val hash = "0123456789abcdef".repeat(4)
        assertEquals(hash, normalizeSha256(hash.uppercase()))
        assertEquals(hash, normalizeSha256("  $hash  "))
        assertEquals(null, normalizeSha256("abc"))
        assertEquals(null, normalizeSha256("g".repeat(64)))
    }

    @Test
    fun parsesSeedRatioLimit() {
        assertEquals(0.0, parseSeedRatio("0")!!, 0.0)
        assertEquals(1.5, parseSeedRatio(" 1.5 ")!!, 0.0)
        assertEquals(2.0, parseSeedRatio("2.0")!!, 0.0)
        assertEquals(null, parseSeedRatio(""))
        assertEquals(null, parseSeedRatio("."))
        assertEquals(null, parseSeedRatio("1.2.3"))
        assertEquals(null, parseSeedRatio("-1"))
        assertEquals(null, parseSeedRatio("1e3"))
        assertEquals(null, parseSeedRatio("abc"))
        assertEquals(null, parseSeedRatio("9".repeat(400)))
    }

    @Test
    fun parsesSeedTimeLimitInSeconds() {
        assertEquals(0, parseSeedTimeLimit("", ""))
        assertEquals(0, parseSeedTimeLimit("0", ""))
        assertEquals(900, parseSeedTimeLimit("", "15"))
        assertEquals(9000, parseSeedTimeLimit("2", "30"))
        assertEquals(null, parseSeedTimeLimit("x", "0"))
        assertEquals(null, parseSeedTimeLimit("1", "2m"))
        assertEquals(null, parseSeedTimeLimit("99999999999999999999", ""))
        assertEquals(null, parseSeedTimeLimit("600000", ""))
    }

    @Test
    fun formatsSeedLimitText() {
        assertEquals("分享率 全局 · 时长 全局", seedLimitText(-1.0, -1.0))
        assertEquals("分享率 不限 · 时长 不限", seedLimitText(0.0, 0.0))
        assertEquals("分享率 1.50 · 时长 2小时30分钟", seedLimitText(1.5, 9000.0))
        assertEquals("分享率 2.00 · 时长 45秒", seedLimitText(2.0, 45.0))
        assertEquals("分享率 0.75 · 时长 2小时", seedLimitText(0.75, 7200.0))
    }
}
