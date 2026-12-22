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
}
