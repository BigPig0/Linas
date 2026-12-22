package com.linas.client.ui.files

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class UploadSessionTest {
    private val base = PendingUpload(
        uploadId = "0123456789abcdef0123456789abcdef",
        rootKey = "@private",
        path = "uploads/big.iso",
        name = "big.iso",
        size = 10_000_000,
        chunkSize = 4_194_304,
        offset = 4_194_304,
        expiresAt = 2000,
        uri = "content://docs/big.iso",
    )

    @Test
    fun acceptsValidSessionBeforeExpiry() {
        assertTrue(base.isUsable(1999))
        assertTrue(base.copy(offset = 0).isUsable(1999))
        assertTrue(base.copy(offset = base.size).isUsable(1999))
    }

    @Test
    fun rejectsExpiredOrIncompleteSession() {
        assertFalse(base.isUsable(2000))
        assertFalse(base.isUsable(3000))
        assertFalse(base.copy(uploadId = "").isUsable(1000))
        assertFalse(base.copy(rootKey = "").isUsable(1000))
        assertFalse(base.copy(path = "").isUsable(1000))
        assertFalse(base.copy(uri = "").isUsable(1000))
        assertFalse(base.copy(size = 0).isUsable(1000))
        assertFalse(base.copy(chunkSize = 0).isUsable(1000))
        assertFalse(base.copy(offset = -1).isUsable(1000))
        assertFalse(base.copy(offset = base.size + 1).isUsable(1000))
    }
}
