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
}
