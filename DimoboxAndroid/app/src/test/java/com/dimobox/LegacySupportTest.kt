package com.dimobox

import org.junit.Assert.*
import org.junit.Test
import java.io.File
import java.io.FileNotFoundException
import java.nio.file.Files

class LegacySupportTest {
    @Test fun hardwareDefaultsRespectHostAndLegacyMachines() {
        assertEquals(1, defaultCpus("win10", true, "aarch64", 8))
        assertEquals(1, defaultCpus("win10", true, "armv7l", 8))
        assertEquals(2, defaultCpus("win10", false, "aarch64", 8))
        assertEquals(2, defaultCpus("win10", true, "x86_64", 8))
        assertEquals(128, DisplayTarget.videoMemory(256, false).last())
        assertEquals(512, DisplayTarget.videoMemory(32, true).last())
        assertTrue(96 in DisplayTarget.videoMemory(96, false))
    }

    @Test fun displayRequestsRespectGuestLimitsAndOrientation() {
        fun size(w: Int, h: Int, full: Boolean) = DisplayTarget.size(w, h, full, 3840, 2400)
        assertEquals(3392 to 2400, size(3392, 2400, true))
        assertEquals(1696 to 2400, size(2400, 3392, true))
        assertEquals(3840 to 2160, size(7680, 4320, true))
        assertEquals(1016 to 720, size(3392, 2400, false))
        assertNull(size(2400, 3392, false))
        assertNull(size(0, 2400, true))
        assertEquals(120f, DisplayTarget.rate(listOf(60f, 90f, 120f, 144f)), 0f)
        assertEquals(90f, DisplayTarget.rate(listOf(60f, 90f)), 0f)
        assertEquals(0f, DisplayTarget.rate(emptyList()), 0f)
    }

    @Test fun documentIdsStayWithinTheirRoot() {
        val root = Files.createTempDirectory("dimobox-paths").toFile()
        try {
            val paths = DocumentPaths(mapOf("files" to root))
            val image = File(root, "VMs/test.img")
            assertEquals(image.canonicalFile, paths.resolve(paths.id("files", image)))
            for (bad in listOf("files:../secret", "files:/etc/passwd", "files:VMs/../../secret", "files:VMs\\secret", "unknown:a", "invalid")) {
                try { paths.resolve(bad); fail("Accepted $bad") } catch (_: FileNotFoundException) { }
            }
            assertFalse(DocumentPaths.inside(root, File(root.path + "-sibling/file")))
            assertFalse(DocumentPaths.validName(".."))
            assertFalse(DocumentPaths.validName("a/b"))
            assertFalse(DocumentPaths.validName("a\\b"))
            assertTrue(DocumentPaths.validName("Windows 98.img"))
        } finally { root.deleteRecursively() }
    }

    @Test fun mouseCorrectionPreservesDistanceAndReverses() {
        val original = 7f to -3f
        assertEquals(3f to 7f, MouseTransform.rotate(7f, -3f, 1))
        for (rotation in 0..3) {
            val p = MouseTransform.rotate(original.first, original.second, rotation)
            assertEquals(58f, p.first * p.first + p.second * p.second, 0f)
            assertEquals(original, MouseTransform.rotate(p.first, p.second, 4 - rotation))
        }
    }

    @Test fun mouseCorrectionTracksBothLandscapeOrientations() {
        for (rotation in 0..3) {
            for (fixed in 0..3) assertEquals(fixed, MouseTransform.turns(fixed, rotation))
            val (x, y) = MouseTransform.rotate(10f, -2f, MouseTransform.turns(4, rotation))
            assertEquals(10f to -2f, MouseTransform.rotate(x, y, MouseTransform.turns(5, rotation)))
        }
        assertEquals(1, MouseTransform.turns(4, 1))
        assertEquals(3, MouseTransform.turns(4, 3))
    }

    @Test fun keyboardLayoutIsIndependentOfHostLanguage() {
        assertEquals("RU", SecondLayout.selected("", "en")["#"])
        assertEquals("UA", SecondLayout.selected("", "uk")["#"])
        assertEquals("Й", SecondLayout.selected("ru", "de")["Q"])
        assertEquals("DE", SecondLayout.selected("de", "ru")["#"])
        assertEquals(0x10 to false, KeyMap.fromChar('й', true))
        assertEquals(0x29 to true, KeyMap.fromChar('Ё', true))
        assertEquals(0x35 to false, KeyMap.fromChar('.', true))
        assertEquals(0x35 to true, KeyMap.fromChar(',', true))
        assertEquals(0x04 to true, KeyMap.fromChar('№', true))
        assertEquals(0x34 to false, KeyMap.fromChar('.'))
        assertEquals(0x33 to false, KeyMap.fromChar(','))
        assertEquals(0x1C, KeyMap.fromKeyCode(android.view.KeyEvent.KEYCODE_DPAD_CENTER))
    }

    @Test fun providerCopiesWholeMachineAndRejectsRecursiveOrBusyCopies() {
        val root = Files.createTempDirectory("dimobox-vm-copy").toFile().canonicalFile
        try {
            val paths = DocumentPaths(mapOf("files" to root))
            val vm = File(root, "Win98").apply { mkdir() }
            File(vm, "empty").mkdir()
            val nested = File(vm, "sub").apply { mkdir() }
            val image = File(nested, "disk.ddi").apply { writeBytes(ByteArray(300001) { it.toByte() }) }
            val duplicate = paths.copyTree(vm, root) { true }
            assertEquals("Win98 (2)", duplicate.name)
            assertTrue(File(duplicate, "empty").isDirectory)
            assertArrayEquals(image.readBytes(), File(duplicate, "sub/disk.ddi").readBytes())
            for (target in listOf(nested, root)) {
                try {
                    paths.copyTree(vm, target) { it != image }
                    fail("recursive or busy copy")
                } catch (_: FileNotFoundException) {}
            }
            assertFalse(File(nested, "Win98").exists())
            assertFalse(File(root, "Win98 (3)").exists())
            assertTrue(image.isFile)
        } finally { root.deleteRecursively() }
    }

    @Test fun providerCopiesAndMovesWithoutReplacingImages() {
        val root = Files.createTempDirectory("dimobox-copy").toFile().canonicalFile
        try {
            val vms = File(root, "VMs").apply { mkdir() }
            val child = File(vms, "Win98").apply { mkdir() }
            val paths = DocumentPaths(mapOf("files" to root, "vms" to vms))
            val source = File(root, "boot.iso").apply { writeText("CD-ROM") }
            val existing = File(vms, "boot.iso").apply { writeText("old") }
            val copy = paths.copyFile(source, vms)
            assertEquals("boot (2).iso", copy.name)
            assertEquals("CD-ROM", copy.readText())
            assertEquals("CD-ROM", source.readText())
            assertEquals("old", existing.readText())
            assertEquals("vms:boot (2).iso", paths.id("vms", copy))
            assertTrue(paths.isRoot(paths.resolve("files:VMs")))
            assertEquals(vms, paths.resolve("vms:"))
            fun blocked(action: () -> Unit) {
                try { action(); fail("Expected rejection") } catch (_: FileNotFoundException) {}
            }
            blocked { paths.move(vms, root, child) }
            blocked { paths.move(source, vms, child) }
            blocked { paths.move(child, vms, child) }
            blocked { paths.resolve("files:VMs//Win98") }
            blocked { paths.resolve("files:gpu_drivers/driver.so") }
            blocked { paths.destination(root, "gpu_drivers", directory = true, unique = true) }
            blocked { paths.destination(vms, "boot.iso", directory = false, unique = false) }
            val moved = paths.move(source, root, vms)
            assertFalse(source.exists())
            assertEquals("boot (3).iso", moved.name)
            assertEquals("CD-ROM", moved.readText())
            assertEquals("old", existing.readText())
        } finally { root.deleteRecursively() }
    }
}
