package com.dimobox

import java.io.File
import java.io.IOException
import java.io.RandomAccessFile
import java.nio.file.Files
import org.junit.Assert.*
import org.junit.Test

class GuestIsoTest {
    private fun withCache(block: (File) -> Unit) {
        val root = Files.createTempDirectory("dimobox-iso").toFile().canonicalFile
        try { block(File(root, "GuestAdditions")) } finally { root.deleteRecursively() }
    }

    @Test fun updateKeepsUriAndPreservesCurrentImageOnFailure() = withCache { dir ->
        assertNull(GuestIsoCache.refresh(dir, 1, null, true) { error("unused") })
        assertFalse(dir.exists())
        val first = GuestIsoCache.refresh(dir, 1, null, false) { "disc1".byteInputStream() }!!
        val file = File(dir, first.name)
        assertEquals(GuestIsoCache.NAME, first.name)
        assertNull(GuestIsoCache.refresh(dir, 1, first, true) { error("unchanged") })
        try {
            GuestIsoCache.refresh(dir, 2, first, true) { throw IOException("asset missing") }
            fail("Missing asset accepted")
        } catch (_: IOException) {}
        assertEquals("disc1", file.readText())
        assertEquals(listOf(first.name), dir.list()?.toList())
        val second = GuestIsoCache.refresh(dir, 2, first, true) { "disc2".byteInputStream() }!!
        assertEquals(first.name, second.name)
        assertEquals("disc2", file.readText())
        file.writeText("other")
        assertNull(GuestIsoCache.refresh(dir, 3, second, true) { error("modified") })
        val third = GuestIsoCache.refresh(dir, 3, second, false) { "disc3".byteInputStream() }!!
        assertNotEquals(first.name, third.name)
        assertEquals("other", file.readText())
        assertEquals("disc3", File(dir, third.name).readText())
    }

    @Test fun oldSizeAndMarkerAloneNeverGrantOwnership() = withCache { dir ->
        dir.mkdir()
        val original = File(dir, GuestIsoCache.NAME)
        RandomAccessFile(original, "rw").use { it.setLength(108982272L) }
        File(dir, "version.txt").writeText("123456789")
        assertNull(GuestIsoCache.refresh(dir, 5, null, true) { error("unrecognized") })
        assertEquals(108982272L, original.length())
    }
}
