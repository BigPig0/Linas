package com.linas.client.ui.common

import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Before
import org.junit.Test
import java.util.Locale

class FormatTest {
    private lateinit var saved: Locale

    @Before
    fun setUp() {
        saved = Locale.getDefault()
        Locale.setDefault(Locale.US)
    }

    @After
    fun tearDown() {
        Locale.setDefault(saved)
    }

    @Test
    fun sizeUnits() {
        assertEquals("0 B", formatSize(0))
        assertEquals("512 B", formatSize(512))
        assertEquals("1.5 KB", formatSize(1536))
        assertEquals("1.0 MB", formatSize(1024L * 1024))
    }

    @Test
    fun eta() {
        assertEquals("", formatEta(0))
        assertEquals("1:05", formatEta(65))
        assertEquals("1:02:05", formatEta(3725))
    }

    @Test
    fun duration() {
        assertEquals("", formatDuration(0))
        assertEquals("1:05", formatDuration(65_000))
        assertEquals("1:02:05", formatDuration(3_725_000))
    }
}
