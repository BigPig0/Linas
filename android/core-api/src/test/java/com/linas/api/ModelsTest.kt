package com.linas.api

import kotlinx.serialization.json.Json
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class ModelsTest {
    private val json = Json { ignoreUnknownKeys = true }

    @Test
    fun parsesVideoDetailWithSubtitlesAndAudioTracks() {
        val raw = """
            {"id":7,"kind":"movie","title":"电影","durationSec":123.5,
             "subtitles":[{"kind":"file","index":0,"name":"zh.srt","format":".srt",
                           "webPlayable":true,"url":"/api/videos/subtitle?id=7&index=0"}],
             "audioTracks":[{"streamIndex":1,"codec":"aac","language":"chi","title":"国语",
                             "channels":2,"sampleRate":48000,"browserSupported":true}],
             "audioUnsupported":false}
        """.trimIndent()
        val detail = json.decodeFromString<VideoDetail>(raw)
        assertEquals(7L, detail.id)
        assertEquals(1, detail.subtitles.size)
        assertTrue(detail.subtitles[0].webPlayable)
        assertEquals("/api/videos/subtitle?id=7&index=0", detail.subtitles[0].url)
        assertEquals(1, detail.audioTracks[0].streamIndex)
        assertEquals("chi", detail.audioTracks[0].language)
        assertEquals(123.5, detail.durationSec, 0.001)
    }

    @Test
    fun parsesUploadSessionAndChunkOffset() {
        val init = json.decodeFromString<UploadInit>(
            """{"ok":true,"uploadId":"abc","chunkSize":4194304,"offset":0,"expiresAt":1}"""
        )
        assertEquals("abc", init.uploadId)
        assertEquals(4L * 1024 * 1024, init.chunkSize)
        val chunk = json.decodeFromString<UploadChunk>(
            """{"ok":true,"offset":8388608,"size":1000}"""
        )
        assertEquals(8388608L, chunk.offset)
    }
}
