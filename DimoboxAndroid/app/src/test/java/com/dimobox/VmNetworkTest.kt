package com.dimobox

import java.io.File
import java.nio.file.Files
import org.junit.Assert.*
import org.junit.Test

class VmNetworkTest {
    @Test fun legacyOffStaysOffUntilEnabledAndRetainsAdapterAndDns() {
        val root = Files.createTempDirectory("dimo-net").toFile()
        try {
            val cfg = File(root, "vm.cfg")
            cfg.writeText("network=0\nnic=e1000\ndnsServer=192.0.2.1\n")
            val android = File(root, "android.cfg").apply { writeText("os=win10\nusbDefault=1\n") }
            val vm = Vm(root)
            assertFalse(vm.networkEnabled)
            assertFalse(cfg.readText().contains("networkMode="))
            assertTrue(vm.saveNetwork(true))
            assertTrue(vm.networkEnabled)
            val loaded = Vm(root)
            assertTrue(loaded.networkEnabled)
            assertEquals("user", loaded.cfg["networkMode"])
            assertEquals("e1000", loaded.cfg["nic"])
            assertEquals("192.0.2.1", loaded.cfg["dnsServer"])
            assertEquals("os=win10\nusbDefault=1\n", android.readText())
            assertTrue(loaded.saveNetwork(false))
            assertFalse(Vm(root).networkEnabled)
            loaded.cfg["network"] = "1"
            assertFalse(loaded.networkEnabled)
        } finally { root.deleteRecursively() }
    }

    @Test fun suspendedMachineKeepsItsConfiguration() {
        val root = Files.createTempDirectory("dimo-net-state").toFile()
        try {
            val vm = Vm(root)
            vm.setFlag("network", false)
            vm.save()
            val dir = File(root, "snapshots/suspend").apply { mkdirs() }
            File(dir, "state.bin").writeText("state")
            SuspendState.commit(vm, dir)
            assertFalse(vm.saveNetwork(true))
            assertFalse(vm.networkEnabled)
            assertEquals(dir, SuspendState.claim(vm, dir))
            assertFalse(vm.saveNetwork(true))
        } finally { root.deleteRecursively() }
    }
}
