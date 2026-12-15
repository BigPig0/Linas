package com.linas.api

import org.junit.Assert.assertEquals
import org.junit.Test

class FsPathsTest {
    @Test
    fun childJoinsRelativePath() {
        assertEquals("a", FsPaths.child("", "a"))
        assertEquals("docs/a.txt", FsPaths.child("/docs/", "a.txt"))
    }

    @Test
    fun parentTrimsTrailingSlash() {
        assertEquals("a/b", FsPaths.parent("a/b/c.txt"))
        assertEquals("a", FsPaths.parent("/a/b/"))
        assertEquals("", FsPaths.parent("a.txt"))
        assertEquals("", FsPaths.parent(""))
    }

    @Test
    fun displayAddsLeadingSlash() {
        assertEquals("/", FsPaths.display(""))
        assertEquals("/a/b", FsPaths.display("a/b"))
    }
}
