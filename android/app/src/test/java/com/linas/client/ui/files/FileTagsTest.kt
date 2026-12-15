package com.linas.client.ui.files

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class FileTagsTest {
    @Test
    fun splitsTrimsDedupesAndKeepsOrder() {
        assertEquals(
            listOf("工作", "重要", "照片"),
            parseFileTags(" 工作, 重要，工作、照片\n"),
        )
    }

    @Test
    fun dropsEmptyAndTooLongTags() {
        assertTrue(parseFileTags("  , ，\n").isEmpty())
        val long = "a".repeat(65)
        assertEquals(listOf("ok"), parseFileTags("$long,ok"))
    }

    @Test
    fun capsAt32Tags() {
        val raw = (1..40).joinToString(",") { "t$it" }
        assertEquals(32, parseFileTags(raw).size)
    }
}
