package com.dimobox

import java.io.File
import java.nio.file.Files
import org.junit.Assert.*
import org.junit.Test

class SuspendStateTest {
    @Test fun startupConsumesTheMarkerBeforeTheCpuRuns() {
        val root = Files.createTempDirectory("dimo-resume").toFile()
        try {
            val vm = Vm(root)
            vm.cfg["hdd"] = "disk.ddi"
            vm.save()
            val disk = File(root, "disk.ddi").apply { writeText("disk") }
            val dir = File(root, "snapshots/suspend").apply { mkdirs() }
            File(dir, "state.bin").writeText("state")
            SuspendState.commit(vm, dir)
            assertEquals(dir, SuspendState.claim(vm, dir))
            assertNull(SuspendState.claim(vm, dir))
            assertTrue(SuspendState.cancelClaim(dir))
            disk.appendText("changed")
            assertNull(SuspendState.claim(vm, dir))
            SuspendState.commit(vm, dir)
            File(dir, "disk0.ddi").writeText("full snapshot")
            assertNull(SuspendState.claim(vm, dir))
            File(dir, "disk0.ddi").delete()
            vm.cfg["ramMb"] = "1024"
            vm.save()
            assertNull(SuspendState.claim(vm, dir))
        } finally {
            root.deleteRecursively()
        }
    }
}
