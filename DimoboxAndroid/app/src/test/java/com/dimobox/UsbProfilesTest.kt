package com.dimobox

import org.junit.Assert.*
import org.junit.Test

class UsbProfilesTest {
    private val bulkIn = UsbPipe(0x81, 2, 512)
    private val bulkOut = UsbPipe(0x02, 2, 512)
    private val fastboot = UsbFunction(0, 0, 0xff, 0x42, 3, listOf(bulkIn, bulkOut))
    private val adb = fastboot.copy(number = 1, protocol = 1)
    private val profile = UsbProfile("/dev/bus/usb/001/005", 0x1234, 0xabcd, 0, 0, 0, listOf(fastboot))

    @Test fun modeUsesInterfacesAndPairedBulkEndpoints() {
        assertEquals("Fastboot", fastboot.mode)
        assertEquals("ADB", adb.mode)
        assertNull(fastboot.copy(sub = 0x41).mode)
        assertNull(fastboot.copy(protocol = 0).mode)
        assertNull(fastboot.copy(pipes = listOf(bulkIn, bulkIn)).mode)
        assertNull(fastboot.copy(pipes = listOf(bulkOut, bulkIn.copy(type = 3))).mode)
        assertEquals("1234:ABCD", profile.ids)
        assertTrue(fastboot.toString().contains("FF/42/03"))
        assertTrue(fastboot.toString().contains("81 BULK IN"))
        assertTrue(fastboot.toString().contains("02 BULK OUT"))
    }

    @Test fun compositeDevicesAndStorageDoNotDependOnManufacturer() {
        val mtp = UsbFunction(0, 0, 6, 1, 1, listOf(bulkIn, bulkOut))
        val audio = UsbFunction(2, 1, 1, 2, 0, listOf(UsbPipe(0x84, 1, 192)))
        val composite = profile.copy(functions = listOf(mtp, adb, audio))
        assertEquals("PTP/MTP + ADB + Audio", composite.modes)
        assertTrue(composite.isochronous)
        assertFalse(profile.isochronous)
        val storage = UsbFunction(0, 0, 8, 6, 0x50, listOf(bulkIn, bulkOut))
        assertTrue(storage.flashDrive)
        assertFalse(storage.copy(protocol = 0x62).flashDrive)
        assertFalse(storage.copy(pipes = listOf(bulkIn)).flashDrive)
        assertFalse(mtp.flashDrive)
    }

    @Test fun staleSelectionsAreRejectedEvenWithSameIdsAndPath() {
        val registry = UsbInventory()
        val removed = mutableListOf<UsbProfile>()
        fun scan(vararg devices: UsbProfile) = registry.refresh(devices.toList()) { removed.add(it) }
        val sameModel = profile.copy(path = "/dev/bus/usb/001/006")
        val selected = scan(profile, sameModel).first()
        assertTrue(scan(profile.copy(), sameModel.copy()).isEmpty())
        assertTrue(registry.contains(selected))
        val changed = scan(profile.copy(functions = listOf(adb)), sameModel).single()
        assertFalse(registry.contains(selected))
        assertTrue(registry.contains(sameModel))
        assertEquals(listOf(profile), removed)
        assertNull(registry.remove(selected))
        assertSame(changed, registry.remove(changed.copy()))
        val replugged = scan(changed.copy(), sameModel).single()
        assertFalse(registry.contains(changed))
        assertTrue(registry.contains(replugged))
        scan()
        assertFalse(registry.contains(sameModel))
        assertFalse(registry.contains(replugged))
    }
}
